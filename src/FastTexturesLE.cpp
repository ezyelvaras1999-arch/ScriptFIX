// FastTexturesLE.cpp — Direct3D 9 texture VRAM/mip optimizer & telemetry for Skyrim LE (x86).
// Adapts DownscalerRules exclusion concepts from Faster-Textures to native D3D9:
// Uses official IDirect3DTexture9::SetLOD() on D3DPOOL_MANAGED compressed DXT textures ONLY.
// This keeps LockRect(0) 100% safe (zero buffer overflow risk) while cutting VRAM footprint by
// ~75% (MipSkip=1) to ~94% (MipSkip=2) on large textures — critical inside 32-bit TESV.exe.
#include "Common.h"
#include <d3d9.h>
#include <cstdio>

namespace ws {

bool g_fastTexturesOn = true;
int g_fastTexturesMipSkip = 0;   // 0 = telemetry only (default safe), 1..2 = SetLOD on large DXT textures
int g_fastTexturesMinEdge = 1024;

volatile LONG64 g_ftTexCreated = 0;
volatile LONG64 g_ftTexLarge1k = 0;
volatile LONG64 g_ftTexLarge2k = 0;
volatile LONG64 g_ftEstVramBytes = 0;
volatile LONG64 g_ftSavedVramBytes = 0;
volatile LONG64 g_ftSkippedMips = 0;

namespace {

using CreateTextureFn = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9* dev,
    UINT Width,
    UINT Height,
    UINT Levels,
    DWORD Usage,
    D3DFORMAT Format,
    D3DPOOL Pool,
    IDirect3DTexture9** ppTexture,
    HANDLE* pSharedHandle);

CreateTextureFn g_origCreateTexture = nullptr;
void** g_createTexSlot = nullptr;
IDirect3DDevice9* g_ftDevice = nullptr;

LONG64 EstimateTextureBytes(UINT w, UINT h, UINT levels, D3DFORMAT fmt) {
    if (w == 0 || h == 0) return 0;
    UINT bppNum = 4, bppDen = 1;
    switch (fmt) {
        case D3DFMT_DXT1: bppNum = 1; bppDen = 2; break;       // 0.5 B/px
        case D3DFMT_DXT2:
        case D3DFMT_DXT3:
        case D3DFMT_DXT4:
        case D3DFMT_DXT5: bppNum = 1; bppDen = 1; break;       // 1.0 B/px
        case D3DFMT_R5G6B5:
        case D3DFMT_X1R5G5B5:
        case D3DFMT_A1R5G5B5:
        case D3DFMT_A4R4G4B4:
        case D3DFMT_D16: bppNum = 2; bppDen = 1; break;
        case D3DFMT_R8G8B8: bppNum = 3; bppDen = 1; break;
        case D3DFMT_A8B8G8R8:
        case D3DFMT_A8R8G8B8:
        case D3DFMT_X8R8G8B8:
        case D3DFMT_D24S8:
        case D3DFMT_D24X8:
        case D3DFMT_R32F: bppNum = 4; bppDen = 1; break;
        case D3DFMT_A16B16G16R16F: bppNum = 8; bppDen = 1; break;
        case D3DFMT_A32B32G32R32F: bppNum = 16; bppDen = 1; break;
        case D3DFMT_L8:
        case D3DFMT_A8: bppNum = 1; bppDen = 1; break;
        default: break;
    }

    LONG64 total = 0;
    UINT curW = w, curH = h;
    const UINT maxLevels = (levels == 0) ? 16u : levels;
    for (UINT i = 0; i < maxLevels; ++i) {
        const LONG64 px = static_cast<LONG64>(curW) * static_cast<LONG64>(curH);
        const LONG64 bytes = (px * bppNum) / bppDen;
        total += (bytes > 0 ? bytes : 16);
        if (curW == 1 && curH == 1) break;
        if (curW > 1) curW >>= 1;
        if (curH > 1) curH >>= 1;
    }
    return total;
}

LONG64 EstimateSkippedBytes(UINT w, UINT h, UINT levels, D3DFORMAT fmt, UINT skip) {
    if (skip == 0 || levels <= skip) return 0;
    const LONG64 full = EstimateTextureBytes(w, h, levels, fmt);
    UINT sw = w, sh = h;
    for (UINT i = 0; i < skip; ++i) {
        if (sw > 1) sw >>= 1;
        if (sh > 1) sh >>= 1;
    }
    const LONG64 reduced = EstimateTextureBytes(sw, sh, levels - skip, fmt);
    return full > reduced ? (full - reduced) : 0;
}

bool IsCompressedDxt(D3DFORMAT fmt) {
    return fmt == D3DFMT_DXT1 || fmt == D3DFMT_DXT2 || fmt == D3DFMT_DXT3 ||
           fmt == D3DFMT_DXT4 || fmt == D3DFMT_DXT5;
}

HRESULT STDMETHODCALLTYPE HookCreateTexture(
    IDirect3DDevice9* dev,
    UINT Width,
    UINT Height,
    UINT Levels,
    DWORD Usage,
    D3DFORMAT Format,
    D3DPOOL Pool,
    IDirect3DTexture9** ppTexture,
    HANDLE* pSharedHandle) {
    const HRESULT hr = g_origCreateTexture(dev, Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle);
    if (FAILED(hr) || !g_fastTexturesOn || dev != g_ftDevice) return hr;

    // Never touch render targets, depth/stencil surfaces, or dynamic UI/font textures.
    const bool isRtOrDs = (Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC)) != 0;
    const UINT maxEdge = Width > Height ? Width : Height;
    InterlockedIncrement64(&g_ftTexCreated);
    if (!isRtOrDs) {
        if (maxEdge >= 2048u) InterlockedIncrement64(&g_ftTexLarge2k);
        else if (maxEdge >= 1024u) InterlockedIncrement64(&g_ftTexLarge1k);
        InterlockedAdd64(&g_ftEstVramBytes, EstimateTextureBytes(Width, Height, Levels, Format));
    }

