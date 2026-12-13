// KHA-OS hosted live monitor & tuning UI for Script Latency Fix LE (DX9, using KhaosAPI.h & KhaosThemeAPI.h).
#include "Common.h"
#include "KhaosAPI.h"
#include "KhaosThemeAPI.h"
#include <d3d9.h>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
constexpr int kCell = 32, kCols = 16, kRows = 8, kAtlasW = kCell * kCols, kAtlasH = kCell * kRows;
constexpr int kSolid = 127;
constexpr DWORD kFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
struct Vertex { float x, y, z, rhw; DWORD color; float u, v; };

volatile LONG g_open = 0;
volatile LONG g_hosted = 0;
CRITICAL_SECTION g_uiCs;
volatile LONG g_uiCsState = 0;

int g_width = 0, g_height = 0;
int g_panelX = 0, g_panelY = 0, g_panelW = 680, g_panelH = 540;
int g_dragDX = 0, g_dragDY = 0;
bool g_positioned = false, g_dragging = false, g_resizing = false, g_savedFlash = false;
bool g_mouseCaptured = false;

IDirect3DDevice9* g_device = nullptr;
IDirect3DTexture9* g_atlas = nullptr;
float g_advance[128] = {};
std::vector<Vertex> g_vertices;
SHORT g_polledKeys[256] = {};

// Live telemetry sampled every 250 ms
constexpr int kGraphPoints = 240;  // 60 seconds @ 4 Hz
float g_fps = 0.0f, g_frameMs = 0.0f;
float g_graphQueue[kGraphPoints] = {};
int g_graphN = 0;
LONG64 g_lastSampleTick = 0, g_frameCount = 0, g_freq = 1;
LONG64 g_prevRollCalls = 0, g_prevAdaptCalls = 0;
float g_rollRate = 0.0f, g_adaptRate = 0.0f;

// Theme colors (synced from KHA-OS if available)
DWORD g_colBg = 0xF0182029;
DWORD g_colHeader = 0xFF252E38;
DWORD g_colAccent = 0xFFD9BE7F;
DWORD g_colText = 0xFFEDE7D6;
DWORD g_colMuted = 0xFF9AA3AD;
DWORD g_colBtn = 0xFF344657;
DWORD g_colSwitchOn = 0xFF31513D;   // Green rectangle matching Guardar
DWORD g_colSwitchOff = 0xFF573A3A;  // Red rectangle for OFF
DWORD g_colBad = 0xFFE58A8A;
DWORD g_colPlot = 0xFF6EC1E4;
uint32_t g_lastThemeGen = 0;

