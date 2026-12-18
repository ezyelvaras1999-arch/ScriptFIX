// KHA-OS configuration menu & persistent DX9 HUD overlay with Open Papyrus Profiler adaptation.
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
int g_panelX = 0, g_panelY = 0, g_panelW = 650, g_panelH = 754;
int g_dragDX = 0, g_dragDY = 0;
bool g_positioned = false, g_dragging = false, g_draggingHud = false;
bool g_savedFlash = false, g_csvFlash = false;
bool g_mouseCaptured = false;

IDirect3DDevice9* g_device = nullptr;
IDirect3DTexture9* g_atlas = nullptr;
float g_advance[128] = {};
std::vector<Vertex> g_vertices;
SHORT g_polledKeys[256] = {};

// Persistent Present hook (slot 17 on IDirect3DDevice9 vtable) so HUD stays visible after KHA-OS closes
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
PresentFn g_origPresent = nullptr;
void** g_presentSlot = nullptr;
volatile LONG g_hudDrawnInKhaos = 0;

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
DWORD g_colGood = 0xFF8FD18F;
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

void GetHudRect(int screenW, int screenH, int& hx, int& hy, int& hw, int& hh) {
    float s = ws::g_hudScale;
    if (s < 0.70f) s = 0.70f;
    if (s > 1.80f) s = 1.80f;
    const bool showTop = ws::g_hudShowTopScripts && ws::g_profilerInstalled;
    const bool showDlls = ws::g_hudShowTopDlls && ws::g_dllProfilerInstalled;
    hw = static_cast<int>(((showTop || showDlls) ? 296.0f : 268.0f) * s);
    int sRows = ws::g_hudTopScriptsCount;
    if (sRows < 3) sRows = 3;
    if (sRows > ws::kMaxTopScripts) sRows = ws::kMaxTopScripts;
    int dRows = ws::g_hudTopDllsCount;
    if (dRows < 2) dRows = 2;
    if (dRows > ws::kMaxTopDlls) dRows = ws::kMaxTopDlls;
    float baseH = 108.0f;
    if (showTop) baseH += 22.0f + sRows * 15.0f;
    if (showDlls) baseH += 20.0f + dRows * 14.5f;
    hh = static_cast<int>(baseH * s);
    if (hw > screenW) hw = screenW;
    if (hh > screenH) hh = screenH;
    hx = ws::g_hudX < 0 ? (screenW - hw - 16) : static_cast<int>(ws::g_hudX);
    hy = static_cast<int>(ws::g_hudY);
    if (hx < 0) hx = 0;
    if (hy < 0) hy = 0;
    if (hx + hw > screenW) hx = screenW - hw;
    if (hy + hh > screenH) hy = screenH - hh;
}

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

    if (ws::g_profilerOn) ws::RefreshProfilerSnapshot();
    if (ws::g_dllProfilerOn) {
        ws::NotifyDllProfilerMainThread();
        ws::RefreshDllProfilerSnapshot();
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
    ws::ResetProfiler();
    ws::ResetDllProfiler();
}