    // Log first 6 large (1K+) texture descriptors once so we know exact Pool/Levels/Format in Skyrim LE
    static volatile LONG g_ftSampleCount = 0;
    if (!isRtOrDs && maxEdge >= static_cast<UINT>(g_fastTexturesMinEdge) && ppTexture && *ppTexture) {
        const LONG sampleIdx = InterlockedIncrement(&g_ftSampleCount);
        const UINT realLevels = (*ppTexture)->GetLevelCount();
        if (sampleIdx <= 6) {
            Line("[FastTextures] Sample #%ld: %ux%u inLevels=%u realLevels=%u fmt=0x%08X pool=%u usage=0x%X dxt=%d",
                 sampleIdx, Width, Height, Levels, realLevels, static_cast<UINT>(Format),
                 static_cast<UINT>(Pool), static_cast<UINT>(Usage), IsCompressedDxt(Format) ? 1 : 0);
        }

        // Safe VRAM optimization: official D3D9 SetLOD() ONLY on D3DPOOL_MANAGED compressed mipmapped textures
        // >= MinEdge (skips UI/HUD/fonts/uncompressed overlays automatically, keeps LockRect(0) 100% safe).
        // Use realLevels from GetLevelCount() because Skyrim often passes Levels=0 (full mip chain).
        if (Pool == D3DPOOL_MANAGED && IsCompressedDxt(Format) &&
            realLevels >= 5u && g_fastTexturesMipSkip > 0) {
            const UINT skip = static_cast<UINT>(g_fastTexturesMipSkip > 2 ? 2 : g_fastTexturesMipSkip);
            UINT safeSkip = 0;
            UINT testEdge = maxEdge;
            while (safeSkip < skip && testEdge >= 1024u && (realLevels - safeSkip) > 4u) {
                testEdge >>= 1;
                ++safeSkip;
            }
            if (safeSkip > 0) {
                (*ppTexture)->SetLOD(safeSkip);
                InterlockedIncrement64(&g_ftSkippedMips);
                InterlockedAdd64(&g_ftSavedVramBytes, EstimateSkippedBytes(Width, Height, realLevels, Format, safeSkip));
            }
        }
    }
    return hr;
}

}  // namespace

void InstallFastTextures() {
    g_fastTexturesOn = Ini("FastTextures", 1) != 0;
    g_fastTexturesMipSkip = static_cast<int>(Ini("FastTexturesMipSkip", 0));
    if (g_fastTexturesMipSkip < 0) g_fastTexturesMipSkip = 0;
    if (g_fastTexturesMipSkip > 2) g_fastTexturesMipSkip = 2;
    g_fastTexturesMinEdge = static_cast<int>(Ini("FastTexturesMinEdge", 1024));
    if (g_fastTexturesMinEdge < 512) g_fastTexturesMinEdge = 512;
    Line("[FastTextures] Ready (on=%d, mipSkip=%d, minEdge=%d; SetLOD safe mode for D3DPOOL_MANAGED DXT)",
         g_fastTexturesOn ? 1 : 0, g_fastTexturesMipSkip, g_fastTexturesMinEdge);
}

void EnsureFastTexturesDeviceHook(void* d3d9Device) {
    if (!g_fastTexturesOn || !d3d9Device || g_origCreateTexture) return;
    auto* dev = static_cast<IDirect3DDevice9*>(d3d9Device);
    void** vtable = *reinterpret_cast<void***>(dev);
    if (!vtable) return;
    void** slot23 = &vtable[23];  // IDirect3DDevice9::CreateTexture
    DWORD old = 0;
    if (VirtualProtect(slot23, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        g_ftDevice = dev;
        g_origCreateTexture = reinterpret_cast<CreateTextureFn>(*slot23);
        *slot23 = reinterpret_cast<void*>(&HookCreateTexture);
        g_createTexSlot = slot23;
        VirtualProtect(slot23, sizeof(void*), old, &old);
        Line("[FastTextures] IDirect3DDevice9::CreateTexture hooked (vtable[23])");
    }
}

}  // namespace ws