DWORD Float4ToD3D(const float c[4], float overrideAlpha = -1.0f) {
    auto clamp255 = [](float v) -> DWORD {
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        return static_cast<DWORD>(v * 255.0f + 0.5f);
    };
    const DWORD a = clamp255(overrideAlpha >= 0.0f ? overrideAlpha : c[3]);
    const DWORD r = clamp255(c[0]);
    const DWORD g = clamp255(c[1]);
    const DWORD b = clamp255(c[2]);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

void RefreshKhaosTheme() {
    HMODULE khaos = GetModuleHandleA("KHAOS.dll");
    if (!khaos) return;
    auto getGen = reinterpret_cast<KHAOS_UI_GetThemeGenerationFn>(GetProcAddress(khaos, "KHAOS_UI_GetThemeGeneration"));
    auto getSnap = reinterpret_cast<KHAOS_UI_GetThemeSnapshotFn>(GetProcAddress(khaos, "KHAOS_UI_GetThemeSnapshot"));
    if (!getSnap) return;
    if (getGen) {
        const uint32_t gen = getGen();
        if (gen == g_lastThemeGen && g_lastThemeGen != 0) return;
        g_lastThemeGen = gen;
    }
    KHAOS_UI_ThemeSnapshot snap = {};
    snap.apiVersion = KHAOS_UI_THEME_API_VERSION;
    snap.structSize = sizeof(snap);
    if (!getSnap(&snap)) return;
    if (snap.colorCount > KHAOS_UI_COLOR_WINDOW_BG) g_colBg = Float4ToD3D(snap.colors[KHAOS_UI_COLOR_WINDOW_BG], 0.94f);
    if (snap.colorCount > KHAOS_UI_COLOR_HEADER) g_colHeader = Float4ToD3D(snap.colors[KHAOS_UI_COLOR_HEADER]);
    if (snap.colorCount > KHAOS_UI_COLOR_TEXT) g_colText = Float4ToD3D(snap.colors[KHAOS_UI_COLOR_TEXT]);
    if (snap.colorCount > KHAOS_UI_COLOR_TEXT_DISABLED) g_colMuted = Float4ToD3D(snap.colors[KHAOS_UI_COLOR_TEXT_DISABLED]);
    if (snap.colorCount > KHAOS_UI_COLOR_BUTTON) g_colBtn = Float4ToD3D(snap.colors[KHAOS_UI_COLOR_BUTTON]);
    if (snap.colorCount > KHAOS_UI_COLOR_PLOT_LINES) g_colPlot = Float4ToD3D(snap.colors[KHAOS_UI_COLOR_PLOT_LINES]);
}

void EnsureUiCs() {
    const LONG state = InterlockedCompareExchange(&g_uiCsState, 1, 0);
    if (state == 0) {
        InitializeCriticalSection(&g_uiCs);
        InterlockedExchange(&g_uiCsState, 2);
    } else {
        while (InterlockedCompareExchange(&g_uiCsState, 0, 0) != 2) Sleep(0);
    }
}
struct UiLock {
    UiLock() { EnsureUiCs(); EnterCriticalSection(&g_uiCs); }
    ~UiLock() { LeaveCriticalSection(&g_uiCs); }
};

bool BuildAtlas(IDirect3DDevice9* device) {
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = kAtlasW;
    info.bmiHeader.biHeight = -kAtlasH;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits) { DeleteDC(dc); return false; }

    HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
    HFONT font = CreateFontW(-22, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    if (!font)
        font = CreateFontW(-22, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Arial");
    HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    memset(bits, 0, static_cast<size_t>(kAtlasW) * kAtlasH * 4);

    for (int ch = 32; ch <= 126; ++ch) {
        const int x = (ch % kCols) * kCell, y = (ch / kCols) * kCell;
        const wchar_t wc = static_cast<wchar_t>(ch);
        TextOutW(dc, x + 3, y + 2, &wc, 1);
        SIZE extent = {};
        g_advance[ch] = GetTextExtentPoint32W(dc, &wc, 1, &extent) ? static_cast<float>(extent.cx) : 12.0f;
    }
    GdiFlush();

    const int sx = (kSolid % kCols) * kCell, sy = (kSolid / kCols) * kCell;
    for (int y = 0; y < kCell; ++y)
        for (int x = 0; x < kCell; ++x)
            static_cast<DWORD*>(bits)[static_cast<size_t>(sy + y) * kAtlasW + sx + x] = 0x00FFFFFF;

    bool ok = SUCCEEDED(device->CreateTexture(kAtlasW, kAtlasH, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_atlas, nullptr)) && g_atlas;
    if (ok) {
        D3DLOCKED_RECT lock = {};
        if (SUCCEEDED(g_atlas->LockRect(0, &lock, nullptr, 0))) {
            const DWORD* src = static_cast<const DWORD*>(bits);
            for (int y = 0; y < kAtlasH; ++y) {
                DWORD* dst = reinterpret_cast<DWORD*>(static_cast<BYTE*>(lock.pBits) + static_cast<size_t>(y) * lock.Pitch);
                for (int x = 0; x < kAtlasW; ++x) {
                    const DWORD p = src[static_cast<size_t>(y) * kAtlasW + x];
                    DWORD a = (p >> 16) & 255, ag = (p >> 8) & 255, ab = p & 255;
                    if (ag > a) a = ag;
                    if (ab > a) a = ab;
                    dst[x] = (a << 24) | 0x00FFFFFF;
                }
            }
            g_atlas->UnlockRect(0);
        } else {
            ok = false;
        }
    }
    if (oldFont) SelectObject(dc, oldFont);
    if (font) DeleteObject(font);
    if (oldBitmap) SelectObject(dc, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(dc);
    if (!ok && g_atlas) { g_atlas->Release(); g_atlas = nullptr; }
    return ok;
}

void AddQuad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, DWORD color) {
    x0 -= 0.5f; y0 -= 0.5f; x1 -= 0.5f; y1 -= 0.5f;
    g_vertices.push_back({x0, y0, 0, 1, color, u0, v0});
    g_vertices.push_back({x1, y0, 0, 1, color, u1, v0});
    g_vertices.push_back({x1, y1, 0, 1, color, u1, v1});
    g_vertices.push_back({x0, y0, 0, 1, color, u0, v0});
    g_vertices.push_back({x1, y1, 0, 1, color, u1, v1});
    g_vertices.push_back({x0, y1, 0, 1, color, u0, v1});
}

void AddRect(float x, float y, float w, float h, DWORD color) {
    const float u = ((kSolid % kCols) * kCell + kCell * 0.5f) / kAtlasW;
    const float v = ((kSolid / kCols) * kCell + kCell * 0.5f) / kAtlasH;
    AddQuad(x, y, x + w, y + h, u, v, u, v, color);
}

void AddText(float x, float y, float maxWidth, DWORD color, const char* text, float px = 18.0f) {
    if (!text) return;
    const float scale = px / 22.0f, glyph = 26.0f * scale;
    float cx = x;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        unsigned ch = *p;
        if (ch == '\n') break;
        if (ch < 32 || ch > 126) ch = '?';
        const float advance = g_advance[ch] * scale;
        if (cx + advance > x + maxWidth) break;
        if (ch != ' ') {
            const float u0 = (static_cast<float>((ch % kCols) * kCell) + 1.0f) / kAtlasW;
            const float v0 = (static_cast<float>((ch / kCols) * kCell) + 1.0f) / kAtlasH;
            const float u1 = (static_cast<float>((ch % kCols + 1) * kCell) - 1.0f) / kAtlasW;
            const float v1 = (static_cast<float>((ch / kCols + 1) * kCell) - 1.0f) / kAtlasH;
            AddQuad(cx - 2 * scale, y - 2 * scale, cx - 2 * scale + glyph, y - 2 * scale + glyph, u0, v0, u1, v1, color);
        }
        cx += advance;
    }
}

void SetRenderStates(IDirect3DDevice9* d, int width, int height) {
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetFVF(kFvf);
    d->SetTexture(0, g_atlas);
    d->SetTexture(1, nullptr);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    d->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    d->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    D3DVIEWPORT9 vp = {0, 0, static_cast<DWORD>(width), static_cast<DWORD>(height), 0.0f, 1.0f};
    d->SetViewport(&vp);
}

void SampleTelemetry() {
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    if (g_freq == 1) {
        QueryPerformanceFrequency(&f);
        g_freq = f.QuadPart > 0 ? f.QuadPart : 1;
        g_lastSampleTick = now.QuadPart;
    }
    ++g_frameCount;
    const double dt = static_cast<double>(now.QuadPart - g_lastSampleTick) / static_cast<double>(g_freq);
    if (dt < 0.25) return;

    g_fps = static_cast<float>(g_frameCount / dt);
    g_frameMs = g_fps > 0.1f ? (1000.0f / g_fps) : 0.0f;
    g_frameCount = 0;
    g_lastSampleTick = now.QuadPart;

    const LONG64 rc = ws::g_rollCalls, ac = ws::g_adaptiveCalls;
    g_rollRate = static_cast<float>((rc - g_prevRollCalls) / dt);
    g_adaptRate = static_cast<float>((ac - g_prevAdaptCalls) / dt);
    g_prevRollCalls = rc;
    g_prevAdaptCalls = ac;

    const float val = static_cast<float>(ws::g_lastMsgWaiting);
    if (g_graphN < kGraphPoints) g_graphQueue[g_graphN++] = val;
    else {
        memmove(g_graphQueue, g_graphQueue + 1, sizeof(float) * (kGraphPoints - 1));
        g_graphQueue[kGraphPoints - 1] = val;
    }
}

void ResetStats() {
    InterlockedExchange64(&ws::g_rollCalls, 0);
    InterlockedExchange64(&ws::g_rollTicks, 0);
    InterlockedExchange64(&ws::g_adaptiveCalls, 0);
    InterlockedExchange64(&ws::g_adaptiveTicks, 0);
    InterlockedExchange64(&ws::g_unformatted, 0);
    g_prevRollCalls = 0;
    g_prevAdaptCalls = 0;
    g_graphN = 0;
}

void PollMenuKeyboard() {
    const int keys[] = {VK_ESCAPE, 'E', VK_LEFT, VK_RIGHT, VK_F5};
    UiLock lock;
    if (!g_open) {
        for (int k : keys) g_polledKeys[k] = 0;
        return;
    }
    for (int key : keys) {
        const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
        if (down && !g_polledKeys[key]) {
            if (key == VK_ESCAPE) InterlockedExchange(&g_open, 0);
            else if (key == 'E') ws::g_adaptiveBudget = !ws::g_adaptiveBudget;
            else if (key == VK_LEFT || key == VK_RIGHT) {
                float v = ws::g_maxExtraBudgetMs + (key == VK_LEFT ? -0.25f : 0.25f);
                if (v < 0.25f) v = 0.25f;
                if (v > 5.0f) v = 5.0f;
                ws::g_maxExtraBudgetMs = v;
            } else if (key == VK_F5) {
                ws::SaveIniSettings();
                g_savedFlash = true;
            }
        }
        g_polledKeys[key] = down ? 1 : 0;
    }
}
}  // namespace