void RenderHudOverlay(int screenW, int screenH, bool editing) {
    int hx, hy, hw, hh;
    GetHudRect(screenW, screenH, hx, hy, hw, hh);
    float s = ws::g_hudScale;
    if (s < 0.70f) s = 0.70f;
    if (s > 1.80f) s = 1.80f;

    const float fx = static_cast<float>(hx), fy = static_cast<float>(hy);
    const float fw = static_cast<float>(hw), fh = static_cast<float>(hh);
    AddRect(fx, fy, fw, fh, editing ? 0xDC141A22 : 0xB810151C);
    AddRect(fx, fy, fw, 2.5f * s, g_colAccent);
    if (editing) {
        AddRect(fx, fy + fh - 1.5f, fw, 1.5f, g_colAccent);
        AddRect(fx, fy, 1.5f, fh, g_colAccent);
        AddRect(fx + fw - 1.5f, fy, 1.5f, fh, g_colAccent);
    }

    char buf[160];
    _snprintf_s(buf, sizeof buf, _TRUNCATE, "FPS: %.1f  (%.1f ms)", g_fps, g_frameMs);
    AddText(fx + 10.0f * s, fy + 8.0f * s, fw - 20.0f * s, g_colText, buf, 15.0f * s);

    const LONG q = ws::g_lastMsgWaiting;
    const DWORD qCol = q > 10 ? g_colBad : (q == 0 ? g_colGood : g_colAccent);
    _snprintf_s(buf, sizeof buf, _TRUNCATE, "Fila Papyrus: %ld msg(s)", q);
    AddText(fx + 10.0f * s, fy + 28.0f * s, fw - 20.0f * s, qCol, buf, 14.0f * s);

    _snprintf_s(buf, sizeof buf, _TRUNCATE, "Roll: %lld (+%.0f/s)  |  Adapt: %lld",
                ws::g_rollCalls, g_rollRate, ws::g_adaptiveCalls);
    AddText(fx + 10.0f * s, fy + 47.0f * s, fw - 20.0f * s, g_colMuted, buf, 12.5f * s);

    // Compact 60s mini-graph
    const float gx = fx + 8.0f * s, gy = fy + 66.0f * s;
    const float gw = fw - 16.0f * s, gh = 34.0f * s;
    AddRect(gx, gy, gw, gh, 0x80090C10);
    float maxVal = 10.0f;
    for (int i = 0; i < g_graphN; ++i)
        if (g_graphQueue[i] > maxVal) maxVal = g_graphQueue[i];
    const float barW = gw / static_cast<float>(kGraphPoints);
    for (int i = 0; i < g_graphN; ++i) {
        const float h = (g_graphQueue[i] / maxVal) * (gh - 2.0f);
        if (h > 0.5f)
            AddRect(gx + i * barW, gy + gh - h, barW > 1.0f ? barW - 0.3f : 1.0f, h, g_colPlot);
    }

    float sy = gy + gh + 7.0f * s;
    // Open Papyrus Profiler adaptation: Top 5 heaviest scripts
    if (ws::g_hudShowTopScripts && ws::g_profilerInstalled) {
        AddText(fx + 10.0f * s, sy, fw - 20.0f * s, g_colAccent,
                !ws::g_profilerOn ? "Profiler desligado"
                : (ws::g_profilerSortByMax ? "Top Scripts (Pico max ms):" : "Top Scripts (Total %):"), 12.0f * s);
        sy += 16.0f * s;
        int maxS = ws::g_hudTopScriptsCount;
        if (maxS < 3) maxS = 3;
        if (maxS > ws::kMaxTopScripts) maxS = ws::kMaxTopScripts;
        const int n = ws::g_topScriptCount > maxS ? maxS : static_cast<int>(ws::g_topScriptCount);
        if (n == 0) {
            AddText(fx + 10.0f * s, sy, fw - 20.0f * s, g_colMuted, "A aguardar execucao...", 11.5f * s);
            sy += 15.0f * s;
        } else {
            for (int i = 0; i < n; ++i) {
                const ws::TopScriptInfo& ts = ws::g_topScripts[i];
                AddText(fx + 10.0f * s, sy, fw - 102.0f * s, g_colText, ts.name, 11.5f * s);
                if (ws::g_profilerSortByMax)
                    _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.2fms pk", ts.maxUs / 1000.0f);
                else
                    _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.0f%%  %.0fms", ts.sharePct, ts.totalMs);
                const bool hot = ws::g_profilerSortByMax ? (ts.maxUs >= 5000.0f) : (ts.sharePct >= 30.0f);
                AddText(fx + fw - 92.0f * s, sy, 84.0f * s, hot ? g_colBad : g_colMuted, buf, 11.5f * s);
                sy += 15.0f * s;
            }
        }
        sy += 4.0f * s;
    }

    // Main-thread DLL CPU Sampling Profiler: Top 4 DLLs
    if (ws::g_hudShowTopDlls && ws::g_dllProfilerInstalled) {
        AddText(fx + 10.0f * s, sy, fw - 20.0f * s, g_colAccent,
                ws::g_dllProfilerOn ? "Top DLLs (CPU Main):" : "DLL Profiler desligado", 12.0f * s);
        sy += 16.0f * s;
        int maxD = ws::g_hudTopDllsCount;
        if (maxD < 2) maxD = 2;
        if (maxD > ws::kMaxTopDlls) maxD = ws::kMaxTopDlls;
        const int nd = ws::g_topDllCount > maxD ? maxD : static_cast<int>(ws::g_topDllCount);
        if (nd == 0) {
            AddText(fx + 10.0f * s, sy, fw - 20.0f * s, g_colMuted, "A recolher amostras...", 11.5f * s);
        } else {
            for (int i = 0; i < nd; ++i) {
                const ws::TopDllInfo& td = ws::g_topDlls[i];
                AddText(fx + 10.0f * s, sy, fw - 80.0f * s, g_colText, td.name, 11.5f * s);
                _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.1f%%", td.sharePct);
                AddText(fx + fw - 70.0f * s, sy, 62.0f * s, td.sharePct >= 25.0f ? g_colBad : g_colMuted, buf, 11.5f * s);
                sy += 14.5f * s;
            }
        }
    }
}

