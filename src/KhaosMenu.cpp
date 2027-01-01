// KHA-OS configuration menu, persistent DX9 HUD overlay & Real-Time Log / Analyzer.
#include "Common.h"
#include "KhaosAPI.h"
#include "KhaosThemeAPI.h"
#include <d3d9.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cstdlib>
#include <cctype>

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
int g_panelX = 0, g_panelY = 0, g_panelW = 650, g_panelH = 736;

// Lightweight inline localization helper: 0=ENG (base), 1=PT-BR, 2=ES
inline const char* Tr(const char* en, const char* pt, const char* es) {
    const int lang = ws::g_language;
    if (lang == 1) return pt;
    if (lang == 2) return es;
    return en;
}
int g_dragDX = 0, g_dragDY = 0;
bool g_positioned = false, g_dragging = false, g_draggingHud = false;
bool g_savedFlash = false, g_csvFlash = false;
bool g_mouseCaptured = false;

// Full Real-Time Log & Analyzer state
int g_fpTab = 0;  // 0=Visao Geral, 1=Papyrus, 2=DLLs & FPS, 3=Log Tempo Real
bool g_fpRolling = false;
int g_fpScriptSort = 0;  // 0=Total%, 1=Avg, 2=Max, 3=Calls/s, 4=Slices, 5=TotalMs, 6=Name
bool g_fpScriptAsc = false;
bool g_fpDllHitch = false;
bool g_fpDllBlame = true;
bool g_fpDllModsOnly = true;
int g_fpDllSort = 4;     // 0=Name, 1=Bucket, 2=Self%, 3=Hitch%, 4=Blame%, 5=Hits
bool g_fpDllAsc = false;
int g_fpScroll[4] = {};
ws::TopScriptInfo g_fpScripts[ws::kMaxAllScripts] = {};
ws::TopDllInfo g_fpDlls[ws::kMaxAllDlls] = {};
ws::LogEvent g_fpLogs[ws::kMaxLogEvents] = {};
float g_fpFrames[ws::kFrameHistory] = {};

IDirect3DDevice9* g_device = nullptr;
IDirect3DTexture9* g_atlas = nullptr;
float g_advance[128] = {};
std::vector<Vertex> g_vertices;
SHORT g_polledKeys[256] = {};

// Persistent D3D9 hooks: EndScene (slot 42, primary inside active scene) + Present (slot 17, fallback & reset)
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using EndSceneFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
PresentFn g_origPresent = nullptr;
EndSceneFn g_origEndScene = nullptr;
void** g_presentSlot = nullptr;
void** g_endSceneSlot = nullptr;
volatile LONG g_hudDrawnInKhaos = 0;
volatile LONG g_loggedEndSceneHud = 0;
volatile LONG g_loggedPresentHud = 0;
volatile LONG g_loggedStateBlockErr = 0;
volatile LONG g_loggedBeginSceneErr = 0;
volatile LONG g_loggedSkippedRt = 0;

// In-game Mod INI Viewer / Editor state
struct IniEntry {
    char section[64];
    char key[64];
    char value[128];
    bool isSection;
    bool isBool;
    bool isFloat;
    bool isInt;
    bool dirty;
};
std::vector<IniEntry> g_iniEntries;
bool g_iniModalOpen = false;
char g_iniPath[MAX_PATH] = {};
char g_iniModName[80] = {};
int g_iniScroll = 0;
bool g_iniSavedFlash = false;
bool g_iniNotFound = false;
struct ScrollbarState {
    bool valid;
    float x, y, w, h;
    float thumbY, thumbH;
    int maxScr;
    int targetId;  // 1=tab1, 2=tab2, 3=tab3, 4=ini
};
ScrollbarState g_activeSb = {};
bool g_draggingSb = false;
float g_dragSbOffsetY = 0.0f;
void DrawScrollbar(float x, float y, float h, int count, int maxRows, int scrollPos, int targetId);
void RenderIniModal(int screenW, int screenH);

// Live telemetry sampled every 250 ms
constexpr int kGraphPoints = 240;  // 60 seconds @ 4 Hz
float g_fps = 0.0f, g_frameMs = 0.0f;
float g_graphQueue[kGraphPoints] = {};
int g_graphN = 0;
LONG64 g_lastSampleTick = 0, g_lastFrameTick = 0, g_frameCount = 0, g_freq = 1;
LONG64 g_prevRollCalls = 0, g_prevAdaptCalls = 0;
float g_rollRate = 0.0f, g_adaptRate = 0.0f;

// Theme colors (synced from KHA-OS if available)
DWORD g_colBg = 0xF212151B;        // Nordic matte obsidian-slate
DWORD g_colHeader = 0xFF1A1F28;    // Nordic dark slate header
DWORD g_colAccent = 0xFFC9A86A;    // Nordic brushed gold
DWORD g_colText = 0xFFECE8DF;      // Nordic warm ivory
DWORD g_colMuted = 0xFF8C96A5;     // Nordic iron slate
DWORD g_colBtn = 0xFF232A35;       // Nordic flat control surface
DWORD g_colSwitchOn = 0xFF2F5642;  // Nordic pine green
DWORD g_colSwitchOff = 0xFF5D3438; // Nordic rust red
DWORD g_colGood = 0xFF86C49A;
DWORD g_colWarn = 0xFFE0BE70;
DWORD g_colBad = 0xFFDB7C7C;
DWORD g_colPlot = 0xFF7FA8C9;      // Nordic frost blue
// Dedicated Nordic palette for the Full Profiler (immune to legacy KHA-OS theme snapshot overwrites).
constexpr DWORD kNordicBg      = 0xF50E1015;
constexpr DWORD kNordicHeader  = 0xFF151922;
constexpr DWORD kNordicBorder  = 0xFF565E6B;
constexpr DWORD kNordicRule    = 0xFF282E3A;
constexpr DWORD kNordicAccent  = 0xFFC9A86A;
constexpr DWORD kNordicText    = 0xFFF2F0EA;
constexpr DWORD kNordicMuted   = 0xFF8B94A3;
constexpr DWORD kNordicHover   = 0xFF222834;

int g_spCursorX = -1, g_spCursorY = -1;
int g_spPrevMouseX = -1, g_spPrevMouseY = -1;
bool g_spPrevLBtn = false, g_spPrevUp = false, g_spPrevDown = false;
bool g_spPrevPgUp = false, g_spPrevPgDn = false;
bool g_spPrevTabKeys[4] = {};

// Dynamic zero-dependency XInput loader for Gamepad support inside the Profiler.
struct XInputGamepadState {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};
struct XInputStateLocal {
    DWORD dwPacketNumber;
    XInputGamepadState Gamepad;
};
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XInputStateLocal*);
XInputGetStateFn g_xinputGetState = nullptr;
bool g_xinputTried = false;
WORD g_gpPrevButtons = 0;
DWORD g_gpLastTick = 0;

constexpr WORD kGpDpadUp    = 0x0001;
constexpr WORD kGpDpadDown  = 0x0002;
constexpr WORD kGpDpadLeft  = 0x0004;
constexpr WORD kGpDpadRight = 0x0008;
constexpr WORD kGpLB        = 0x0100;
constexpr WORD kGpRB        = 0x0200;
constexpr WORD kGpA         = 0x1000;
constexpr WORD kGpB         = 0x2000;

void EnsureXInput() {
    if (g_xinputTried) return;
    g_xinputTried = true;
    const char* dlls[] = {"xinput1_4.dll", "xinput9_1_0.dll", "xinput1_3.dll"};
    for (const char* name : dlls) {
        HMODULE m = LoadLibraryA(name);
        if (m) {
            g_xinputGetState = reinterpret_cast<XInputGetStateFn>(GetProcAddress(m, "XInputGetState"));
            if (g_xinputGetState) {
                ws::Line("Profiler: XInput gamepad support ready (%s)", name);
                return;
            }
        }
    }
}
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
    // Keep Xarxes's Nordic palette locked; only sync plot accent if desired.
    (void)snap;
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
    if (ws::g_hudCompact) {
        hw = static_cast<int>(236.0f * s);
        hh = static_cast<int>(30.0f * s);
        if (hw > screenW) hw = screenW;
        if (hh > screenH) hh = screenH;
        hx = ws::g_hudX < 0 ? (screenW - hw - 16) : static_cast<int>(ws::g_hudX);
        hy = static_cast<int>(ws::g_hudY);
        if (hx < 0) hx = 0;
        if (hy < 0) hy = 0;
        if (hx + hw > screenW) hx = screenW - hw;
        if (hy + hh > screenH) hy = screenH - hh;
        return;
    }
    const bool showTop = ws::g_hudShowTopScripts && ws::g_profilerInstalled;
    const bool showDlls = ws::g_hudShowTopDlls && ws::g_dllProfilerInstalled;
    hw = static_cast<int>(((showTop || showDlls) ? 312.0f : 284.0f) * s);
    int sRows = ws::g_hudTopScriptsCount;
    if (sRows < 3) sRows = 3;
    if (sRows > ws::kMaxTopScripts) sRows = ws::kMaxTopScripts;
    int dRows = ws::g_hudTopDllsCount;
    if (dRows < 2) dRows = 2;
    if (dRows > ws::kMaxTopDlls) dRows = ws::kMaxTopDlls;
    float baseH = 130.0f;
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

void GetFullRect(int screenW, int screenH, int& fx, int& fy, int& fw, int& fh) {
    fw = static_cast<int>(screenW * 0.90f);
    fh = static_cast<int>(screenH * 0.88f);
    if (fw > screenW - 24) fw = screenW - 24;
    if (fh > screenH - 24) fh = screenH - 24;
    if (fw < 560) fw = screenW;
    if (fh < 380) fh = screenH;
    fx = (screenW - fw) / 2;
    fy = (screenH - fh) / 2;
}

const char* BucketLabel(uint8_t b) {
    switch (b) {
        case 0: return "TESV Engine";
        case 1: return "SKSE / Mods";
        case 2: return "Render / D3D9";
        case 3: return "Driver GPU";
        case 4: return "Wait / Kernel";
        default: return "Outro";
    }
}

DWORD BucketColor(uint8_t b) {
    switch (b) {
        case 0: return g_colPlot;
        case 1: return g_colAccent;
        case 2: return g_colGood;
        case 3: return g_colBad;
        case 4: return g_colWarn;
        default: return g_colMuted;
    }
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
    d->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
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
        g_lastFrameTick = now.QuadPart;
    }

    if (g_lastFrameTick != 0 && now.QuadPart > g_lastFrameTick) {
        const float dtMs = static_cast<float>(static_cast<double>(now.QuadPart - g_lastFrameTick) * 1000.0 / static_cast<double>(g_freq));
        if (dtMs > 0.05f && dtMs < 5000.0f) ws::RecordFrameTimeMs(dtMs);
    }
    g_lastFrameTick = now.QuadPart;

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
    for (int i = 0; i < 4; ++i) g_fpScroll[i] = 0;
    ws::ResetProfiler();
    ws::ResetDllProfiler();
    ws::ClearLogEvents();
}

void RenderBucketBars(float x, float y, float w, float rowH, float fontPx) {
    ws::BucketStat bs[ws::kDllBuckets] = {};
    ws::GetDllBuckets(bs);
    const float labelW = 128.0f;
    const float valW = 148.0f;
    const float barX = x + labelW;
    const float barW = w - labelW - valW;
    char buf[96];

    for (int i = 0; i < ws::kDllBuckets; ++i) {
        const float ry = y + i * rowH;
        const float bh = rowH - 6.0f;
        AddText(x, ry + 1.0f, labelW - 6.0f, g_colText, bs[i].name ? bs[i].name : BucketLabel(static_cast<uint8_t>(i)), fontPx);
        if (barW > 40.0f) {
            AddRect(barX, ry + 2.0f, barW, bh, 0xA0090C10);
            float pAll = bs[i].sharePct;
            if (pAll < 0.0f) pAll = 0.0f;
            if (pAll > 100.0f) pAll = 100.0f;
            float pHitch = bs[i].hitchPct;
            if (pHitch < 0.0f) pHitch = 0.0f;
            if (pHitch > 100.0f) pHitch = 100.0f;
            const float halfH = bh * 0.46f;
            if (pAll > 0.2f) AddRect(barX, ry + 2.0f, barW * (pAll / 100.0f), halfH, BucketColor(static_cast<uint8_t>(i)));
            if (pHitch > 0.2f) AddRect(barX, ry + 2.0f + halfH + 1.0f, barW * (pHitch / 100.0f), halfH, g_colBad);
        }
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "G:%4.1f%%  H:%4.1f%%", bs[i].sharePct, bs[i].hitchPct);
        AddText(x + w - valW + 8.0f, ry + 1.0f, valW - 8.0f, g_colMuted, buf, fontPx - 1.0f);
    }
}