extern "C" __declspec(dllexport) bool KHAOS_Query(KHAOS_PluginInfo* info) {
    if (!info || info->structSize < sizeof(KHAOS_PluginInfo) || info->apiVersion < KHAOS_API_VERSION_MIN) return false;
    info->apiVersion = KHAOS_API_VERSION;
    info->structSize = sizeof(KHAOS_PluginInfo);
    info->flags = 0;
    info->pluginId = "scriptlatencyfix.le";
    info->displayName = "Script Latency Fix LE";
    info->category = "Performance";
    info->dllName = "ScriptLatencyFixLE.dll";
    info->originalHotkey = "None";
    info->description = "Papyrus latency monitor, FPS tracker, and AdaptiveBudget tuner";
    return true;
}

extern "C" __declspec(dllexport) void KHAOS_SetHosted(bool hosted) {
    UiLock lock;
    InterlockedExchange(&g_hosted, hosted ? 1 : 0);
    if (!hosted) {
        InterlockedExchange(&g_open, 0);
        g_mouseCaptured = false;
        g_dragging = false;
        g_resizing = false;
    }
}

extern "C" __declspec(dllexport) void KHAOS_ToggleMenu() {
    UiLock lock;
    LONG old;
    do { old = InterlockedCompareExchange(&g_open, 0, 0); } while (InterlockedCompareExchange(&g_open, old ? 0 : 1, old) != old);
}