void FlushVertices(IDirect3DDevice9* d, int width, int height) {
    if (g_vertices.empty()) return;
    IDirect3DStateBlock9* state = nullptr;
    if (FAILED(d->CreateStateBlock(D3DSBT_ALL, &state)) || !state) return;
    if (FAILED(state->Capture())) { state->Release(); return; }
    const bool began = SUCCEEDED(d->BeginScene());
    SetRenderStates(d, width, height);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(g_vertices.size() / 3), g_vertices.data(), sizeof(Vertex));
    if (began) d->EndScene();
    state->Apply();
    state->Release();
}

HRESULT STDMETHODCALLTYPE HookedPresent(IDirect3DDevice9* d, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    if (InterlockedExchange(&g_hudDrawnInKhaos, 0) == 0 && ws::g_hudEnabled && d == g_device) {
        SampleTelemetry();
        UiLock lock;
        D3DVIEWPORT9 vp = {};
        int w = g_width, h = g_height;
        if (SUCCEEDED(d->GetViewport(&vp)) && vp.Width >= 320 && vp.Height >= 240) {
            w = static_cast<int>(vp.Width);
            h = static_cast<int>(vp.Height);
            g_width = w;
            g_height = h;
        }
        if (w >= 320 && h >= 240 && (g_atlas || BuildAtlas(d))) {
            g_vertices.clear();
            g_vertices.reserve(2048);
            RenderHudOverlay(w, h, false);
            FlushVertices(d, w, h);
        }
    }
    return g_origPresent(d, src, dst, wnd, dirty);
}

void EnsurePresentHook(IDirect3DDevice9* d) {
    if (!d || g_origPresent) return;
    void** vtable = *reinterpret_cast<void***>(d);
    void** slot = &vtable[17];  // IDirect3DDevice9::Present
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return;
    g_origPresent = reinterpret_cast<PresentFn>(*slot);
    *slot = reinterpret_cast<void*>(&HookedPresent);
    g_presentSlot = slot;
    VirtualProtect(slot, sizeof(void*), old, &old);
    ws::Line("HUD: IDirect3DDevice9::Present hooked for persistent overlay");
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
    info->description = "Persistent Papyrus HUD overlay, Open Papyrus Profiler, and live fixes";
    return true;
}