void RenderFullProfiler(int screenW, int screenH) {
    g_activeSb.valid = false;
    int fx, fy, fw, fh;
    GetFullRect(screenW, screenH, fx, fy, fw, fh);
    const float x = static_cast<float>(fx), y = static_cast<float>(fy);
    const float w = static_cast<float>(fw), h = static_cast<float>(fh);
    const float pad = 16.0f;
    char buf[220];

    // Backdrop + crisp Nordic frame with corner ticks
    AddRect(0.0f, 0.0f, static_cast<float>(screenW), static_cast<float>(screenH), 0xB006070A);
    AddRect(x, y, w, h, kNordicBg);
    AddRect(x, y, w, 1.0f, kNordicBorder);
    AddRect(x, y + h - 1.0f, w, 1.0f, kNordicBorder);
    AddRect(x, y, 1.0f, h, kNordicBorder);
    AddRect(x + w - 1.0f, y, 1.0f, h, kNordicBorder);
    // Nordic corner diamond accents
    AddRect(x, y, 18.0f, 2.0f, kNordicAccent);
    AddRect(x, y, 2.0f, 18.0f, kNordicAccent);
    AddRect(x + w - 18.0f, y, 18.0f, 2.0f, kNordicAccent);
    AddRect(x + w - 2.0f, y, 2.0f, 18.0f, kNordicAccent);
    AddRect(x, y + h - 2.0f, 18.0f, 2.0f, kNordicAccent);
    AddRect(x + w - 18.0f, y + h - 2.0f, 18.0f, 2.0f, kNordicAccent);

    // Header band
    AddRect(x + 1.0f, y + 1.0f, w - 2.0f, 36.0f, kNordicHeader);
    AddRect(x, y + 37.0f, w, 1.0f, kNordicRule);
    AddText(x + pad, y + 10.0f, w - 260.0f, kNordicText, "XARXES  -  FRAMESMITH  |  PROFILER", 17.0f);
    const bool hoverClose = (g_spCursorX >= fx + fw - 40 && g_spCursorX <= fx + fw - 8 &&
                             g_spCursorY >= fy + 6 && g_spCursorY <= fy + 32);
    AddRect(x + w - 38.0f, y + 7.0f, 28.0f, 23.0f, hoverClose ? g_colSwitchOff : kNordicHover);
    AddRect(x + w - 38.0f, y + 7.0f, 28.0f, 1.0f, kNordicBorder);
    AddText(x + w - 29.0f, y + 9.0f, 18.0f, kNordicText, "X", 15.0f);

    // Flat Nordic underline tabs (no chunky boxes)
    const char* tabs[4] = {Tr("OVERVIEW", "VISAO GERAL", "RESUMEN"), "PAPYRUS", Tr("DLLS & FPS", "DLLS & FPS", "DLLS Y FPS"), Tr("LIVE LOG", "LOG AO VIVO", "LOG EN VIVO")};
    const float tabY = y + 40.0f, tabH = 29.0f, tabGap = 6.0f;
    const float tabW = (w - pad * 2.0f - tabGap * 3.0f) / 4.0f;
    AddRect(x + pad, tabY + tabH, w - pad * 2.0f, 1.0f, kNordicRule);
    for (int t = 0; t < 4; ++t) {
        const float tx = x + pad + t * (tabW + tabGap);
        const bool active = (g_fpTab == t);
        if (active) {
            AddRect(tx, tabY, tabW, tabH, kNordicHover);
            AddRect(tx, tabY + tabH - 2.0f, tabW, 2.5f, kNordicAccent);
        }
        AddText(tx + 14.0f, tabY + 6.0f, tabW - 24.0f, active ? kNordicAccent : kNordicMuted, tabs[t], 14.0f);
    }

    // Bottom Nordic control hint strip
    AddRect(x + 1.0f, y + h - 25.0f, w - 2.0f, 24.0f, kNordicHeader);
    AddRect(x, y + h - 26.0f, w, 1.0f, kNordicRule);
    AddText(x + pad, y + h - 20.0f, w - pad * 2.0f, kNordicMuted,
            "[Mouse / L-Stick] Cursor   [Click / A] Select   [1-4 / LB-RB] Tabs   [Arrows / D-Pad] Scroll   [ESC / B] Close", 12.0f);

    const float cy = tabY + tabH + 12.0f;
    const float ch = h - (cy - y) - 34.0f;
    const float cw = w - pad * 2.0f;
    const float cx = x + pad;

    if (g_fpTab == 0) {
        // --- Tab 0: Visao Geral ---
        const ws::FrameStats fs = ws::GetFrameStats();
        const int nFrames = ws::CopyFrameHistory(g_fpFrames, ws::kFrameHistory);
        const float hitchMs = ws::g_hitchThresholdMs;

        _snprintf_s(buf, sizeof buf, _TRUNCATE,
                    "FPS: %.1f  |  Cur: %.1fms  Avg: %.1fms  p95: %.1fms  p99: %.1fms  Worst: %.1fms  |  Hitches (>=%.0fms): %u",
                    fs.fps, fs.curMs, fs.avgMs, fs.p95Ms, fs.p99Ms, fs.worstMs, hitchMs, fs.hitchCount);
        AddText(cx, cy, cw, g_colText, buf, 14.0f);

        // 240-frame bar chart
        const float gx = cx, gy = cy + 24.0f;
        const float gh = (ch * 0.40f > 190.0f) ? 190.0f : (ch * 0.40f < 100.0f ? 100.0f : ch * 0.40f);
        AddRect(gx, gy, cw, gh, 0xC0090C10);

        float maxMs = hitchMs * 1.6f;
        if (maxMs < 35.0f) maxMs = 35.0f;
        for (int i = 0; i < nFrames; ++i)
            if (g_fpFrames[i] > maxMs) maxMs = g_fpFrames[i];
        if (maxMs > 200.0f) maxMs = 200.0f;

        // Guide lines: 16.7ms (60 FPS) & hitch threshold
        const float y60 = gy + gh - (16.7f / maxMs) * (gh - 4.0f);
        if (y60 > gy + 2.0f && y60 < gy + gh - 2.0f) AddRect(gx, y60, cw, 1.0f, 0x608FD18F);
        const float yHitch = gy + gh - (hitchMs / maxMs) * (gh - 4.0f);
        if (yHitch > gy + 2.0f && yHitch < gy + gh - 2.0f) AddRect(gx, yHitch, cw, 1.0f, 0x80E58A8A);

        const float bw = cw / static_cast<float>(ws::kFrameHistory);
        for (int i = 0; i < nFrames; ++i) {
            float v = g_fpFrames[i];
            if (v > maxMs) v = maxMs;
            const float bh = (v / maxMs) * (gh - 4.0f);
            if (bh > 0.5f) {
                const DWORD col = v >= hitchMs ? g_colBad : (v >= 16.7f ? g_colWarn : g_colGood);
                AddRect(gx + i * bw, gy + gh - bh, bw > 1.2f ? bw - 0.5f : 1.0f, bh, col);
            }
        }
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "Escala max: %.0fms  |  Verde <16.7ms  Amarelo <%.0fms  Vermelho >=%.0fms", maxMs, hitchMs, hitchMs);
        AddText(gx + 6.0f, gy + 4.0f, cw - 12.0f, g_colMuted, buf, 11.5f);

        // Engine stats card
        const float ey = gy + gh + 14.0f;
        AddRect(cx, ey, cw, 54.0f, g_colHeader);
        const LONG q = ws::g_lastMsgWaiting;
        const DWORD qCol = q > 10 ? g_colBad : (q == 0 ? g_colGood : g_colAccent);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "Fila Papyrus (msgWaiting): %ld", q);
        AddText(cx + 12.0f, ey + 7.0f, cw * 0.45f, qCol, buf, 14.5f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "Rollover: %lld (%.1f/s)   |   AdaptiveBudget: %lld (%.1f/s)",
                    ws::g_rollCalls, g_rollRate, ws::g_adaptiveCalls, g_adaptRate);
        AddText(cx + 12.0f, ey + 29.0f, cw - 24.0f, g_colText, buf, 13.5f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "NullGuard: %ld   |   Erros skip: %lld", ws::g_hostileNullPrevented, ws::g_unformatted);
        AddText(cx + cw * 0.55f, ey + 7.0f, cw * 0.43f, g_colMuted, buf, 13.5f);

        // Subsystem buckets
        const float by = ey + 70.0f;
        AddText(cx, by, cw, g_colAccent, "Subsistema CPU Main Thread (G = Geral %  |  H = Apenas Hitches %)", 14.0f);
        RenderBucketBars(cx, by + 22.0f, cw, 24.0f, 13.5f);
    } else if (g_fpTab == 1) {
        // --- Tab 1: Papyrus Scripts ---
        const int count = ws::CopyAllScripts(g_fpScripts, ws::kMaxAllScripts, g_fpRolling, g_fpScriptSort, g_fpScriptAsc);

        // Toolbar
        AddRect(cx, cy, 118.0f, 26.0f, g_fpRolling ? g_colBtn : g_colSwitchOn);
        AddText(cx + 10.0f, cy + 4.0f, 100.0f, 0xFFFFFFFF, g_fpRolling ? Tr("Window: 10s", "Janela: 10s", "Ventana: 10s") : Tr("Window: Session", "Janela: Sessao", "Ventana: Sesion"), 13.0f);

        const char* sorts[5] = {"Total%", "Avg", "Max", "Calls/s", "Slices"};
        for (int s = 0; s < 5; ++s) {
            const float bx = cx + 130.0f + s * 78.0f;
            AddRect(bx, cy, 72.0f, 26.0f, g_fpScriptSort == s ? g_colSwitchOn : g_colBtn);
            AddText(bx + 10.0f, cy + 4.0f, 56.0f, 0xFFFFFFFF, sorts[s], 12.5f);
        }
        _snprintf_s(buf, sizeof buf, _TRUNCATE, Tr("%d scripts (click header)", "%d scripts (clique na coluna)", "%d scripts (clic en columna)"), count);
        AddText(cx + cw - 220.0f, cy + 5.0f, 216.0f, g_colMuted, buf, 12.0f);

        // Column headers (clickable)
        const float hy = cy + 34.0f;
        AddRect(cx, hy, cw, 24.0f, g_colHeader);
        const float cName = cx + 8.0f;
        const float cTotPct = cx + cw - 418.0f;
        const float cTotMs = cx + cw - 348.0f;
        const float cAvg = cx + cw - 270.0f;
        const float cMax = cx + cw - 196.0f;
        const float cRate = cx + cw - 122.0f;
        const float cSlices = cx + cw - 62.0f;
        auto drawSCol = [&](float hx, float hw, int colId, const char* label) {
            const bool active = (g_fpScriptSort == colId);
            if (active) AddRect(hx - 4.0f, hy + 21.5f, hw, 2.5f, g_colAccent);
            char hbuf[40];
            _snprintf_s(hbuf, sizeof hbuf, _TRUNCATE, active ? (g_fpScriptAsc ? "%s ^" : "%s v") : "%s", label);
            AddText(hx, hy + 4.0f, hw - 4.0f, active ? 0xFFFFFFFF : g_colAccent, hbuf, 12.0f);
        };
        drawSCol(cName, cw - 432.0f, 6, "Script");
        drawSCol(cTotPct, 66.0f, 0, g_fpRolling ? "10s %" : "Total %");
        drawSCol(cTotMs, 74.0f, 5, g_fpRolling ? "10s ms" : "Total ms");
        drawSCol(cAvg, 70.0f, 1, "Avg ms");
        drawSCol(cMax, 70.0f, 2, "Max ms");
        drawSCol(cRate, 58.0f, 3, "Calls/s");
        drawSCol(cSlices, 58.0f, 4, "Slices");

        float maxBar = 0.01f;
        for (int i = 0; i < count; ++i) {
            const float pv = g_fpRolling ? g_fpScripts[i].rollPct : g_fpScripts[i].sharePct;
            if (pv > maxBar) maxBar = pv;
        }

        const float listY = hy + 26.0f;
        const float rowH = 19.5f;
        const int maxRows = static_cast<int>((ch - (listY - cy)) / rowH);
        int& scr = g_fpScroll[1];
        const int maxScr = count > maxRows ? (count - maxRows) : 0;
        if (scr > maxScr) scr = maxScr;
        if (scr < 0) scr = 0;
        DrawScrollbar(cx + cw - 8.0f, listY, maxRows * rowH, count, maxRows, scr, 1);
        const float rowBgW = (count > maxRows) ? (cw - 12.0f) : cw;

        for (int r = 0; r < maxRows && (scr + r) < count; ++r) {
            const ws::TopScriptInfo& ts = g_fpScripts[scr + r];
            const float ry = listY + r * rowH;
            if ((r & 1) == 1) AddRect(cx, ry, rowBgW, rowH, 0x35252E38);
            const float pct = g_fpRolling ? ts.rollPct : ts.sharePct;
            const float ms = g_fpRolling ? ts.rollMs : ts.totalMs;
            const LONG64 sl = g_fpRolling ? ts.rollSlices : ts.slices;
            const bool hot = (ts.maxUs >= 15000.0f) || (pct >= 15.0f);
            const bool warm = !hot && (ts.maxUs >= 5000.0f || pct >= 6.0f);
            const DWORD rc = hot ? g_colBad : (warm ? 0xFFF2C97D : g_colText);
            // Subtle proportional heat bar behind name column
            const float ratio = pct / maxBar;
            if (ratio > 0.01f) {
                const float bw = (cw - 12.0f) * (ratio > 1.0f ? 1.0f : ratio);
                AddRect(cx + 2.0f, ry + 1.0f, bw, rowH - 2.0f, hot ? 0x2AE58A8A : (warm ? 0x24F2C97D : 0x1F5EC4C4));
            }
            if (ts.calm) {
                char cbuf[80];
                _snprintf_s(cbuf, sizeof cbuf, _TRUNCATE, "[CALM] %s", ts.name);
                AddText(cName, ry + 2.5f, cw - 436.0f, g_colAccent, cbuf, 12.5f);
            } else {
                AddText(cName, ry + 2.5f, cw - 436.0f, rc, ts.name, 12.5f);
            }
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%5.1f%%", pct);
            AddText(cTotPct, ry + 2.5f, 64.0f, rc, buf, 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%7.1f", ms);
            AddText(cTotMs, ry + 2.5f, 72.0f, g_colMuted, buf, 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%6.2f", ts.avgMs);
            AddText(cAvg, ry + 2.5f, 68.0f, g_colMuted, buf, 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%6.2f", ts.maxUs / 1000.0f);
            AddText(cMax, ry + 2.5f, 68.0f, ts.maxUs >= 15000.0f ? g_colBad : g_colMuted, buf, 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%5.1f", ts.slicesPerSec);
            AddText(cRate, ry + 2.5f, 56.0f, g_colMuted, buf, 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%lld", sl);
            AddText(cSlices, ry + 2.5f, 56.0f, g_colMuted, buf, 12.0f);
        }
    } else if (g_fpTab == 2) {
        // --- Tab 2: DLLs & FPS (focused on Mods by default) ---
        const int count = ws::CopyAllDlls(g_fpDlls, ws::kMaxAllDlls, g_fpDllHitch, g_fpDllBlame,
                                          g_fpDllModsOnly, g_fpDllSort, g_fpDllAsc);
        ws::BucketStat bs[ws::kDllBuckets] = {};
        ws::GetDllBuckets(bs);

        // Toolbar
        AddRect(cx, cy, 118.0f, 26.0f, g_fpDllModsOnly ? g_colSwitchOn : g_colBtn);
        AddText(cx + 10.0f, cy + 4.0f, 102.0f, 0xFFFFFFFF, g_fpDllModsOnly ? Tr("Filter: Mods Only", "Filtro: So Mods", "Filtro: Solo Mods") : Tr("Filter: All", "Filtro: Todos", "Filtro: Todos"), 12.5f);

        AddRect(cx + 126.0f, cy, 104.0f, 26.0f, g_fpDllHitch ? g_colSwitchOff : g_colSwitchOn);
        AddText(cx + 135.0f, cy + 4.0f, 88.0f, 0xFFFFFFFF, g_fpDllHitch ? Tr("Mode: Hitch", "Modo: Hitch", "Modo: Hitch") : Tr("Mode: Overall", "Modo: Geral", "Modo: General"), 12.5f);

        AddRect(cx + 238.0f, cy, 104.0f, 26.0f, g_fpDllBlame ? g_colSwitchOn : g_colBtn);
        AddText(cx + 247.0f, cy + 4.0f, 88.0f, 0xFFFFFFFF, g_fpDllBlame ? "Stack: Blame" : "Stack: Self", 12.5f);

        AddText(cx + 354.0f, cy + 5.0f, 64.0f, g_colText, "Hitch:", 12.5f);
        AddRect(cx + 402.0f, cy, 24.0f, 26.0f, g_colBtn);
        AddText(cx + 410.0f, cy + 3.0f, 16.0f, 0xFFFFFFFF, "-", 15.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.0fms", ws::g_hitchThresholdMs);
        AddText(cx + 431.0f, cy + 5.0f, 44.0f, g_colAccent, buf, 12.5f);
        AddRect(cx + 474.0f, cy, 24.0f, 26.0f, g_colBtn);
        AddText(cx + 481.0f, cy + 3.0f, 16.0f, 0xFFFFFFFF, "+", 15.0f);

        _snprintf_s(buf, sizeof buf, _TRUNCATE, "Mods: %.1f%%  |  %d %s",
                    g_fpDllHitch ? bs[1].hitchPct : bs[1].sharePct,
                    count, g_fpDllModsOnly ? "mods" : "modulos");
        AddText(cx + cw - 208.0f, cy + 5.0f, 204.0f, g_colAccent, buf, 12.0f);

        // Compact bucket strip
        RenderBucketBars(cx, cy + 34.0f, cw, 19.0f, 12.0f);

        const float hy = cy + 136.0f;
        AddRect(cx, hy, cw, 24.0f, g_colHeader);
        const float cName = cx + 8.0f;
        const float cBuck = cx + cw - 442.0f;
        const float cAll = cx + cw - 316.0f;
        const float cHitch = cx + cw - 246.0f;
        const float cBlame = cx + cw - 176.0f;
        const float cHits = cx + cw - 108.0f;
        const float cIni = cx + cw - 50.0f;
        auto drawDCol = [&](float hx, float hw, int colId, const char* label) {
            const bool active = (g_fpDllSort == colId);
            if (active) AddRect(hx - 4.0f, hy + 21.5f, hw, 2.5f, g_colAccent);
            char hbuf[40];
            _snprintf_s(hbuf, sizeof hbuf, _TRUNCATE, active ? (g_fpDllAsc ? "%s ^" : "%s v") : "%s", label);
            AddText(hx, hy + 4.0f, hw - 4.0f, active ? 0xFFFFFFFF : g_colAccent, hbuf, 12.0f);
        };
        drawDCol(cName, cw - 456.0f, 0, g_fpDllModsOnly ? "Mod / SKSE DLL" : "Modulo / DLL");
        drawDCol(cBuck, 122.0f, 1, "Subsistema");
        drawDCol(cAll, 66.0f, 2, "Geral %");
        drawDCol(cHitch, 66.0f, 3, "Hitch %");
        drawDCol(cBlame, 66.0f, 4, "Blame %");
        drawDCol(cHits, 52.0f, 5, "Hits");
        AddText(cIni + 2.0f, hy + 4.0f, 34.0f, g_colAccent, "INI", 12.0f);

        float maxBar = 0.01f;
        for (int i = 0; i < count; ++i) {
            const float pv = g_fpDllHitch ? g_fpDlls[i].hitchPct : (g_fpDllBlame ? g_fpDlls[i].blamePct : g_fpDlls[i].sharePct);
            if (pv > maxBar) maxBar = pv;
        }

        const float listY = hy + 26.0f;
        const float rowH = 19.5f;
        const int maxRows = static_cast<int>((ch - (listY - cy)) / rowH);
        int& scr = g_fpScroll[2];
        const int maxScr = count > maxRows ? (count - maxRows) : 0;
        if (scr > maxScr) scr = maxScr;
        if (scr < 0) scr = 0;
        DrawScrollbar(cx + cw - 8.0f, listY, maxRows * rowH, count, maxRows, scr, 2);
        const float rowBgW = (count > maxRows) ? (cw - 12.0f) : cw;

        if (count == 0 && g_fpDllModsOnly) {
            AddText(cx + 12.0f, listY + 12.0f, cw - 24.0f, g_colMuted,
                    Tr("No mod DLL samples yet (play or switch to 'Filter: All').", "Sem amostras de DLLs de mods ainda (jogue ou alterne para 'Filtro: Todos').", "Sin muestras de DLLs de mods aun (juega o cambia a 'Filtro: Todos')."), 12.5f);
        }

        for (int r = 0; r < maxRows && (scr + r) < count; ++r) {
            const ws::TopDllInfo& td = g_fpDlls[scr + r];
            const float ry = listY + r * rowH;
            if ((r & 1) == 1) AddRect(cx, ry, rowBgW, rowH, 0x35252E38);
            const float pct = g_fpDllHitch ? td.hitchPct : (g_fpDllBlame ? td.blamePct : td.sharePct);
            const bool hot = g_fpDllHitch ? (td.hitchPct >= 15.0f) : (pct >= 12.0f);
            const bool warm = !hot && (pct >= 4.0f);
            const DWORD rc = hot ? g_colBad : (warm ? 0xFFF2C97D : g_colText);
            // Subtle proportional heat bar across row
            const float ratio = pct / maxBar;
            if (ratio > 0.01f) {
                const float bw = (cw - 12.0f) * (ratio > 1.0f ? 1.0f : ratio);
                AddRect(cx + 2.0f, ry + 1.0f, bw, rowH - 2.0f, hot ? 0x2CE58A8A : (warm ? 0x24F2C97D : 0x205EC4C4));
            }
            if (td.calm) {
                char cbuf[64];
                _snprintf_s(cbuf, sizeof cbuf, _TRUNCATE, "[CALM] %s", td.name);
                AddText(cName, ry + 2.5f, cw - 460.0f, g_colAccent, cbuf, 12.5f);
            } else {
                AddText(cName, ry + 2.5f, cw - 460.0f, rc, td.name, 12.5f);
            }
            AddText(cBuck, ry + 2.5f, 120.0f, BucketColor(td.bucket), BucketLabel(td.bucket), 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%5.1f%%", td.sharePct);
            AddText(cAll, ry + 2.5f, 64.0f, g_fpDllSort == 2 ? rc : g_colMuted, buf, 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%5.1f%%", td.hitchPct);
            AddText(cHitch, ry + 2.5f, 64.0f, td.hitchPct >= 15.0f ? g_colBad : (g_fpDllSort == 3 ? rc : g_colMuted), buf, 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%5.1f%%", td.blamePct);
            AddText(cBlame, ry + 2.5f, 64.0f, g_fpDllSort == 4 ? rc : g_colMuted, buf, 12.0f);
            _snprintf_s(buf, sizeof buf, _TRUNCATE, "%lld", g_fpDllHitch ? td.hitchHits : (g_fpDllBlame ? td.blameHits : td.hits));
            AddText(cHits, ry + 2.5f, 52.0f, g_fpDllSort == 5 ? rc : g_colMuted, buf, 12.0f);
            if (td.bucket == 1) {
                AddRect(cIni, ry + 2.0f, 34.0f, rowH - 4.0f, g_colBtn);
                AddText(cIni + 6.0f, ry + 2.5f, 24.0f, 0xFFFFFFFF, "INI", 11.0f);
            }
        }
    } else {
        // --- Tab 3: Log Tempo Real ---
        const int count = ws::CopyLogEvents(g_fpLogs, ws::kMaxLogEvents);

        AddRect(cx, cy, 108.0f, 26.0f, ws::g_logPaused ? g_colSwitchOff : g_colSwitchOn);
        AddText(cx + 16.0f, cy + 4.0f, 84.0f, 0xFFFFFFFF, ws::g_logPaused ? Tr("Resume", "Retomar", "Reanudar") : Tr("Pause", "Pausar", "Pausar"), 13.0f);

        AddRect(cx + 116.0f, cy, 92.0f, 26.0f, g_colBtn);
        AddText(cx + 136.0f, cy + 4.0f, 64.0f, 0xFFFFFFFF, "Limpar", 13.0f);

        AddRect(cx + 216.0f, cy, 122.0f, 26.0f, g_colBtn);
        AddText(cx + 230.0f, cy + 4.0f, 100.0f, 0xFFFFFFFF, g_csvFlash ? "CSV Criado" : "Exportar CSV", 13.0f);

        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%d eventos (mais recentes no topo)", count);
        AddText(cx + cw - 250.0f, cy + 5.0f, 246.0f, g_colMuted, buf, 12.5f);

        const float listY = cy + 34.0f;
        const float rowH = 19.0f;
        const int maxRows = static_cast<int>((ch - 34.0f) / rowH);
        int& scr = g_fpScroll[3];
        const int maxScr = count > maxRows ? (count - maxRows) : 0;
        if (scr > maxScr) scr = maxScr;
        if (scr < 0) scr = 0;
        DrawScrollbar(cx + cw - 8.0f, listY, maxRows * rowH, count, maxRows, scr, 3);
        const float rowBgW = (count > maxRows) ? (cw - 12.0f) : cw;

        if (count == 0) {
            AddText(cx + 8.0f, listY + 6.0f, cw - 16.0f, g_colMuted, "Sem eventos registados ainda (hitches, picos de script, fila alta).", 13.0f);
        } else {
            for (int r = 0; r < maxRows && (scr + r) < count; ++r) {
                const ws::LogEvent& ev = g_fpLogs[scr + r];
                const float ry = listY + r * rowH;
                if ((r & 1) == 1) AddRect(cx, ry, rowBgW, rowH, 0x35252E38);
                const char* tag = "INFO";
                DWORD col = g_colMuted;
                switch (ev.kind) {
                    case ws::lkHitch:  tag = "HITCH";  col = g_colBad; break;
                    case ws::lkScript: tag = "SCRIPT"; col = g_colWarn; break;
                    case ws::lkQueue:  tag = "FILA";   col = g_colAccent; break;
                    case ws::lkError:  tag = "ERRO";   col = g_colBad; break;
                    default: break;
                }
                const unsigned sec = ev.tickMs / 1000U;
                _snprintf_s(buf, sizeof buf, _TRUNCATE, "%02u:%02u.%u", (sec / 60U) % 100U, sec % 60U, (ev.tickMs / 100U) % 10U);
                AddText(cx + 6.0f, ry + 2.0f, 68.0f, g_colMuted, buf, 12.0f);
                AddText(cx + 76.0f, ry + 2.0f, 60.0f, col, tag, 12.0f);
                _snprintf_s(buf, sizeof buf, _TRUNCATE, "%6.1fms", ev.ms);
                AddText(cx + 138.0f, ry + 2.0f, 66.0f, col, buf, 12.0f);
                AddText(cx + 210.0f, ry + 2.0f, cw - 216.0f, g_colText, ev.msg, 12.5f);
            }
        }
    }

    // Footer hint
    AddText(cx, y + h - 24.0f, cw, g_colMuted, Tr("Mouse wheel: scroll  |  Esc: Back to menu  |  F5: Save INI", "Roda do rato: scroll  |  Esc: Voltar ao menu  |  F5: Guardar INI", "Rueda del raton: scroll  |  Esc: Volver al menu  |  F5: Guardar INI"), 12.0f);
    if (g_iniModalOpen) RenderIniModal(screenW, screenH);
}

void RenderHudOverlay(int screenW, int screenH, bool editing) {
    int hx, hy, hw, hh;
    GetHudRect(screenW, screenH, hx, hy, hw, hh);
    float s = ws::g_hudScale;
    if (s < 0.70f) s = 0.70f;
    if (s > 1.80f) s = 1.80f;

    const float fx = static_cast<float>(hx), fy = static_cast<float>(hy);
    const float fw = static_cast<float>(hw), fh = static_cast<float>(hh);
    if (!ws::g_hudTransparent) {
        AddRect(fx, fy, fw, fh, editing ? 0xDC141A22 : 0xB810151C);
        AddRect(fx, fy, fw, 2.5f * s, g_colAccent);
    } else if (editing) {
        AddRect(fx, fy, fw, fh, 0x3A10151C);
        AddRect(fx, fy, fw, 1.5f, g_colAccent);
    }
    if (editing) {
        AddRect(fx, fy + fh - 1.5f, fw, 1.5f, g_colAccent);
        AddRect(fx, fy, 1.5f, fh, g_colAccent);
        AddRect(fx + fw - 1.5f, fy, 1.5f, fh, g_colAccent);
    }

    if (ws::g_hudCompact) {
        char cbuf[96];
        const LONG cq = ws::g_lastMsgWaiting;
        const DWORD cCol = (cq > 10 || g_fps < 25.0f) ? g_colBad : ((cq > 0 || g_fps < 40.0f) ? g_colWarn : g_colGood);
        _snprintf_s(cbuf, sizeof cbuf, _TRUNCATE, Tr("FPS %.0f | %.1fms | Queue %ld", "FPS %.0f | %.1fms | Fila %ld", "FPS %.0f | %.1fms | Cola %ld"),
                    g_fps, g_frameMs, cq);
        AddText(fx + 10.0f * s, fy + 7.0f * s, fw - 16.0f * s, cCol, cbuf, 13.0f * s);
        return;
    }

    char buf[160];
    const LONG tier = ws::g_crowdTier;
    const char* tierLbl = tier >= 2 ? "MASS" : (tier == 1 ? "MED" : "NORM");
    const DWORD tierBg = tier >= 2 ? 0xDD6A2C2C : (tier == 1 ? 0xDD6A5420 : 0xDD284F36);
    const DWORD tierFg = tier >= 2 ? g_colBad : (tier == 1 ? g_colWarn : g_colGood);

    _snprintf_s(buf, sizeof buf, _TRUNCATE, "FPS: %.1f  (%.1f ms)", g_fps, g_frameMs);
    AddText(fx + 10.0f * s, fy + 8.0f * s, fw - 74.0f * s, g_colText, buf, 15.0f * s);

    // Right-aligned Crowd Tier badge
    const float badgeW = 54.0f * s, badgeH = 17.0f * s;
    const float badgeX = fx + fw - badgeW - 8.0f * s, badgeY = fy + 7.5f * s;
    AddRect(badgeX, badgeY, badgeW, badgeH, tierBg);
    AddText(badgeX + (tier == 1 ? 12.0f : 8.0f) * s, badgeY + 1.5f * s, badgeW - 8.0f * s, tierFg, tierLbl, 11.5f * s);

    const bool fastActive = ws::g_fastOn && !ws::g_paused;
    _snprintf_s(buf, sizeof buf, _TRUNCATE, Tr("Near:%ld Cbt:%ld | Fast:%s", "Perto:%ld Cbt:%ld | Fast:%s", "Cerca:%ld Cbt:%ld | Fast:%s"),
                ws::g_crowdActors, ws::g_crowdCombatActors, fastActive ? "ON" : Tr("QUEUE", "FILA", "COLA"));
    AddText(fx + 10.0f * s, fy + 27.0f * s, fw - 20.0f * s,
            fastActive ? g_colGood : g_colWarn, buf, 12.5f * s);

    const LONG q = ws::g_lastMsgWaiting;
    const DWORD qCol = q > 10 ? g_colBad : (q == 0 ? g_colGood : g_colAccent);
    _snprintf_s(buf, sizeof buf, _TRUNCATE, Tr("Papyrus Queue: %ld msg(s)", "Fila Papyrus: %ld msg(s)", "Cola Papyrus: %ld msg(s)"), q);
    AddText(fx + 10.0f * s, fy + 46.0f * s, fw - 20.0f * s, qCol, buf, 13.5f * s);

    _snprintf_s(buf, sizeof buf, _TRUNCATE, "Roll: %lld (+%.0f/s) | Adapt: %lld | Pac: %lld",
                ws::g_rollCalls, g_rollRate, ws::g_adaptiveCalls, ws::g_crowdPacedFrames);
    AddText(fx + 10.0f * s, fy + 65.0f * s, fw - 20.0f * s, g_colMuted, buf, 11.8f * s);

    // Compact 60s mini-graph
    const float gx = fx + 8.0f * s, gy = fy + 84.0f * s;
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
    if (ws::g_hudShowTopScripts && ws::g_profilerInstalled) {
        AddText(fx + 10.0f * s, sy, fw - 20.0f * s, g_colAccent,
                !ws::g_profilerOn ? Tr("Profiler off", "Profiler desligado", "Profiler apagado")
                : (ws::g_profilerSortByMax ? Tr("Top Scripts (Peak ms):", "Top Scripts (Pico max ms):", "Top Scripts (Pico ms):") : Tr("Top Scripts (Total %):", "Top Scripts (Total %):", "Top Scripts (Total %):")), 12.0f * s);
        sy += 16.0f * s;
        int maxS = ws::g_hudTopScriptsCount;
        if (maxS < 3) maxS = 3;
        if (maxS > ws::kMaxTopScripts) maxS = ws::kMaxTopScripts;
        const int n = ws::g_topScriptCount > maxS ? maxS : static_cast<int>(ws::g_topScriptCount);
        if (n == 0) {
            AddText(fx + 10.0f * s, sy, fw - 20.0f * s, g_colMuted, Tr("Waiting for scripts...", "A aguardar execucao...", "Esperando scripts..."), 11.5f * s);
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

    if (ws::g_hudShowTopDlls && ws::g_dllProfilerInstalled) {
        AddText(fx + 10.0f * s, sy, fw - 20.0f * s, g_colAccent,
                ws::g_dllProfilerOn ? Tr("Top Mods (DLL CPU):", "Top Mods (DLL CPU):", "Top Mods (CPU DLL):") : Tr("DLL Profiler off", "DLL Profiler desligado", "DLL Profiler apagado"), 12.0f * s);
        sy += 16.0f * s;
        int maxD = ws::g_hudTopDllsCount;
        if (maxD < 2) maxD = 2;
        if (maxD > ws::kMaxTopDlls) maxD = ws::kMaxTopDlls;
        const int nd = ws::g_topDllCount > maxD ? maxD : static_cast<int>(ws::g_topDllCount);
        if (nd == 0) {
            AddText(fx + 10.0f * s, sy, fw - 20.0f * s, g_colMuted, Tr("Collecting samples...", "A recolher amostras...", "Recogiendo muestras..."), 11.5f * s);
        } else {
            for (int i = 0; i < nd; ++i) {
                const ws::TopDllInfo& td = ws::g_topDlls[i];
                const float dp = td.blamePct;
                if (dp > 0.2f) {
                    const float bw = (fw - 20.0f * s) * (dp > 40.0f ? 1.0f : dp / 40.0f);
                    AddRect(fx + 10.0f * s, sy, bw, 13.5f * s, dp >= 15.0f ? 0x2CE58A8A : 0x225EC4C4);
                }
                AddText(fx + 10.0f * s, sy, fw - 80.0f * s, dp >= 15.0f ? g_colBad : g_colText, td.name, 11.5f * s);
                _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.1f%%", dp);
                AddText(fx + fw - 70.0f * s, sy, 62.0f * s, dp >= 15.0f ? g_colBad : g_colMuted, buf, 11.5f * s);
                sy += 14.5f * s;
            }
        }
    }
}

static IDirect3DStateBlock9* g_cachedStateBlock = nullptr;
static IDirect3DDevice9* g_stateBlockDev = nullptr;

static IDirect3DStateBlock9* GetCachedStateBlock(IDirect3DDevice9* d) {
    if (g_cachedStateBlock && g_stateBlockDev == d) return g_cachedStateBlock;
    if (g_cachedStateBlock) { g_cachedStateBlock->Release(); g_cachedStateBlock = nullptr; }
    g_stateBlockDev = d;
    HRESULT hr = d->CreateStateBlock(D3DSBT_ALL, &g_cachedStateBlock);
    if (FAILED(hr) || !g_cachedStateBlock) {
        g_cachedStateBlock = nullptr;
        if (InterlockedExchange(&g_loggedStateBlockErr, 1) == 0)
            ws::Line("HUD: CreateStateBlock failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
    }
    return g_cachedStateBlock;
}

bool FlushVerticesInScene(IDirect3DDevice9* d, int width, int height) {
    if (g_vertices.empty()) return false;
    IDirect3DStateBlock9* state = GetCachedStateBlock(d);
    if (!state || FAILED(state->Capture())) return false;
    SetRenderStates(d, width, height);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(g_vertices.size() / 3), g_vertices.data(), sizeof(Vertex));
    state->Apply();
    return true;
}

void FlushVertices(IDirect3DDevice9* d, int width, int height, bool quietIfInScene = false) {
    if (g_vertices.empty()) return;
    IDirect3DStateBlock9* state = GetCachedStateBlock(d);
    if (!state || FAILED(state->Capture())) return;
    HRESULT hr = d->BeginScene();
    const bool began = SUCCEEDED(hr);
    if (!began && !(quietIfInScene && hr == D3DERR_INVALIDCALL) && InterlockedExchange(&g_loggedBeginSceneErr, 1) == 0) {
        ws::Line("HUD: BeginScene failed in FlushVertices (hr=0x%08lX)", static_cast<unsigned long>(hr));
    }
    SetRenderStates(d, width, height);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(g_vertices.size() / 3), g_vertices.data(), sizeof(Vertex));
    if (began) d->EndScene();
    state->Apply();
}

void DrawPersistentHud(IDirect3DDevice9* d, bool inScene) {
    SampleTelemetry();
    UiLock lock;
    IDirect3DSurface9* prevRt = nullptr;
    IDirect3DSurface9* bb = nullptr;
    bool switchedRt = false;
    int w = g_width, h = g_height;
    if (!inScene && SUCCEEDED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        D3DSURFACE_DESC desc = {};
        if (SUCCEEDED(bb->GetDesc(&desc)) && desc.Width >= 320 && desc.Height >= 240) {
            w = static_cast<int>(desc.Width);
            h = static_cast<int>(desc.Height);
            g_width = w;
            g_height = h;
        }
        if (SUCCEEDED(d->GetRenderTarget(0, &prevRt)) && prevRt != bb) {
            if (SUCCEEDED(d->SetRenderTarget(0, bb))) switchedRt = true;
        }
    } else {
        D3DVIEWPORT9 vp = {};
        if (SUCCEEDED(d->GetViewport(&vp)) && vp.Width >= 320 && vp.Height >= 240) {
            w = static_cast<int>(vp.Width);
            h = static_cast<int>(vp.Height);
            g_width = w;
            g_height = h;
        }
    }
    if (w >= 320 && h >= 240 && (g_atlas || BuildAtlas(d))) {
        g_vertices.clear();
        g_vertices.reserve(ws::g_fullProfilerOpen ? 16384 : 2048);
        if (ws::g_fullProfilerOpen) {
            RenderFullProfiler(w, h);
            if (g_spCursorX >= 0 && g_spCursorY >= 0 && g_spCursorX < w && g_spCursorY < h) {
                const float cx = static_cast<float>(g_spCursorX);
                const float cy = static_cast<float>(g_spCursorY);
                AddRect(cx - 1.0f, cy - 1.0f, 10.0f, 10.0f, 0xDD0A0D12);
                AddRect(cx, cy, 8.0f, 2.0f, g_colAccent);
                AddRect(cx, cy, 2.0f, 8.0f, g_colAccent);
                AddRect(cx + 2.0f, cy + 2.0f, 5.0f, 5.0f, 0xFFFFFFFF);
            }
        } else {
            RenderHudOverlay(w, h, false);
        }
        if (inScene) {
            if (FlushVerticesInScene(d, w, h) && InterlockedExchange(&g_loggedEndSceneHud, 1) == 0)
                ws::Line("HUD: persistent overlay drawing via EndScene (%dx%d)", w, h);
        } else {
            FlushVertices(d, w, h, true);
            if (InterlockedExchange(&g_loggedPresentHud, 1) == 0)
                ws::Line("HUD: persistent overlay drawing via Present backbuffer (%dx%d)", w, h);
        }
    }
    if (switchedRt && prevRt) d->SetRenderTarget(0, prevRt);
    if (prevRt) prevRt->Release();
    if (bb) bb->Release();
}

bool IsRenderingToBackBuffer(IDirect3DDevice9* d) {
    IDirect3DSurface9* rt = nullptr;
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return false;
    if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) {
        rt->Release();
        return false;
    }
    const bool match = (rt == bb);
    bb->Release();
    rt->Release();
    return match;
}

HRESULT STDMETHODCALLTYPE HookedEndScene(IDirect3DDevice9* d) {
    // Let all game/sky/post-process EndScene passes finish cleanly; draw persistent HUD in Present.
    return g_origEndScene(d);
}

extern "C" __declspec(dllexport) bool KHAOS_ProcessWndProc(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp);
HRESULT STDMETHODCALLTYPE HookedPresent(IDirect3DDevice9* d, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    const LONG drawnInKhaos = InterlockedExchange(&g_hudDrawnInKhaos, 0);
    const bool menuOpen = (InterlockedCompareExchange(&g_open, 0, 0) != 0);
    if (d && d != g_device) {
        UiLock lock;
        if (g_atlas) { g_atlas->Release(); g_atlas = nullptr; }
        if (g_cachedStateBlock) { g_cachedStateBlock->Release(); g_cachedStateBlock = nullptr; g_stateBlockDev = nullptr; }
        ws::ResetSgsr();
        g_device = d;
    }
    if (drawnInKhaos == 0 && ws::g_fullProfilerOpen && d) {
        if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
            ws::g_fullProfilerOpen = false;
            g_spPrevLBtn = false;
            g_spCursorX = -1;
            g_spCursorY = -1;
        } else {
            // Standalone mouse + keyboard interaction when KHA-OS 6.1 Nordic does not forward WndProc.
            HWND gameWnd = GetForegroundWindow();
            D3DDEVICE_CREATION_PARAMETERS cp = {};
            if (SUCCEEDED(d->GetCreationParameters(&cp)) && cp.hFocusWindow) gameWnd = cp.hFocusWindow;
            if (gameWnd && g_width > 0 && g_height > 0) {
                POINT pt = {};
                RECT rc = {};
                if (GetCursorPos(&pt) && ScreenToClient(gameWnd, &pt) && GetClientRect(gameWnd, &rc) &&
                    rc.right > 0 && rc.bottom > 0) {
                    const int sx = static_cast<int>(pt.x * static_cast<float>(g_width) / rc.right);
                    const int sy = static_cast<int>(pt.y * static_cast<float>(g_height) / rc.bottom);
                    // Only take over cursor from gamepad when mouse actually moves.
                    if (sx != g_spPrevMouseX || sy != g_spPrevMouseY || g_spCursorX < 0) {
                        g_spCursorX = sx;
                        g_spCursorY = sy;
                        g_spPrevMouseX = sx;
                        g_spPrevMouseY = sy;
                    }
                    const bool lbtn = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                    const LPARAM lp = MAKELPARAM(pt.x, pt.y);
                    if (lbtn && !g_spPrevLBtn) {
                        KHAOS_ProcessWndProc(gameWnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
                    } else if (!lbtn && g_spPrevLBtn) {
                        KHAOS_ProcessWndProc(gameWnd, WM_LBUTTONUP, 0, lp);
                    }
                    g_spPrevLBtn = lbtn;
                }
            }
            // Keyboard shortcuts: 1-4 switch tabs, Up/Down/PgUp/PgDn scroll
            for (int t = 0; t < 4; ++t) {
                const bool down = (GetAsyncKeyState('1' + t) & 0x8000) != 0;
                if (down && !g_spPrevTabKeys[t]) g_fpTab = t;
                g_spPrevTabKeys[t] = down;
            }
            const bool up = (GetAsyncKeyState(VK_UP) & 0x8000) != 0;
            const bool dn = (GetAsyncKeyState(VK_DOWN) & 0x8000) != 0;
            const bool pu = (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
            const bool pd = (GetAsyncKeyState(VK_NEXT) & 0x8000) != 0;
            if (up && !g_spPrevUp) { g_fpScroll[g_fpTab] = (g_fpScroll[g_fpTab] > 0) ? g_fpScroll[g_fpTab] - 1 : 0; }
            if (dn && !g_spPrevDown) { g_fpScroll[g_fpTab] += 1; }
            if (pu && !g_spPrevPgUp) { g_fpScroll[g_fpTab] = (g_fpScroll[g_fpTab] > 6) ? g_fpScroll[g_fpTab] - 6 : 0; }
            if (pd && !g_spPrevPgDn) { g_fpScroll[g_fpTab] += 6; }
            g_spPrevUp = up; g_spPrevDown = dn; g_spPrevPgUp = pu; g_spPrevPgDn = pd;

            // XInput Gamepad navigation inside standalone Profiler
            EnsureXInput();
            if (g_xinputGetState) {
                XInputStateLocal xs = {};
                if (g_xinputGetState(0, &xs) == 0) {
                    const DWORD nowMs = GetTickCount();
                    float dt = (g_gpLastTick != 0 && nowMs > g_gpLastTick) ? (nowMs - g_gpLastTick) / 1000.0f : 0.016f;
                    if (dt > 0.1f) dt = 0.1f;
                    g_gpLastTick = nowMs;

                    const WORD btn = xs.Gamepad.wButtons;
                    const WORD pressed = static_cast<WORD>(btn & ~g_gpPrevButtons);
                    const WORD released = static_cast<WORD>(g_gpPrevButtons & ~btn);
                    g_gpPrevButtons = btn;

                    // Left stick moves cursor smoothly
                    constexpr SHORT kDeadzone = 7849;
                    float lx = 0.0f, ly = 0.0f;
                    if (xs.Gamepad.sThumbLX > kDeadzone || xs.Gamepad.sThumbLX < -kDeadzone)
                        lx = static_cast<float>(xs.Gamepad.sThumbLX) / 32767.0f;
                    if (xs.Gamepad.sThumbLY > kDeadzone || xs.Gamepad.sThumbLY < -kDeadzone)
                        ly = -static_cast<float>(xs.Gamepad.sThumbLY) / 32767.0f;
                    if ((lx != 0.0f || ly != 0.0f) && g_width > 0 && g_height > 0) {
                        if (g_spCursorX < 0 || g_spCursorY < 0) { g_spCursorX = g_width / 2; g_spCursorY = g_height / 2; }
                        g_spCursorX += static_cast<int>(lx * 620.0f * dt);
                        g_spCursorY += static_cast<int>(ly * 620.0f * dt);
                        if (g_spCursorX < 0) g_spCursorX = 0;
                        if (g_spCursorY < 0) g_spCursorY = 0;
                        if (g_spCursorX >= g_width) g_spCursorX = g_width - 1;
                        if (g_spCursorY >= g_height) g_spCursorY = g_height - 1;
                    }

                    // LB/RB & D-Pad Left/Right switch tabs
                    if (pressed & (kGpLB | kGpDpadLeft))  g_fpTab = (g_fpTab + 3) % 4;
                    if (pressed & (kGpRB | kGpDpadRight)) g_fpTab = (g_fpTab + 1) % 4;

                    // D-Pad Up/Down scroll list
                    if (pressed & kGpDpadUp)   g_fpScroll[g_fpTab] = (g_fpScroll[g_fpTab] > 2) ? g_fpScroll[g_fpTab] - 2 : 0;
                    if (pressed & kGpDpadDown) g_fpScroll[g_fpTab] += 2;

                    // B closes Profiler
                    if (pressed & kGpB) {
                        ws::g_fullProfilerOpen = false;
                        g_spPrevLBtn = false;
                        g_spCursorX = -1;
                        g_spCursorY = -1;
                    } else if (g_spCursorX >= 0 && g_spCursorY >= 0) {
                        HWND gameWnd = GetForegroundWindow();
                        D3DDEVICE_CREATION_PARAMETERS cp = {};
                        if (SUCCEEDED(d->GetCreationParameters(&cp)) && cp.hFocusWindow) gameWnd = cp.hFocusWindow;
                        RECT rc = {};
                        int cx = g_spCursorX, cy = g_spCursorY;
                        if (gameWnd && GetClientRect(gameWnd, &rc) && rc.right > 0 && rc.bottom > 0 && g_width > 0 && g_height > 0) {
                            cx = static_cast<int>(g_spCursorX * static_cast<float>(rc.right) / g_width);
                            cy = static_cast<int>(g_spCursorY * static_cast<float>(rc.bottom) / g_height);
                        }
                        const LPARAM lp = MAKELPARAM(cx, cy);
                        if (pressed & kGpA)  KHAOS_ProcessWndProc(gameWnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
                        if (released & kGpA) KHAOS_ProcessWndProc(gameWnd, WM_LBUTTONUP, 0, lp);
                    }
                }
            }

            if (ws::g_fullProfilerOpen) DrawPersistentHud(d, false);
        }
    } else if (drawnInKhaos == 0 && ws::g_hudEnabled && !(menuOpen && ws::g_fullProfilerOpen) && d &&
               (ws::g_hudAlwaysVisible || !menuOpen)) {
        if (!menuOpen) ws::ApplySgsrPass(d);
        DrawPersistentHud(d, false);
    } else if (drawnInKhaos == 0 && d && !menuOpen && !ws::g_fullProfilerOpen) {
        ws::ApplySgsrPass(d);
    }
    ws::OnStutterFrameTick();
    return g_origPresent(d, src, dst, wnd, dirty);
}

void EnsurePresentHook(IDirect3DDevice9* d) {
    if (!d) return;
    void** vtable = *reinterpret_cast<void***>(d);
    if (!g_origEndScene) {
        void** slot42 = &vtable[42];  // IDirect3DDevice9::EndScene
        DWORD old = 0;
        if (VirtualProtect(slot42, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
            g_origEndScene = reinterpret_cast<EndSceneFn>(*slot42);
            *slot42 = reinterpret_cast<void*>(&HookedEndScene);
            g_endSceneSlot = slot42;
            VirtualProtect(slot42, sizeof(void*), old, &old);
            ws::Line("HUD: IDirect3DDevice9::EndScene hooked for persistent overlay");
        }
    }
    if (!g_origPresent) {
        void** slot17 = &vtable[17];  // IDirect3DDevice9::Present
        DWORD old = 0;
        if (VirtualProtect(slot17, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
            g_origPresent = reinterpret_cast<PresentFn>(*slot17);
            *slot17 = reinterpret_cast<void*>(&HookedPresent);
            g_presentSlot = slot17;
            VirtualProtect(slot17, sizeof(void*), old, &old);
            ws::Line("HUD: IDirect3DDevice9::Present hooked for persistent overlay");
        }
    }
}

// --- In-game Mod INI Viewer / Editor helpers ---
void TrimInPlace(char* str) {
    size_t len = strlen(str);
    while (len > 0 && (str[len - 1] == ' ' || str[len - 1] == '\t' || str[len - 1] == '\r' || str[len - 1] == '\n'))
        str[--len] = '\0';
    size_t start = 0;
    while (str[start] == ' ' || str[start] == '\t') ++start;
    if (start > 0) memmove(str, str + start, len - start + 1);
}

bool StrContainsCI(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    const size_t nlen = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower(static_cast<unsigned char>(p[i])) == tolower(static_cast<unsigned char>(needle[i])))
            ++i;
        if (i == nlen) return true;
    }
    return false;
}

bool FindModIniPath(const char* dllName, char* outPath, size_t outSize) {
    outPath[0] = '\0';
    char exePath[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH)) return false;
    char* slash = strrchr(exePath, '\\');
    if (!slash) return false;
    *slash = '\0';

    char stem[80] = {};
    strncpy_s(stem, sizeof stem, dllName, _TRUNCATE);
    char* dot = strrchr(stem, '.');
    if (dot) *dot = '\0';

    char candidate[MAX_PATH] = {};
    _snprintf_s(candidate, sizeof candidate, _TRUNCATE, "%s\\Data\\SKSE\\Plugins\\%s.ini", exePath, stem);
    if (GetFileAttributesA(candidate) != INVALID_FILE_ATTRIBUTES) {
        strncpy_s(outPath, outSize, candidate, _TRUNCATE);
        return true;
    }

    // Fallback: case-insensitive scan of Data\SKSE\Plugins\*.ini
    char pattern[MAX_PATH] = {};
    _snprintf_s(pattern, sizeof pattern, _TRUNCATE, "%s\\Data\\SKSE\\Plugins\\*.ini", exePath);
    WIN32_FIND_DATAA fd = {};
    HANDLE hFind = FindFirstFileA(pattern, &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            char fstem[80] = {};
            strncpy_s(fstem, sizeof fstem, fd.cFileName, _TRUNCATE);
            char* fdot = strrchr(fstem, '.');
            if (fdot) *fdot = '\0';
            if (StrContainsCI(fstem, stem) || StrContainsCI(stem, fstem)) {
                _snprintf_s(outPath, outSize, _TRUNCATE, "%s\\Data\\SKSE\\Plugins\\%s", exePath, fd.cFileName);
                FindClose(hFind);
                return true;
            }
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);
    }
    return false;
}

void ClassifyIniValue(IniEntry& e) {
    e.isBool = e.isFloat = e.isInt = false;
    if (_stricmp(e.value, "true") == 0 || _stricmp(e.value, "false") == 0) {
        e.isBool = true;
        return;
    }
    if (!e.value[0]) return;
    char* endp = nullptr;
    strtol(e.value, &endp, 10);
    if (endp && *endp == '\0') {
        e.isInt = true;
        return;
    }
    endp = nullptr;
    strtod(e.value, &endp);
    if (endp && *endp == '\0' && strchr(e.value, '.') != nullptr) {
        e.isFloat = true;
    }
}

void OpenModIni(const char* dllName) {
    g_iniEntries.clear();
    g_iniScroll = 0;
    g_iniSavedFlash = false;
    strncpy_s(g_iniModName, sizeof g_iniModName, dllName, _TRUNCATE);
    g_iniNotFound = !FindModIniPath(dllName, g_iniPath, sizeof g_iniPath);
    g_iniModalOpen = true;
    if (g_iniNotFound) return;

    FILE* fp = nullptr;
    if (fopen_s(&fp, g_iniPath, "r") != 0 || !fp) {
        g_iniNotFound = true;
        return;
    }
    char line[512];
    char curSec[64] = "";
    while (fgets(line, sizeof line, fp) && g_iniEntries.size() < 400) {
        TrimInPlace(line);
        if (!line[0] || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') {
            char* rb = strchr(line, ']');
            if (rb) {
                *rb = '\0';
                strncpy_s(curSec, sizeof curSec, line + 1, _TRUNCATE);
                TrimInPlace(curSec);
                IniEntry e = {};
                strncpy_s(e.section, sizeof e.section, curSec, _TRUNCATE);
                e.isSection = true;
                g_iniEntries.push_back(e);
            }
            continue;
        }
        char* eq = strchr(line, '=');
        if (eq && curSec[0]) {
            *eq = '\0';
            char key[64] = {};
            char val[128] = {};
            strncpy_s(key, sizeof key, line, _TRUNCATE);
            strncpy_s(val, sizeof val, eq + 1, _TRUNCATE);
            TrimInPlace(key);
            TrimInPlace(val);
            if (key[0]) {
                IniEntry e = {};
                strncpy_s(e.section, sizeof e.section, curSec, _TRUNCATE);
                strncpy_s(e.key, sizeof e.key, key, _TRUNCATE);
                strncpy_s(e.value, sizeof e.value, val, _TRUNCATE);
                ClassifyIniValue(e);
                g_iniEntries.push_back(e);
            }
        }
    }
    fclose(fp);
}

void SaveModIni() {
    if (g_iniNotFound || !g_iniPath[0]) return;
    int dirtyCount = 0;
    for (const auto& e : g_iniEntries)
        if (!e.isSection && e.dirty) ++dirtyCount;
    if (dirtyCount == 0) return;

    char bakPath[MAX_PATH] = {};
    _snprintf_s(bakPath, sizeof bakPath, _TRUNCATE, "%s.bak", g_iniPath);
    CopyFileA(g_iniPath, bakPath, TRUE);  // only creates backup if none exists yet

    for (auto& e : g_iniEntries) {
        if (!e.isSection && e.dirty) {
            WritePrivateProfileStringA(e.section, e.key, e.value, g_iniPath);
            e.dirty = false;
        }
    }
    g_iniSavedFlash = true;
    ws::Line("IniEditor: saved %d change(s) to %s", dirtyCount, g_iniPath);
}

void StepIniEntry(IniEntry& e, int dir) {
    if (e.isBool) {
        const bool cur = (_stricmp(e.value, "true") == 0);
        strcpy_s(e.value, sizeof e.value, cur ? "false" : "true");
        e.dirty = true;
        g_iniSavedFlash = false;
    } else if (e.isInt) {
        long v = strtol(e.value, nullptr, 10) + dir;
        _snprintf_s(e.value, sizeof e.value, _TRUNCATE, "%ld", v);
        e.dirty = true;
        g_iniSavedFlash = false;
    } else if (e.isFloat) {
        double v = strtod(e.value, nullptr);
        double step = (v >= 100.0 || v <= -100.0) ? 10.0 : ((v >= 10.0 || v <= -10.0) ? 1.0 : 0.1);
        v += step * dir;
        _snprintf_s(e.value, sizeof e.value, _TRUNCATE, "%.2f", v);
        e.dirty = true;
        g_iniSavedFlash = false;
    }
}

int* ResolveScrollTarget(int targetId) {
    if (targetId == 4) return &g_iniScroll;
    if (targetId >= 1 && targetId <= 3) return &g_fpScroll[targetId];
    return nullptr;
}

void UpdateScrollFromMouseY(int my) {
    if (!g_activeSb.valid) return;
    int* dst = ResolveScrollTarget(g_activeSb.targetId);
    if (!dst || g_activeSb.maxScr <= 0) return;
    const float travel = g_activeSb.h - g_activeSb.thumbH;
    float frac = (travel > 1.0f) ? ((static_cast<float>(my) - g_dragSbOffsetY - g_activeSb.y) / travel) : 0.0f;
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    int next = static_cast<int>(frac * static_cast<float>(g_activeSb.maxScr) + 0.5f);
    if (next < 0) next = 0;
    if (next > g_activeSb.maxScr) next = g_activeSb.maxScr;
    *dst = next;
}

void DrawScrollbar(float x, float y, float h, int count, int maxRows, int scrollPos, int targetId) {
    if (count <= maxRows || maxRows <= 0 || h <= 16.0f) return;
    const float trackW = 8.0f;
    const float visRatio = static_cast<float>(maxRows) / static_cast<float>(count);
    float thumbH = h * visRatio;
    if (thumbH < 24.0f) thumbH = 24.0f;
    if (thumbH > h) thumbH = h;
    const int maxScr = count - maxRows;
    const float frac = maxScr > 0 ? (static_cast<float>(scrollPos) / static_cast<float>(maxScr)) : 0.0f;
    const float thumbY = y + (h - thumbH) * frac;

    const bool hovered = (g_spCursorX >= static_cast<int>(x - 3.0f) && g_spCursorX <= static_cast<int>(x + trackW + 3.0f) &&
                          g_spCursorY >= static_cast<int>(y) && g_spCursorY <= static_cast<int>(y + h));
    const bool active = g_draggingSb && (g_activeSb.targetId == targetId);

    // Track with subtle Nordic border
    AddRect(x, y, trackW, h, 0xA8131821);
    AddRect(x, y, 1.0f, h, kNordicRule);
    AddRect(x + trackW - 1.0f, y, 1.0f, h, kNordicRule);
    AddRect(x, y, trackW, 1.0f, kNordicRule);
    AddRect(x, y + h - 1.0f, trackW, 1.0f, kNordicRule);
    // Thumb
    AddRect(x + 1.0f, thumbY, trackW - 2.0f, thumbH, (active || hovered) ? 0xFFE6C886 : g_colAccent);

    g_activeSb.valid = true;
    g_activeSb.x = x;
    g_activeSb.y = y;
    g_activeSb.w = trackW;
    g_activeSb.h = h;
    g_activeSb.thumbY = thumbY;
    g_activeSb.thumbH = thumbH;
    g_activeSb.maxScr = maxScr;
    g_activeSb.targetId = targetId;
}

void RenderIniModal(int screenW, int screenH) {
    g_activeSb.valid = false;
    int fx, fy, fw, fh;
    GetFullRect(screenW, screenH, fx, fy, fw, fh);
    const float mx = static_cast<float>(fx + 60);
    const float my = static_cast<float>(fy + 46);
    const float mw = static_cast<float>(fw - 120);
    const float mh = static_cast<float>(fh - 92);

    AddRect(static_cast<float>(fx), static_cast<float>(fy), static_cast<float>(fw), static_cast<float>(fh), 0xB805070A);
    AddRect(mx, my, mw, mh, 0xF5141A22);
    AddRect(mx, my, mw, 3.0f, g_colAccent);

    char tbuf[128];
    _snprintf_s(tbuf, sizeof tbuf, _TRUNCATE, "INI: %s", g_iniModName);
    AddText(mx + 14.0f, my + 8.0f, mw - 70.0f, 0xFFFFFFFF, tbuf, 15.0f);
    // Close [X]
    AddRect(mx + mw - 38.0f, my + 6.0f, 28.0f, 24.0f, g_colBtn);
    AddText(mx + mw - 29.0f, my + 9.0f, 16.0f, 0xFFFFFFFF, "X", 13.5f);

    if (g_iniNotFound) {
        AddText(mx + 16.0f, my + 56.0f, mw - 32.0f, g_colWarn,
                Tr("No matching .ini found in Data\\SKSE\\Plugins\\",
                   "Nenhum .ini encontrado em Data\\SKSE\\Plugins\\",
                   "No se encontro .ini en Data\\SKSE\\Plugins\\"), 13.5f);
    } else {
        AddText(mx + 14.0f, my + 30.0f, mw - 28.0f, g_colMuted, g_iniPath, 11.5f);
        const float listY = my + 52.0f;
        const float rowH = 21.0f;
        const int maxRows = static_cast<int>((mh - 96.0f) / rowH);
        const int count = static_cast<int>(g_iniEntries.size());
        const int maxScr = count > maxRows ? (count - maxRows) : 0;
        if (g_iniScroll > maxScr) g_iniScroll = maxScr;
        if (g_iniScroll < 0) g_iniScroll = 0;
        DrawScrollbar(mx + mw - 14.0f, listY, maxRows * rowH, count, maxRows, g_iniScroll, 4);
        const float iniRowW = (count > maxRows) ? (mw - 28.0f) : (mw - 20.0f);

        for (int r = 0; r < maxRows && (g_iniScroll + r) < count; ++r) {
            const IniEntry& e = g_iniEntries[g_iniScroll + r];
            const float ry = listY + r * rowH;
            if (e.isSection) {
                AddRect(mx + 10.0f, ry, iniRowW, rowH - 1.0f, g_colHeader);
                char sbuf[80];
                _snprintf_s(sbuf, sizeof sbuf, _TRUNCATE, "[%s]", e.section);
                AddText(mx + 16.0f, ry + 3.0f, iniRowW - 12.0f, g_colAccent, sbuf, 12.5f);
            } else {
                if ((r & 1) == 1) AddRect(mx + 10.0f, ry, iniRowW, rowH, 0x30252E38);
                AddText(mx + 22.0f, ry + 3.0f, mw - 270.0f, e.dirty ? g_colWarn : g_colText, e.key, 12.5f);
                const float valX = mx + mw - 236.0f;
                if (e.isBool) {
                    const bool on = (_stricmp(e.value, "true") == 0);
                    AddRect(valX + 60.0f, ry + 2.0f, 76.0f, rowH - 4.0f, on ? g_colSwitchOn : g_colSwitchOff);
                    AddText(valX + 76.0f, ry + 3.0f, 52.0f, 0xFFFFFFFF, on ? "true" : "false", 11.5f);
                } else if (e.isInt || e.isFloat) {
                    AddRect(valX, ry + 2.0f, 24.0f, rowH - 4.0f, g_colBtn);
                    AddText(valX + 8.0f, ry + 2.5f, 14.0f, 0xFFFFFFFF, "-", 12.5f);
                    AddText(valX + 30.0f, ry + 3.0f, 110.0f, e.dirty ? g_colWarn : 0xFFFFFFFF, e.value, 12.0f);
                    AddRect(valX + 144.0f, ry + 2.0f, 24.0f, rowH - 4.0f, g_colBtn);
                    AddText(valX + 151.0f, ry + 2.5f, 14.0f, 0xFFFFFFFF, "+", 12.5f);
                } else {
                    AddText(valX, ry + 3.0f, 210.0f, g_colMuted, e.value, 11.5f);
                }
            }
        }

        // Save button
        AddRect(mx + mw - 122.0f, my + mh - 36.0f, 108.0f, 26.0f, g_colSwitchOn);
        AddText(mx + mw - 98.0f, my + mh - 32.0f, 72.0f, 0xFFFFFFFF,
                g_iniSavedFlash ? Tr("Saved!", "Guardado!", "Guardado!") : Tr("Save INI", "Guardar INI", "Guardar INI"), 13.0f);
    }
    AddText(mx + 14.0f, my + mh - 31.0f, mw - 150.0f, g_colMuted,
            Tr("Wheel: scroll  |  Esc: Close  |  Backup .bak created on save",
               "Roda: scroll  |  Esc: Fechar  |  Backup .bak criado ao guardar",
               "Rueda: scroll  |  Esc: Cerrar  |  Copia .bak al guardar"), 11.5f);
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
            if (key == VK_ESCAPE) {
                if (g_iniModalOpen) g_iniModalOpen = false;
                else if (ws::g_fullProfilerOpen) ws::g_fullProfilerOpen = false;
                else InterlockedExchange(&g_open, 0);
            } else if (key == 'E') {
                ws::g_adaptiveBudget = !ws::g_adaptiveBudget;
            } else if (key == VK_LEFT || key == VK_RIGHT) {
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
    info->displayName = "Xarxes - FrameSmith";
    info->category = "Performance";
    info->dllName = "Xarxes.dll";
    info->originalHotkey = "None";
    info->description = "Persistent Papyrus HUD overlay, Open Papyrus Profiler, and Real-Time Log Analyzer";
    return true;
}

extern "C" __declspec(dllexport) void KHAOS_SetHosted(bool hosted) {
    UiLock lock;
    InterlockedExchange(&g_hosted, hosted ? 1 : 0);
    if (!hosted) {
        InterlockedExchange(&g_open, 0);
        ws::g_fullProfilerOpen = false;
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


static IDirect3DDevice9* ReadGameD3D9DeviceSafe() {
    __try {
        auto** ppRenderer = reinterpret_cast<uintptr_t**>(0x01BA76FC);
        if (!ppRenderer || !*ppRenderer) return nullptr;
        const uintptr_t renderer = reinterpret_cast<uintptr_t>(*ppRenderer);
        auto** ppDev = reinterpret_cast<IDirect3DDevice9**>(renderer + 0x38);
        if (!ppDev || !*ppDev) return nullptr;
        IDirect3DDevice9* d = *ppDev;
        void** vtbl = *reinterpret_cast<void***>(d);
        if (!vtbl || !vtbl[17] || !vtbl[23] || !vtbl[31] || !vtbl[42]) return nullptr;
        return d;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

namespace ws {
void EnsureD3D9HooksFromRenderer() {
    if (g_origPresent && g_device) {
        if (ws::g_fastTexturesOn) ws::EnsureFastTexturesDeviceHook(g_device);
        return;
    }
    IDirect3DDevice9* d = ReadGameD3D9DeviceSafe();
    if (!d) return;
    {
        UiLock lock;
        if (g_device != d) {
            if (g_atlas) { g_atlas->Release(); g_atlas = nullptr; }
            if (g_cachedStateBlock) { g_cachedStateBlock->Release(); g_cachedStateBlock = nullptr; g_stateBlockDev = nullptr; }
            g_device = d;
        }
    }
    EnsurePresentHook(d);
    ws::EnsureFastTexturesDeviceHook(d);
    static LONG s_loggedBoot = 0;
    if (InterlockedExchange(&s_loggedBoot, 1) == 0) {
        ws::Line("HUD: auto-hooked IDirect3DDevice9 via NiDX9Renderer (0x01BA76FC+0x38) = %p", d);
    }
}
}  // namespace ws

extern "C" __declspec(dllexport) void KHAOS_RenderFrame(void*, void* device, int width, int height) {
    if (device) {
        IDirect3DDevice9* d = static_cast<IDirect3DDevice9*>(device);
        UiLock lock;
        if (g_device != d) {
            if (g_atlas) { g_atlas->Release(); g_atlas = nullptr; }
            if (g_cachedStateBlock) { g_cachedStateBlock->Release(); g_cachedStateBlock = nullptr; g_stateBlockDev = nullptr; }
            g_device = d;
        }
        EnsurePresentHook(d);
    ws::EnsureFastTexturesDeviceHook(d);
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
    g_vertices.reserve(ws::g_fullProfilerOpen ? 16384 : 4096);

    if (isOpen && ws::g_fullProfilerOpen) {
        RenderFullProfiler(width, height);
    } else if (isOpen && width >= 600 && height >= 460) {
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
                "KHA-OS | XARXES - FRAMESMITH", 20.0f);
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

        // Independent persistent HUD Monitor & Language settings (starts at y + 414)
        AddText(static_cast<float>(x + 20), static_cast<float>(y + 414), 520.0f, g_colAccent,
                Tr("Mini HUD & Preferences", "Mini HUD e Preferencias", "Mini HUD y Preferencias"), 15.0f);

        auto DrawHalfToggle = [&](int col, int rowY, const char* label, bool on) {
            const float halfW = static_cast<float>((pw - 44) / 2);
            const float rx = static_cast<float>(x + 18) + (col ? (halfW + 8.0f) : 0.0f);
            AddRect(rx, static_cast<float>(rowY), halfW, 28.0f, g_colHeader);
            AddText(rx + 8.0f, static_cast<float>(rowY + 5), halfW - 68.0f, g_colText, label, 13.5f);
            AddRect(rx + halfW - 58.0f, static_cast<float>(rowY + 3), 52.0f, 22.0f, on ? g_colSwitchOn : g_colSwitchOff);
            AddText(rx + halfW - (on ? 43.0f : 46.0f), static_cast<float>(rowY + 5), 40.0f, 0xFFFFFFFF, on ? "ON" : "OFF", 13.5f);
        };
        DrawHalfToggle(0, y + 438, Tr("Monitor HUD", "Monitor HUD", "Monitor HUD"), ws::g_hudEnabled);
        DrawHalfToggle(1, y + 438, Tr("Persistent (Menus)", "Persistente (Menus)", "Persistente (Menus)"), ws::g_hudAlwaysVisible);
        DrawHalfToggle(0, y + 470, Tr("Compact (FPS/MS/Q)", "Compacto (FPS/MS/Fila)", "Compacto (FPS/MS/Cola)"), ws::g_hudCompact);
        DrawHalfToggle(1, y + 470, Tr("Transparent BG", "Fundo Transparente", "Fondo Transparente"), ws::g_hudTransparent);
        DrawHalfToggle(0, y + 502, Tr("Top Scripts", "Top Scripts", "Top Scripts"), ws::g_hudShowTopScripts);
        DrawHalfToggle(1, y + 502, Tr("Top Mods (DLL)", "Top Mods (DLL)", "Top Mods (DLL)"), ws::g_hudShowTopDlls);

        char npcBuf[64];
        _snprintf_s(npcBuf, sizeof npcBuf, _TRUNCATE,
                    Tr("Auto-Unfreeze: %lld", "Auto-Destravar: %lld", "Auto-Desbloq: %lld"),
                    ws::g_unfrozenNpcCount);
        DrawHalfToggle(0, y + 534, npcBuf, ws::g_autoUnfreezeNpc);
        DrawHalfToggle(1, y + 534, Tr("SGSR (Sharpen)", "SGSR (Nitidez)", "SGSR (Nitidez)"), ws::g_sgsrOn);

        // Corner presets
        AddText(static_cast<float>(x + 24), static_cast<float>(y + 574), 80.0f, g_colText,
                Tr("Position:", "Posicao:", "Posicion:"), 15.0f);
        const char* corners[4] = {
            Tr("Top L", "Sup.Esq", "Sup.Izq"),
            Tr("Top R", "Sup.Dir", "Sup.Der"),
            Tr("Bot L", "Inf.Esq", "Inf.Izq"),
            Tr("Bot R", "Inf.Dir", "Inf.Der")
        };
        for (int c = 0; c < 4; ++c) {
            const float bx = static_cast<float>(x + 110 + c * 90);
            AddRect(bx, static_cast<float>(y + 570), 82.0f, 26.0f, g_colBtn);
            AddText(bx + 12.0f, static_cast<float>(y + 574), 72.0f, g_colText, corners[c], 14.0f);
        }
        AddText(static_cast<float>(x + 476), static_cast<float>(y + 575), 156.0f, g_colMuted,
                Tr("or drag HUD", "ou arraste HUD", "o arrastra HUD"), 13.0f);

        // Scale & MaxExtra
        char buf[160];
        AddText(static_cast<float>(x + 24), static_cast<float>(y + 610), 80.0f, g_colText,
                Tr("Scale:", "Tamanho:", "Tamano:"), 15.0f);
        AddRect(static_cast<float>(x + 110), static_cast<float>(y + 606), 30.0f, 26.0f, g_colBtn);
        AddText(static_cast<float>(x + 121), static_cast<float>(y + 609), 20.0f, g_colText, "-", 17.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.0f%%", static_cast<double>(ws::g_hudScale * 100.0f));
        AddText(static_cast<float>(x + 148), static_cast<float>(y + 610), 52.0f, g_colAccent, buf, 15.0f);
        AddRect(static_cast<float>(x + 202), static_cast<float>(y + 606), 30.0f, 26.0f, g_colBtn);
        AddText(static_cast<float>(x + 212), static_cast<float>(y + 609), 20.0f, g_colText, "+", 17.0f);

        AddText(static_cast<float>(x + 265), static_cast<float>(y + 610), 85.0f, g_colText, "MaxExtra:", 15.0f);
        AddRect(static_cast<float>(x + 355), static_cast<float>(y + 606), 30.0f, 26.0f, g_colBtn);
        AddText(static_cast<float>(x + 366), static_cast<float>(y + 609), 20.0f, g_colText, "-", 17.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%.2f ms", static_cast<double>(ws::g_maxExtraBudgetMs));
        AddText(static_cast<float>(x + 392), static_cast<float>(y + 610), 70.0f, g_colAccent, buf, 15.0f);
        AddRect(static_cast<float>(x + 465), static_cast<float>(y + 606), 30.0f, 26.0f, g_colBtn);
        AddText(static_cast<float>(x + 475), static_cast<float>(y + 609), 20.0f, g_colText, "+", 17.0f);

        // List size & Language selector (3 options: ENG base, PT-BR, ES)
        AddText(static_cast<float>(x + 24), static_cast<float>(y + 648), 72.0f, g_colText, "Scripts:", 14.5f);
        AddRect(static_cast<float>(x + 92), static_cast<float>(y + 644), 26.0f, 24.0f, g_colBtn);
        AddText(static_cast<float>(x + 101), static_cast<float>(y + 646), 16.0f, g_colText, "-", 16.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%d", static_cast<int>(ws::g_hudTopScriptsCount));
        AddText(static_cast<float>(x + 124), static_cast<float>(y + 647), 26.0f, g_colAccent, buf, 14.5f);
        AddRect(static_cast<float>(x + 152), static_cast<float>(y + 644), 26.0f, 24.0f, g_colBtn);
        AddText(static_cast<float>(x + 160), static_cast<float>(y + 646), 16.0f, g_colText, "+", 16.0f);

        AddText(static_cast<float>(x + 196), static_cast<float>(y + 648), 54.0f, g_colText, "Mods:", 14.5f);
        AddRect(static_cast<float>(x + 246), static_cast<float>(y + 644), 26.0f, 24.0f, g_colBtn);
        AddText(static_cast<float>(x + 255), static_cast<float>(y + 646), 16.0f, g_colText, "-", 16.0f);
        _snprintf_s(buf, sizeof buf, _TRUNCATE, "%d", static_cast<int>(ws::g_hudTopDllsCount));
        AddText(static_cast<float>(x + 278), static_cast<float>(y + 647), 26.0f, g_colAccent, buf, 14.5f);
        AddRect(static_cast<float>(x + 306), static_cast<float>(y + 644), 26.0f, 24.0f, g_colBtn);
        AddText(static_cast<float>(x + 314), static_cast<float>(y + 646), 16.0f, g_colText, "+", 16.0f);

        AddText(static_cast<float>(x + 346), static_cast<float>(y + 648), 64.0f, g_colText,
                Tr("Lang:", "Idioma:", "Idioma:"), 14.0f);
        const char* langs[3] = {"ENG", "PT-BR", "ES"};
        for (int li = 0; li < 3; ++li) {
            const float lx = static_cast<float>(x + 412 + li * 68);
            const bool active = (ws::g_language == li);
            AddRect(lx, static_cast<float>(y + 644), 62.0f, 24.0f, active ? g_colSwitchOn : g_colBtn);
            AddText(lx + (li == 1 ? 8.0f : 17.0f), static_cast<float>(y + 647), 50.0f, 0xFFFFFFFF, langs[li], 13.0f);
        }

        // Bottom buttons: Reset, Export CSV, Open Profiler, Save
        AddRect(static_cast<float>(x + 18), static_cast<float>(y + ph - 44), 118.0f, 28.0f, g_colBtn);
        AddText(static_cast<float>(x + 28), static_cast<float>(y + ph - 40), 104.0f, g_colText,
                Tr("Reset Stats", "Resetar Stats", "Reiniciar Stats"), 14.0f);

        AddRect(static_cast<float>(x + 144), static_cast<float>(y + ph - 44), 118.0f, 28.0f, g_colBtn);
        AddText(static_cast<float>(x + 156), static_cast<float>(y + ph - 40), 102.0f, g_colText,
                g_csvFlash ? Tr("CSV Saved", "CSV Criado", "CSV Creado") : Tr("Export CSV", "Exportar CSV", "Exportar CSV"), 14.0f);

        AddRect(static_cast<float>(x + 270), static_cast<float>(y + ph - 44), 134.0f, 28.0f, g_colHeader);
        AddRect(static_cast<float>(x + 270), static_cast<float>(y + ph - 44), 134.0f, 2.0f, g_colAccent);
        AddText(static_cast<float>(x + 284), static_cast<float>(y + ph - 40), 114.0f, g_colAccent,
                Tr("Open Profiler", "Abrir Profiler", "Abrir Profiler"), 14.0f);

        AddText(static_cast<float>(x + 416), static_cast<float>(y + ph - 39), 102.0f, g_colMuted,
                "F5 / Esc", 13.0f);

        AddRect(static_cast<float>(x + pw - 122), static_cast<float>(y + ph - 44), 104.0f, 28.0f, g_colSwitchOn);
        AddText(static_cast<float>(x + pw - 103), static_cast<float>(y + ph - 40), 84.0f, 0xFFFFFFFF,
                g_savedFlash ? Tr("Saved", "Guardado", "Guardado") : Tr("Save", "Guardar", "Guardar"), 14.5f);
    }

    if (ws::g_hudEnabled && !ws::g_fullProfilerOpen) {
        RenderHudOverlay(width, height, isOpen);
        InterlockedExchange(&g_hudDrawnInKhaos, 1);
    } else if (ws::g_fullProfilerOpen) {
        InterlockedExchange(&g_hudDrawnInKhaos, 1);
    }
    FlushVertices(d, width, height, true);
}

extern "C" __declspec(dllexport) bool KHAOS_ProcessWndProc(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp) {
    const bool fpOpen = ws::g_fullProfilerOpen;
    if (!KHAOS_IsMenuOpen() && !fpOpen && !g_mouseCaptured) return false;
    UiLock lock;
    const bool menuOpen = KHAOS_IsMenuOpen() || fpOpen;
    if (menuOpen && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP)) {
        if (wp == VK_ESCAPE || wp == 'E' || wp == VK_LEFT || wp == VK_RIGHT || wp == VK_F5) return true;
        return false;
    }
    if (msg == WM_MOUSEWHEEL && menuOpen && ws::g_fullProfilerOpen) {
        const short delta = static_cast<short>((wp >> 16) & 0xFFFF);
        const int step = delta > 0 ? -3 : 3;
        if (g_iniModalOpen) {
            g_iniScroll += step;
            if (g_iniScroll < 0) g_iniScroll = 0;
            return true;
        }
        g_fpScroll[g_fpTab] += step;
        if (g_fpScroll[g_fpTab] < 0) g_fpScroll[g_fpTab] = 0;
        return true;
    }
    if (msg == WM_LBUTTONUP) {
        const bool had = g_mouseCaptured || g_dragging || g_draggingHud || g_draggingSb;
        g_mouseCaptured = false;
        g_dragging = false;
        g_draggingHud = false;
        g_draggingSb = false;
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
        if (g_draggingSb && (wp & MK_LBUTTON)) {
            UpdateScrollFromMouseY(my);
        } else if (g_draggingHud && (wp & MK_LBUTTON)) {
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
            g_draggingSb = false;
        }
        return menuOpen;
    }

    if (!menuOpen) return false;

    // Handle clicks inside the Full Real-Time Log & Analyzer window
    if (ws::g_fullProfilerOpen) {
        int fx, fy, fw, fh;
        GetFullRect(g_width, g_height, fx, fy, fw, fh);
        const int pad = 16;
        if (mx < fx || mx > fx + fw || my < fy || my > fy + fh) return true;
        // Handle INI Editor Modal clicks if open
        if (g_iniModalOpen) {
            const int ix = fx + 60, iy = fy + 46, iw = fw - 120, ih = fh - 92;
            if (mx >= ix + iw - 40 && mx <= ix + iw - 6 && my >= iy + 4 && my <= iy + 32) {
                g_iniModalOpen = false;
                return true;
            }
            if (!g_iniNotFound) {
                if (mx >= ix + iw - 122 && mx <= ix + iw - 14 && my >= iy + ih - 36 && my <= iy + ih - 10) {
                    SaveModIni();
                    return true;
                }
                if (g_activeSb.valid && g_activeSb.targetId == 4 &&
                    mx >= g_activeSb.x - 4.0f && mx <= g_activeSb.x + g_activeSb.w + 4.0f &&
                    my >= g_activeSb.y && my <= g_activeSb.y + g_activeSb.h) {
                    if (my >= g_activeSb.thumbY && my <= g_activeSb.thumbY + g_activeSb.thumbH) {
                        g_dragSbOffsetY = static_cast<float>(my) - g_activeSb.thumbY;
                    } else {
                        g_dragSbOffsetY = g_activeSb.thumbH * 0.5f;
                        UpdateScrollFromMouseY(my);
                    }
                    g_draggingSb = true;
                    return true;
                }
                const int listY = iy + 52;
                const float rowH = 21.0f;
                const int maxRows = static_cast<int>((ih - 96) / rowH);
                if (my >= listY && my < listY + static_cast<int>(maxRows * rowH)) {
                    const int r = static_cast<int>((my - listY) / rowH);
                    const int idx = g_iniScroll + r;
                    if (idx >= 0 && idx < static_cast<int>(g_iniEntries.size())) {
                        IniEntry& e = g_iniEntries[idx];
                        const int valX = ix + iw - 236;
                        if (!e.isSection) {
                            if (e.isBool && mx >= valX + 60 && mx <= valX + 136) {
                                StepIniEntry(e, 1);
                            } else if ((e.isInt || e.isFloat) && mx >= valX && mx <= valX + 24) {
                                StepIniEntry(e, -1);
                            } else if ((e.isInt || e.isFloat) && mx >= valX + 144 && mx <= valX + 168) {
                                StepIniEntry(e, 1);
                            }
                        }
                    }
                }
            }
            return true;
        }
        // Close [X]
        if (my >= fy + 6 && my <= fy + 34 && mx >= fx + fw - 40 && mx <= fx + fw - 8) {
            ws::g_fullProfilerOpen = false;
            return true;
        }
        // Tabs
        const int tabY = fy + 40, tabH = 30, tabGap = 6;
        const int tabW = (fw - pad * 2 - tabGap * 3) / 4;
        if (my >= tabY && my <= tabY + tabH) {
            for (int t = 0; t < 4; ++t) {
                const int tx = fx + pad + t * (tabW + tabGap);
                if (mx >= tx && mx <= tx + tabW) {
                    g_fpTab = t;
                    return true;
                }
            }
        }
        const int cx = fx + pad;
        const int cy = tabY + tabH + 12;
        const int cw = fw - pad * 2;
        if (g_activeSb.valid && g_activeSb.targetId == g_fpTab &&
            mx >= g_activeSb.x - 4.0f && mx <= g_activeSb.x + g_activeSb.w + 4.0f &&
            my >= g_activeSb.y && my <= g_activeSb.y + g_activeSb.h) {
            if (my >= g_activeSb.thumbY && my <= g_activeSb.thumbY + g_activeSb.thumbH) {
                g_dragSbOffsetY = static_cast<float>(my) - g_activeSb.thumbY;
            } else {
                g_dragSbOffsetY = g_activeSb.thumbH * 0.5f;
                UpdateScrollFromMouseY(my);
            }
            g_draggingSb = true;
            return true;
        }
        if (g_fpTab == 1) {
            if (my >= cy && my <= cy + 28) {
                if (mx >= cx && mx <= cx + 118) { g_fpRolling = !g_fpRolling; g_fpScroll[1] = 0; }
                else {
                    for (int s = 0; s < 5; ++s) {
                        const int bx = cx + 130 + s * 78;
                        if (mx >= bx && mx <= bx + 72) {
                            if (g_fpScriptSort == s) g_fpScriptAsc = !g_fpScriptAsc;
                            else { g_fpScriptSort = s; g_fpScriptAsc = false; }
                            g_fpScroll[1] = 0;
                            break;
                        }
                    }
                }
            } else if (my >= cy + 34 && my <= cy + 58) {
                int col = -1;
                if (mx < cx + cw - 422) col = 6;       // Script
                else if (mx < cx + cw - 352) col = 0;  // Total %
                else if (mx < cx + cw - 274) col = 5;  // Total ms
                else if (mx < cx + cw - 200) col = 1;  // Avg ms
                else if (mx < cx + cw - 126) col = 2;  // Max ms
                else if (mx < cx + cw - 66) col = 3;   // Calls/s
                else col = 4;                          // Slices
                if (col >= 0) {
                    if (g_fpScriptSort == col) g_fpScriptAsc = !g_fpScriptAsc;
                    else { g_fpScriptSort = col; g_fpScriptAsc = (col == 6); }
                    g_fpScroll[1] = 0;
                }
            } else if (my >= cy + 60 && my <= fy + fh - 32) {
                const int rowIdx = g_fpScroll[1] + static_cast<int>((my - (cy + 60)) / 19.5f);
                const int count = ws::CopyAllScripts(g_fpScripts, ws::kMaxAllScripts, g_fpRolling, g_fpScriptSort, g_fpScriptAsc);
                if (rowIdx >= 0 && rowIdx < count) {
                    ws::ToggleCalmScript(g_fpScripts[rowIdx].name);
                }
            }
        } else if (g_fpTab == 2) {
            if (my >= cy && my <= cy + 28) {
                if (mx >= cx && mx <= cx + 118) { g_fpDllModsOnly = !g_fpDllModsOnly; g_fpScroll[2] = 0; }
                else if (mx >= cx + 126 && mx <= cx + 230) { g_fpDllHitch = !g_fpDllHitch; g_fpScroll[2] = 0; }
                else if (mx >= cx + 238 && mx <= cx + 342) { g_fpDllBlame = !g_fpDllBlame; g_fpScroll[2] = 0; }
                else if (mx >= cx + 402 && mx <= cx + 426) {
                    float v = ws::g_hitchThresholdMs - 5.0f;
                    ws::g_hitchThresholdMs = v < 10.0f ? 10.0f : v;
                } else if (mx >= cx + 474 && mx <= cx + 498) {
                    float v = ws::g_hitchThresholdMs + 5.0f;
                    ws::g_hitchThresholdMs = v > 100.0f ? 100.0f : v;
                }
            } else if (my >= cy + 136 && my <= cy + 160) {
                int col = -1;
                if (mx < cx + cw - 446) col = 0;       // Modulo / DLL
                else if (mx < cx + cw - 320) col = 1;  // Subsistema
                else if (mx < cx + cw - 250) col = 2;  // Geral %
                else if (mx < cx + cw - 180) col = 3;  // Hitch %
                else if (mx < cx + cw - 112) col = 4;  // Blame %
                else if (mx < cx + cw - 54) col = 5;   // Hits
                if (col >= 0) {
                    if (g_fpDllSort == col) g_fpDllAsc = !g_fpDllAsc;
                    else { g_fpDllSort = col; g_fpDllAsc = (col == 0 || col == 1); }
                    g_fpScroll[2] = 0;
                }
            } else if (my >= cy + 162 && my <= fy + fh - 32) {
                const int rowIdx = g_fpScroll[2] + static_cast<int>((my - (cy + 162)) / 19.5f);
                const int count = ws::CopyAllDlls(g_fpDlls, ws::kMaxAllDlls, g_fpDllHitch, g_fpDllBlame,
                                                  g_fpDllModsOnly, g_fpDllSort, g_fpDllAsc);
                if (rowIdx >= 0 && rowIdx < count) {
                    if (g_fpDlls[rowIdx].bucket == 1 && mx >= cx + cw - 52 && mx <= cx + cw - 14) {
                        OpenModIni(g_fpDlls[rowIdx].name);
                    } else {
                        ws::ToggleCalmDll(g_fpDlls[rowIdx].name);
                    }
                }
            }
        } else if (g_fpTab == 3 && my >= cy && my <= cy + 28) {
            if (mx >= cx && mx <= cx + 108) ws::g_logPaused = !ws::g_logPaused;
            else if (mx >= cx + 116 && mx <= cx + 208) { ws::ClearLogEvents(); g_fpScroll[3] = 0; }
            else if (mx >= cx + 216 && mx <= cx + 338) g_csvFlash = ws::ExportProfilerCsv();
        }
        return true;
    }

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

    // Module rows (11 rows)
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
        const int halfW = (pw - 44) / 2;
        const bool rightCol = (mx >= x + 18 + halfW + 4);
        if (my >= y + 438 && my <= y + 466) {
            if (!rightCol) ws::g_hudEnabled = !ws::g_hudEnabled;
            else ws::g_hudAlwaysVisible = !ws::g_hudAlwaysVisible;
            return true;
        }
        if (my >= y + 470 && my <= y + 498) {
            if (!rightCol) ws::g_hudCompact = !ws::g_hudCompact;
            else ws::g_hudTransparent = !ws::g_hudTransparent;
            return true;
        }
        if (my >= y + 502 && my <= y + 530) {
            if (!rightCol) ws::g_hudShowTopScripts = !ws::g_hudShowTopScripts;
            else ws::g_hudShowTopDlls = !ws::g_hudShowTopDlls;
            return true;
        }
        if (my >= y + 534 && my <= y + 562) {
            if (!rightCol) ws::g_autoUnfreezeNpc = !ws::g_autoUnfreezeNpc;
            else ws::g_sgsrOn = !ws::g_sgsrOn;
            return true;
        }
    }

    // Corner position presets
    if (my >= y + 570 && my <= y + 596) {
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
    if (my >= y + 606 && my <= y + 632) {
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

    // List size & Language selector controls (0=ENG, 1=PT-BR, 2=ES)
    if (my >= y + 644 && my <= y + 668) {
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
        } else {
            for (int li = 0; li < 3; ++li) {
                const int lx = x + 412 + li * 68;
                if (mx >= lx && mx <= lx + 62) {
                    ws::g_language = li;
                    break;
                }
            }
        }
        return true;
    }

    // Bottom buttons: Reset, Export CSV, Abrir Profiler, Guardar
    if (my >= y + ph - 46 && my <= y + ph - 12) {
        if (mx >= x + 18 && mx <= x + 136) ResetStats();
        else if (mx >= x + 144 && mx <= x + 262) { g_csvFlash = ws::ExportProfilerCsv(); }
        else if (mx >= x + 270 && mx <= x + 404) { ws::g_fullProfilerOpen = true; }
        else if (mx >= x + pw - 122 && mx <= x + pw - 18) { ws::SaveIniSettings(); g_savedFlash = true; }
        return true;
    }
    return true;
}