extern "C" __declspec(dllexport) bool KHAOS_IsMenuOpen() {
    return InterlockedCompareExchange(&g_open, 0, 0) != 0;
}

extern "C" __declspec(dllexport) void KHAOS_RenderFrame(void*, void* device, int width, int height) {
    SampleTelemetry();
    const bool isOpen = KHAOS_IsMenuOpen();
    if (isOpen) PollMenuKeyboard();
    if (!isOpen || !device || width < 600 || height < 460) return;

    UiLock lock;
    if (!KHAOS_IsMenuOpen()) return;
    RefreshKhaosTheme();

    IDirect3DDevice9* d = static_cast<IDirect3DDevice9*>(device);
    if (g_device != d) {
        if (g_atlas) { g_atlas->Release(); g_atlas = nullptr; }
        g_device = d;
    }
    if (!g_atlas && !BuildAtlas(d)) return;

    IDirect3DStateBlock9* state = nullptr;
    if (FAILED(d->CreateStateBlock(D3DSBT_ALL, &state)) || !state) return;
    if (FAILED(state->Capture())) { state->Release(); return; }

    g_width = width;
    g_height = height;
    g_vertices.clear();
    g_vertices.reserve(4096);

    if (!g_positioned) { g_panelX = (width - g_panelW) / 2; g_panelY = (height - g_panelH) / 2; g_positioned = true; }
    if (g_panelW > width) g_panelW = width;
    if (g_panelH > height) g_panelH = height;
    if (g_panelX + g_panelW > width) g_panelX = width - g_panelW;
    if (g_panelY + g_panelH > height) g_panelY = height - g_panelH;
    if (g_panelX < 0) g_panelX = 0;
    if (g_panelY < 0) g_panelY = 0;

    const int x = g_panelX, y = g_panelY, pw = g_panelW, ph = g_panelH;
    AddRect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(pw), static_cast<float>(ph), g_colBg);
    AddRect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(pw), 3.0f, g_colAccent);
    AddText(static_cast<float>(x + 20), static_cast<float>(y + 14), static_cast<float>(pw - 90), g_colAccent,
            "KHA-OS | SCRIPT LATENCY FIX LE", 20.0f);
    AddRect(static_cast<float>(x + pw - 40), static_cast<float>(y + 8), 30, 28, g_colSwitchOff);
    AddText(static_cast<float>(x + pw - 32), static_cast<float>(y + 10), 22, 0xFFFFFFFF, "X", 17.0f);

    char buf[160];
    _snprintf_s(buf, sizeof buf, _TRUNCATE, "FPS: %.1f (%.2f ms/frame)   |   Fila Papyrus atual: %ld msg(s)",
                g_fps, g_frameMs, ws::g_lastMsgWaiting);
    AddText(static_cast<float>(x + 20), static_cast<float>(y + 46), static_cast<float>(pw - 40),
            ws::g_lastMsgWaiting > 10 ? g_colBad : g_colText, buf, 16.0f);

    // Module status grid with clickable green (ON) / red (OFF) rectangles matching Guardar
    const struct { const char* name; bool on; } mods[] = {
        {"NoStackDumps", ws::g_noStackDumpsOn},
        {"Rollover", ws::g_rolloverOn},
        {"AdaptiveBudget", ws::g_rolloverOn && ws::g_adaptiveBudget},
        {"ErrorSkipFormat", ws::g_errSkipOn},
        {"FastMode (32-bit)", ws::g_fastOn && !ws::g_paused}
    };
    int ry = y + 80;
    for (const auto& m : mods) {
        AddRect(static_cast<float>(x + 18), static_cast<float>(ry), static_cast<float>(pw - 36), 28.0f, g_colHeader);
        AddText(static_cast<float>(x + 28), static_cast<float>(ry + 5), 360.0f, g_colText, m.name, 16.0f);
        const float swX = static_cast<float>(x + pw - 96);
        const float swY = static_cast<float>(ry + 3);
        AddRect(swX, swY, 68.0f, 22.0f, m.on ? g_colSwitchOn : g_colSwitchOff);
        AddText(swX + (m.on ? 22.0f : 18.0f), swY + 2.0f, 52.0f, 0xFFFFFFFF, m.on ? "ON" : "OFF", 15.0f);
        ry += 32;
    }

    // Counters
    const double rollMs = ws::g_rollTicks * ws::g_msPerTick;
    const double adaptMs = ws::g_adaptiveTicks * ws::g_msPerTick;
    _snprintf_s(buf, sizeof buf, _TRUNCATE, "Rollover: %lld slices (%.1f/s, %.1f ms total)",
                ws::g_rollCalls, g_rollRate, rollMs);
    AddText(static_cast<float>(x + 22), static_cast<float>(ry + 8), static_cast<float>(pw - 44), g_colText, buf, 15.0f);
    _snprintf_s(buf, sizeof buf, _TRUNCATE, "AdaptiveBudget: %lld slices (%.1f/s, %.1f ms total)   |   Erros skipados: %lld",
                ws::g_adaptiveCalls, g_adaptRate, adaptMs, ws::g_unformatted);
    AddText(static_cast<float>(x + 22), static_cast<float>(ry + 32), static_cast<float>(pw - 44), g_colMuted, buf, 15.0f);

    // 60s Live Queue Graph
    const float gx = static_cast<float>(x + 22), gy = static_cast<float>(ry + 64);
    const float gw = static_cast<float>(pw - 44), gh = 110.0f;
    AddRect(gx, gy, gw, gh, 0xFF10151C);
    AddText(gx + 8, gy + 6, 300.0f, g_colMuted, "Fila Papyrus (ultimos 60s)", 13.0f);
    float maxVal = 10.0f;
    for (int i = 0; i < g_graphN; ++i)
        if (g_graphQueue[i] > maxVal) maxVal = g_graphQueue[i];
    const float barW = gw / static_cast<float>(kGraphPoints);
    for (int i = 0; i < g_graphN; ++i) {
        const float h = (g_graphQueue[i] / maxVal) * (gh - 24.0f);
        if (h > 0.5f)
            AddRect(gx + i * barW, gy + gh - h, barW > 1.0f ? barW - 0.5f : 1.0f, h, g_colPlot);
    }

    // AdaptiveBudget controls
    const int cy = ry + 190;
    AddRect(static_cast<float>(x + 20), static_cast<float>(cy), 185.0f, 30.0f,
            ws::g_adaptiveBudget ? g_colSwitchOn : g_colSwitchOff);
    _snprintf_s(buf, sizeof buf, _TRUNCATE, "AdaptiveBudget: %s", ws::g_adaptiveBudget ? "ON" : "OFF");
    AddText(static_cast<float>(x + 30), static_cast<float>(cy + 6), 170.0f, 0xFFFFFFFF, buf, 15.0f);

    AddRect(static_cast<float>(x + 220), static_cast<float>(cy), 34.0f, 30.0f, g_colBtn);
    AddText(static_cast<float>(x + 232), static_cast<float>(cy + 5), 20.0f, g_colText, "-", 18.0f);
    _snprintf_s(buf, sizeof buf, _TRUNCATE, "MaxExtra: %.2f ms", static_cast<double>(ws::g_maxExtraBudgetMs));
    AddText(static_cast<float>(x + 264), static_cast<float>(cy + 6), 150.0f, g_colAccent, buf, 15.0f);
    AddRect(static_cast<float>(x + 410), static_cast<float>(cy), 34.0f, 30.0f, g_colBtn);
    AddText(static_cast<float>(x + 421), static_cast<float>(cy + 5), 20.0f, g_colText, "+", 18.0f);

    // Bottom buttons: Reset, Save
    AddRect(static_cast<float>(x + 20), static_cast<float>(y + ph - 40), 130.0f, 28.0f, g_colBtn);
    AddText(static_cast<float>(x + 32), static_cast<float>(y + ph - 36), 110.0f, g_colText, "Resetar Stats", 15.0f);

    AddRect(static_cast<float>(x + pw - 160), static_cast<float>(y + ph - 40), 100.0f, 28.0f, g_colSwitchOn);
    AddText(static_cast<float>(x + pw - 144), static_cast<float>(y + ph - 36), 80.0f, 0xFFFFFFFF,
            g_savedFlash ? "Guardado" : "Guardar", 15.0f);

    AddText(static_cast<float>(x + 165), static_cast<float>(y + ph - 35), 280.0f, g_colMuted,
            "E: Adaptive  Esq/Dir: ms  F5: Guardar  Esc: Fechar", 13.0f);

    const HRESULT beginResult = d->BeginScene();
    const bool began = SUCCEEDED(beginResult);
    SetRenderStates(d, width, height);
    if (!g_vertices.empty())
        d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(g_vertices.size() / 3), g_vertices.data(), sizeof(Vertex));
    if (began) d->EndScene();
    state->Apply();
    state->Release();
}