extern "C" __declspec(dllexport) void KHAOS_SetHosted(bool hosted) {
    UiLock lock;
    InterlockedExchange(&g_hosted, hosted ? 1 : 0);
    if (!hosted) {
        InterlockedExchange(&g_open, 0);
        g_mouseCaptured = false;
        g_dragging = false;
        g_draggingHud = false;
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
    if (device) {
        IDirect3DDevice9* d = static_cast<IDirect3DDevice9*>(device);
        UiLock lock;
        if (g_device != d) {
            if (g_atlas) { g_atlas->Release(); g_atlas = nullptr; }
            g_device = d;
        }
        EnsurePresentHook(d);
    }

    SampleTelemetry();
    const bool isOpen = KHAOS_IsMenuOpen();
    if (isOpen) PollMenuKeyboard();
    if ((!isOpen && !ws::g_hudEnabled) || !device || width < 320 || height < 240) return;

    UiLock lock;
    RefreshKhaosTheme();

    IDirect3DDevice9* d = static_cast<IDirect3DDevice9*>(device);
    if (!g_atlas && !BuildAtlas(d)) return;

    g_width = width;
    g_height = height;
    g_vertices.clear();
    g_vertices.reserve(4096);

    if (isOpen && width >= 600 && height >= 460) {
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

        // Module switches (11 rows)
        const struct { const char* name; bool on; } mods[] = {
            {"NoStackDumps", ws::g_noStackDumpsOn},
            {"Rollover", ws::g_rolloverOn},
            {"AdaptiveBudget", ws::g_rolloverOn && ws::g_adaptiveBudget},
            {"ErrorSkipFormat", ws::g_errSkipOn},
            {"GCBugFix (Round-Robin)", ws::g_gcFixOn},
            {"ArrayCreateCap (65536)", ws::g_arrayCapOn},
            {"SafeIntDiv (INT_MIN / -1)", ws::g_safeIntDivOn},
            {"HostileNullFix (CTD Guard)", ws::g_hostileNullFixOn},
            {"Profiler (Top Scripts)", ws::g_profilerOn},
            {"DllProfiler (CPU DLLs)", ws::g_dllProfilerOn},
            {"FastMode (32-bit)", ws::g_fastOn && !ws::g_paused}
        };
        int ry = y + 52;
        for (const auto& m : mods) {
            AddRect(static_cast<float>(x + 18), static_cast<float>(ry), static_cast<float>(pw - 36), 28.0f, g_colHeader);
            AddText(static_cast<float>(x + 28), static_cast<float>(ry + 5), 360.0f, g_colText, m.name, 16.0f);
            const float swX = static_cast<float>(x + pw - 96), swY = static_cast<float>(ry + 3);
            AddRect(swX, swY, 68.0f, 22.0f, m.on ? g_colSwitchOn : g_colSwitchOff);
            AddText(swX + (m.on ? 22.0f : 18.0f), swY + 2.0f, 52.0f, 0xFFFFFFFF, m.on ? "ON" : "OFF", 15.0f);
            ry += 32;
        }

        // Independent persistent HUD Monitor controls (starts at y + 414)
        AddText(static_cast<float>(x + 20), static_cast<float>(y + 414), 480.0f, g_colAccent,
                "Monitor HUD Persistente (FPS / Fila / Top Scripts / DLLs)", 15.0f);

        AddRect(static_cast<float>(x + 18), static_cast<float>(y + 438), static_cast<float>(pw - 36), 28.0f, g_colHeader);
        AddText(static_cast<float>(x + 28), static_cast<float>(y + 443), 360.0f, g_colText, "Monitor HUD (Overlay)", 16.0f);
        AddRect(static_cast<float>(x + pw - 96), static_cast<float>(y + 441), 68.0f, 22.0f,
                ws::g_hudEnabled ? g_colSwitchOn : g_colSwitchOff);
        AddText(static_cast<float>(x + pw - 96 + (ws::g_hudEnabled ? 22.0f : 18.0f)), static_cast<float>(y + 443),
                52.0f, 0xFFFFFFFF, ws::g_hudEnabled ? "ON" : "OFF", 15.0f);

        AddRect(static_cast<float>(x + 18), static_cast<float>(y + 470), static_cast<float>(pw - 36), 28.0f, g_colHeader);
        AddText(static_cast<float>(x + 28), static_cast<float>(y + 475), 360.0f, g_colText, "HUD: Mostrar Top Scripts", 16.0f);
        AddRect(static_cast<float>(x + pw - 96), static_cast<float>(y + 473), 68.0f, 22.0f,
                ws::g_hudShowTopScripts ? g_colSwitchOn : g_colSwitchOff);
        AddText(static_cast<float>(x + pw - 96 + (ws::g_hudShowTopScripts ? 22.0f : 18.0f)), static_cast<float>(y + 475),
                52.0f, 0xFFFFFFFF, ws::g_hudShowTopScripts ? "ON" : "OFF", 15.0f);

        AddRect(static_cast<float>(x + 18), static_cast<float>(y + 502), static_cast<float>(pw - 36), 28.0f, g_colHeader);
        AddText(static_cast<float>(x + 28), static_cast<float>(y + 507), 360.0f, g_colText, "HUD: Mostrar Top DLLs (CPU)", 16.0f);
        AddRect(static_cast<float>(x + pw - 96), static_cast<float>(y + 505), 68.0f, 22.0f,
                ws::g_hudShowTopDlls ? g_colSwitchOn : g_colSwitchOff);
        AddText(static_cast<float>(x + pw - 96 + (ws::g_hudShowTopDlls ? 22.0f : 18.0f)), static_cast<float>(y + 507),
                52.0f, 0xFFFFFFFF, ws::g_hudShowTopDlls ? "ON" : "OFF", 15.0f);

        // Corner presets
        AddText(static_cast<float>(x + 24), static_cast<float>(y + 542), 80.0f, g_colText, "Posicao:", 15.0f);
        const char* corners[4] = {"Sup.Esq", "Sup.Dir", "Inf.Esq", "Inf.Dir"};
        for (int c = 0; c < 4; ++c) {
            const float bx = static_cast<float>(x + 110 + c * 90);
            AddRect(bx, static_cast<float>(y + 538), 82.0f, 26.0f, g_colBtn);
            AddText(bx + 12.0f, static_cast<float>(y + 542), 72.0f, g_colText, corners[c], 14.0f);
        }
        AddText(static_cast<float>(x + 476), static_cast<float>(y + 543), 150.0f, g_colMuted, "ou arraste HUD", 13.0f);

        // Scale & MaxExtra
        char buf[160];
        AddText(static_cast<float>(x + 24), static_cast<float>(y + 578), 80.0f, g_colText, "Tamanho:", 15.0f);
        AddRect(static_cast<float>(x + 110), static_cast<float>(y + 574), 30.0f, 26.0f, g_colBtn);
        AddText(static_cast<float>(x + 121), static_cast<float>(y + 577), 20.0f, g_colText, "-", 17.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.0f%%", static_cast<double>(ws::g_hudScale * 100.0f));
        AddText(static_cast<float>(x + 148), static_cast<float>(y + 578), 52.0f, g_colAccent, buf, 15.0f);
        AddRect(static_cast<float>(x + 202), static_cast<float>(y + 574), 30.0f, 26.0f, g_colBtn);
        AddText(static_cast<float>(x + 212), static_cast<float>(y + 577), 20.0f, g_colText, "+", 17.0f);

        AddText(static_cast<float>(x + 265), static_cast<float>(y + 578), 85.0f, g_colText, "MaxExtra:", 15.0f);
        AddRect(static_cast<float>(x + 355), static_cast<float>(y + 574), 30.0f, 26.0f, g_colBtn);
        AddText(static_cast<float>(x + 366), static_cast<float>(y + 577), 20.0f, g_colText, "-", 17.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.2f ms", static_cast<double>(ws::g_maxExtraBudgetMs));
        AddText(static_cast<float>(x + 392), static_cast<float>(y + 578), 70.0f, g_colAccent, buf, 15.0f);
        AddRect(static_cast<float>(x + 465), static_cast<float>(y + 574), 30.0f, 26.0f, g_colBtn);
        AddText(static_cast<float>(x + 475), static_cast<float>(y + 577), 20.0f, g_colText, "+", 17.0f);

        // List size & sort controls
        AddText(static_cast<float>(x + 24), static_cast<float>(y + 616), 72.0f, g_colText, "Scripts:", 14.5f);
        AddRect(static_cast<float>(x + 92), static_cast<float>(y + 612), 26.0f, 24.0f, g_colBtn);
        AddText(static_cast<float>(x + 101), static_cast<float>(y + 614), 16.0f, g_colText, "-", 16.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%d", static_cast<int>(ws::g_hudTopScriptsCount));
        AddText(static_cast<float>(x + 124), static_cast<float>(y + 615), 26.0f, g_colAccent, buf, 14.5f);
        AddRect(static_cast<float>(x + 152), static_cast<float>(y + 612), 26.0f, 24.0f, g_colBtn);
        AddText(static_cast<float>(x + 160), static_cast<float>(y + 614), 16.0f, g_colText, "+", 16.0f);

        AddText(static_cast<float>(x + 196), static_cast<float>(y + 616), 54.0f, g_colText, "DLLs:", 14.5f);
        AddRect(static_cast<float>(x + 246), static_cast<float>(y + 612), 26.0f, 24.0f, g_colBtn);
        AddText(static_cast<float>(x + 255), static_cast<float>(y + 614), 16.0f, g_colText, "-", 16.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%d", static_cast<int>(ws::g_hudTopDllsCount));
        AddText(static_cast<float>(x + 278), static_cast<float>(y + 615), 26.0f, g_colAccent, buf, 14.5f);
        AddRect(static_cast<float>(x + 306), static_cast<float>(y + 612), 26.0f, 24.0f, g_colBtn);
        AddText(static_cast<float>(x + 314), static_cast<float>(y + 614), 16.0f, g_colText, "+", 16.0f);

        AddRect(static_cast<float>(x + 356), static_cast<float>(y + 612), 240.0f, 24.0f,
                ws::g_profilerSortByMax ? g_colSwitchOn : g_colBtn);
        AddText(static_cast<float>(x + 368), static_cast<float>(y + 615), 220.0f, g_colText,
                ws::g_profilerSortByMax ? "Ordem Scripts: Pico (max ms)" : "Ordem Scripts: Total (%)", 13.5f);

        // Live summary
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "Roll: %lld (%.1f/s) | Adapt: %lld | NullGuard: %ld | Erros skip: %lld",
                    ws::g_rollCalls, g_rollRate, ws::g_adaptiveCalls, ws::g_hostileNullPrevented, ws::g_unformatted);
        AddText(static_cast<float>(x + 22), static_cast<float>(y + 650), static_cast<float>(pw - 44), g_colMuted, buf, 14.0f);

        // Bottom buttons: Reset, Export CSV, Guardar
        AddRect(static_cast<float>(x + 20), static_cast<float>(y + ph - 44), 126.0f, 28.0f, g_colBtn);
        AddText(static_cast<float>(x + 30), static_cast<float>(y + ph - 40), 110.0f, g_colText, "Resetar Stats", 14.5f);

        AddRect(static_cast<float>(x + 158), static_cast<float>(y + ph - 44), 126.0f, 28.0f, g_colBtn);
        AddText(static_cast<float>(x + 170), static_cast<float>(y + ph - 40), 110.0f, g_colText,
                g_csvFlash ? "CSV Criado" : "Exportar CSV", 14.5f);

        AddText(static_cast<float>(x + 300), static_cast<float>(y + ph - 39), 200.0f, g_colMuted,
                "F5: Guardar  Esc: Fechar", 13.0f);

        AddRect(static_cast<float>(x + pw - 130), static_cast<float>(y + ph - 44), 110.0f, 28.0f, g_colSwitchOn);
        AddText(static_cast<float>(x + pw - 110), static_cast<float>(y + ph - 40), 90.0f, 0xFFFFFFFF,
                g_savedFlash ? "Guardado" : "Guardar", 15.0f);
    }

    if (ws::g_hudEnabled) {
        RenderHudOverlay(width, height, isOpen);
        InterlockedExchange(&g_hudDrawnInKhaos, 1);
    }
    FlushVertices(d, width, height);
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
        const bool had = g_mouseCaptured || g_dragging || g_draggingHud;
        g_mouseCaptured = false;
        g_dragging = false;
        g_draggingHud = false;
        g_savedFlash = false;
        g_csvFlash = false;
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
        if (g_draggingHud && (wp & MK_LBUTTON)) {
            int hx, hy, hw, hh;
            GetHudRect(g_width, g_height, hx, hy, hw, hh);
            int nx = mx - g_dragDX, ny = my - g_dragDY;
            if (nx < 0) nx = 0;
            if (ny < 0) ny = 0;
            if (nx + hw > g_width) nx = g_width - hw;
            if (ny + hh > g_height) ny = g_height - hh;
            ws::g_hudX = nx;
            ws::g_hudY = ny;
        } else if (g_dragging && (wp & MK_LBUTTON)) {
            g_panelX = mx - g_dragDX;
            g_panelY = my - g_dragDY;
        } else {
            g_dragging = false;
            g_draggingHud = false;
        }
        return menuOpen;
    }

    if (!menuOpen) return false;

    // Allow dragging the HUD overlay directly while KHA-OS menu is open
    if (ws::g_hudEnabled) {
        int hx, hy, hw, hh;
        GetHudRect(g_width, g_height, hx, hy, hw, hh);
        if (mx >= hx && mx <= hx + hw && my >= hy && my <= hy + hh) {
            g_draggingHud = true;
            g_dragDX = mx - hx;
            g_dragDY = my - hy;
            return true;
        }
    }

    const int x = g_panelX, y = g_panelY, pw = g_panelW, ph = g_panelH;
    if (mx < x || mx > x + pw || my < y || my > y + ph) return true;

    if (my < y + 44) {
        if (mx >= x + pw - 44) { InterlockedExchange(&g_open, 0); return true; }
        g_dragging = true;
        g_dragDX = mx - x;
        g_dragDY = my - y;
        return true;
    }

    // Module rows (9 rows)
    if (mx >= x + 18 && mx <= x + pw - 18) {
        for (int i = 0; i < 11; ++i) {
            const int rowY = y + 52 + i * 32;
            if (my >= rowY && my <= rowY + 28) {
                if (i == 0 && ws::g_noStackDumpsAvailable) ws::SetNoStackDumps(!ws::g_noStackDumpsOn);
                else if (i == 1 && ws::g_rolloverInstalled) ws::g_rolloverOn = !ws::g_rolloverOn;
                else if (i == 2) ws::g_adaptiveBudget = !ws::g_adaptiveBudget;
                else if (i == 3 && ws::g_errSkipInstalled) ws::g_errSkipOn = !ws::g_errSkipOn;
                else if (i == 4 && ws::g_gcFixInstalled) ws::SetGcBugFix(!ws::g_gcFixOn);
                else if (i == 5 && ws::g_arrayCapAvailable) ws::SetArrayCreateCap(!ws::g_arrayCapOn);
                else if (i == 6 && ws::g_safeIntDivInstalled) ws::SetSafeIntDiv(!ws::g_safeIntDivOn);
                else if (i == 7 && ws::g_hostileNullFixInstalled) ws::SetHostileNullFix(!ws::g_hostileNullFixOn);
                else if (i == 8 && ws::g_profilerInstalled) ws::g_profilerOn = !ws::g_profilerOn;
                else if (i == 9 && ws::g_dllProfilerInstalled) ws::g_dllProfilerOn = !ws::g_dllProfilerOn;
                else if (i == 10 && ws::g_fastOn) ws::g_paused = !ws::g_paused;
                return true;
            }
        }
        // Monitor HUD toggle row
        if (my >= y + 438 && my <= y + 466) {
            ws::g_hudEnabled = !ws::g_hudEnabled;
            return true;
        }
        // HUD Top Scripts toggle row
        if (my >= y + 470 && my <= y + 498) {
            ws::g_hudShowTopScripts = !ws::g_hudShowTopScripts;
            return true;
        }
        // HUD Top DLLs toggle row
        if (my >= y + 502 && my <= y + 530) {
            ws::g_hudShowTopDlls = !ws::g_hudShowTopDlls;
            return true;
        }
    }

    // Corner position presets
    if (my >= y + 538 && my <= y + 564) {
        int hx, hy, hw, hh;
        GetHudRect(g_width, g_height, hx, hy, hw, hh);
        for (int c = 0; c < 4; ++c) {
            const int bx = x + 110 + c * 90;
            if (mx >= bx && mx <= bx + 82) {
                if (c == 0) { ws::g_hudX = 16; ws::g_hudY = 16; }
                else if (c == 1) { ws::g_hudX = g_width - hw - 16; ws::g_hudY = 16; }
                else if (c == 2) { ws::g_hudX = 16; ws::g_hudY = g_height - hh - 16; }
                else if (c == 3) { ws::g_hudX = g_width - hw - 16; ws::g_hudY = g_height - hh - 16; }
                return true;
            }
        }
    }

    // HUD Scale & MaxExtraBudget controls
    if (my >= y + 574 && my <= y + 600) {
        if (mx >= x + 110 && mx <= x + 140) {
            float s = ws::g_hudScale - 0.10f;
            ws::g_hudScale = s < 0.70f ? 0.70f : s;
        } else if (mx >= x + 202 && mx <= x + 232) {
            float s = ws::g_hudScale + 0.10f;
            ws::g_hudScale = s > 1.80f ? 1.80f : s;
        } else if (mx >= x + 355 && mx <= x + 385) {
            float v = ws::g_maxExtraBudgetMs - 0.25f;
            ws::g_maxExtraBudgetMs = v < 0.25f ? 0.25f : v;
        } else if (mx >= x + 465 && mx <= x + 495) {
            float v = ws::g_maxExtraBudgetMs + 0.25f;
            ws::g_maxExtraBudgetMs = v > 5.0f ? 5.0f : v;
        }
        return true;
    }

    // List size & sort controls
    if (my >= y + 612 && my <= y + 636) {
        if (mx >= x + 92 && mx <= x + 118) {
            int v = ws::g_hudTopScriptsCount - 1;
            ws::g_hudTopScriptsCount = v < 3 ? 3 : v;
        } else if (mx >= x + 152 && mx <= x + 178) {
            int v = ws::g_hudTopScriptsCount + 1;
            ws::g_hudTopScriptsCount = v > ws::kMaxTopScripts ? ws::kMaxTopScripts : v;
        } else if (mx >= x + 246 && mx <= x + 272) {
            int v = ws::g_hudTopDllsCount - 1;
            ws::g_hudTopDllsCount = v < 2 ? 2 : v;
        } else if (mx >= x + 306 && mx <= x + 332) {
            int v = ws::g_hudTopDllsCount + 1;
            ws::g_hudTopDllsCount = v > ws::kMaxTopDlls ? ws::kMaxTopDlls : v;
        } else if (mx >= x + 356 && mx <= x + 596) {
            ws::g_profilerSortByMax = !ws::g_profilerSortByMax;
            ws::RefreshProfilerSnapshot();
        }
        return true;
    }

    // Bottom buttons
    if (my >= y + ph - 46 && my <= y + ph - 12) {
        if (mx >= x + 20 && mx <= x + 146) ResetStats();
        else if (mx >= x + 158 && mx <= x + 284) { g_csvFlash = ws::ExportProfilerCsv(); }
        else if (mx >= x + pw - 135 && mx <= x + pw - 15) { ws::SaveIniSettings(); g_savedFlash = true; }
        return true;
    }
    return true;
}