extern "C" __declspec(dllexport) bool KHAOS_ProcessWndProc(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp) {
    if (!KHAOS_IsMenuOpen() && !g_mouseCaptured) return false;
    UiLock lock;
    const bool menuOpen = KHAOS_IsMenuOpen();
    if (menuOpen && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP)) {
        if (wp == VK_ESCAPE || wp == 'E' || wp == VK_LEFT || wp == VK_RIGHT || wp == VK_F5) return true;
        return false;
    }
    if (msg == WM_LBUTTONUP) {
        const bool had = g_mouseCaptured || g_dragging || g_resizing;
        g_mouseCaptured = false;
        g_dragging = false;
        g_resizing = false;
        g_savedFlash = false;
        return menuOpen || had;
    }
    if (msg < WM_MOUSEFIRST || msg > WM_MOUSELAST) return false;
    if (msg != WM_LBUTTONDOWN && msg != WM_MOUSEMOVE) return menuOpen;
    if (msg == WM_LBUTTONDOWN && menuOpen) g_mouseCaptured = true;

    int mx = static_cast<int>(static_cast<int16_t>(lp & 0xFFFF));
    int my = static_cast<int>(static_cast<int16_t>((lp >> 16) & 0xFFFF));
    RECT rc;
    if (hwnd && GetClientRect(static_cast<HWND>(hwnd), &rc) && rc.right > 0 && rc.bottom > 0 && g_width > 0) {
        mx = static_cast<int>(mx * static_cast<float>(g_width) / rc.right);
        my = static_cast<int>(my * static_cast<float>(g_height) / rc.bottom);
    }

    if (msg == WM_MOUSEMOVE) {
        if (g_dragging && (wp & MK_LBUTTON)) {
            g_panelX = mx - g_dragDX;
            g_panelY = my - g_dragDY;
        } else if (g_resizing && (wp & MK_LBUTTON)) {
            g_panelW = mx - g_panelX;
            g_panelH = my - g_panelY;
            if (g_panelW < 600) g_panelW = 600;
            if (g_panelH < 480) g_panelH = 480;
        } else {
            g_dragging = false;
            g_resizing = false;
        }
        return menuOpen;
    }

    if (!menuOpen) return false;
    const int x = g_panelX, y = g_panelY, pw = g_panelW, ph = g_panelH;
    if (mx < x || mx > x + pw || my < y || my > y + ph) return true;

    if (my < y + 44) {
        if (mx >= x + pw - 44) { InterlockedExchange(&g_open, 0); return true; }
        g_dragging = true;
        g_dragDX = mx - x;
        g_dragDY = my - y;
        return true;
    }

    // Module row clicks: toggle any available module directly
    if (mx >= x + 18 && mx <= x + pw - 18) {
        for (int i = 0; i < 5; ++i) {
            const int rowY = y + 80 + i * 32;
            if (my >= rowY && my <= rowY + 28) {
                if (i == 0 && ws::g_noStackDumpsAvailable) ws::SetNoStackDumps(!ws::g_noStackDumpsOn);
                else if (i == 1 && ws::g_rolloverInstalled) ws::g_rolloverOn = !ws::g_rolloverOn;
                else if (i == 2) ws::g_adaptiveBudget = !ws::g_adaptiveBudget;
                else if (i == 3 && ws::g_errSkipInstalled) ws::g_errSkipOn = !ws::g_errSkipOn;
                else if (i == 4 && ws::g_fastOn) ws::g_paused = !ws::g_paused;
                return true;
            }
        }
    }

    const int cy = y + 80 + 5 * 32 + 190;
    if (my >= cy && my <= cy + 30) {
        if (mx >= x + 20 && mx <= x + 205) ws::g_adaptiveBudget = !ws::g_adaptiveBudget;
        else if (mx >= x + 220 && mx <= x + 254) {
            float v = ws::g_maxExtraBudgetMs - 0.25f;
            ws::g_maxExtraBudgetMs = v < 0.25f ? 0.25f : v;
        } else if (mx >= x + 410 && mx <= x + 444) {
            float v = ws::g_maxExtraBudgetMs + 0.25f;
            ws::g_maxExtraBudgetMs = v > 5.0f ? 5.0f : v;
        }
        return true;
    }

    if (my >= y + ph - 42 && my <= y + ph - 10) {
        if (mx >= x + 20 && mx <= x + 150) ResetStats();
        else if (mx >= x + pw - 165 && mx <= x + pw - 55) { ws::SaveIniSettings(); g_savedFlash = true; }
        return true;
    }
    return true;
}
