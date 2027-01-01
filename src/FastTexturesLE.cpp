// FastTexturesLE.cpp — Safe D3D9 VRAM optimizer for Skyrim LE (1.9.32.0, x86).
// Supports BOTH:
//   1) D3DPOOL_MANAGED compressed DXT1-DXT5 via official IDirect3DTexture9::SetLOD()
//   2) D3DPOOL_DEFAULT (Usage=0) compressed DXT1-DXT5 1K/2K/4K/8K via CreateTexture (vtable[23]) +
//      UpdateTexture (vtable[31]) using a temporary SYSTEMMEM staging texture (100% D3D9-legal;
//      D3DPOOL_DEFAULT+Usage=0 textures can never be locked by the game).
#include "Common.h"
#include <d3d9.h>
#include <cstring>
#include <unordered_map>

namespace ws {

bool g_fastTexturesOn = true;
int g_fastTexturesMipSkip = 1;
int g_fastTexturesMinEdge = 1024;
volatile LONG64 g_ftTexCreated = 0;
volatile LONG64 g_ftTexLarge1k = 0;
volatile LONG64 g_ftTexLarge2k = 0;
volatile LONG64 g_ftEstVramBytes = 0;
volatile LONG64 g_ftSavedVramBytes = 0;
volatile LONG64 g_ftSkippedMips = 0;

namespace {

using CreateTextureFn = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*);
using UpdateTextureFn = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, IDirect3DBaseTexture9*, IDirect3DBaseTexture9*);

CreateTextureFn g_origCreateTexture = nullptr;
UpdateTextureFn g_origUpdateTexture = nullptr;
IDirect3DDevice9* g_ftDevice = nullptr;

struct DownscaleInfo {
    UINT skip;
    UINT dstW;
    UINT dstH;
    UINT dstLevels;
    D3DFORMAT fmt;
};

SRWLOCK g_ftMapLock = SRWLOCK_INIT;
std::unordered_map<IDirect3DBaseTexture9*, DownscaleInfo> g_downscaledDst;

LONG64 EstimateTextureBytes(UINT w, UINT h, UINT levels, D3DFORMAT fmt) {
    LONG64 bppNum = 4, bppDen = 1;
    switch (fmt) {
        case D3DFMT_DXT1: bppNum = 1; bppDen = 2; break;
        case D3DFMT_DXT2:
        case D3DFMT_DXT3:
        case D3DFMT_DXT4:
        case D3DFMT_DXT5: bppNum = 1; bppDen = 1; break;
        case D3DFMT_R5G6B5:
        case D3DFMT_A1R5G5B5:
        case D3DFMT_X1R5G5B5:
        case D3DFMT_A4R4G4B4: bppNum = 2; bppDen = 1; break;
        default: bppNum = 4; bppDen = 1; break;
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

UINT ComputeRowCountDxt(UINT h) {
    UINT blocksY = (h + 3u) / 4u;
    return blocksY > 0 ? blocksY : 1u;
}

UINT ComputeDxtRowBytes(UINT w, D3DFORMAT fmt) {
    UINT blocksX = (w + 3u) / 4u;
    if (blocksX == 0) blocksX = 1u;
    const UINT blockBytes = (fmt == D3DFMT_DXT1) ? 8u : 16u;
    return blocksX * blockBytes;
}

UINT EffectiveMipSkip(UINT maxEdge) {
    if (g_fastTexturesMipSkip <= 0) return 0u;
    UINT skip = static_cast<UINT>(g_fastTexturesMipSkip > 2 ? 2 : g_fastTexturesMipSkip);
    const float spd = g_crowdPlayerSpeed;
    // Velocity-aware mip boost: while running/galloping across cells, clamp incoming
    // large textures (>= 1024px) to mipSkip 2 to cut cell-border VRAM/upload bursts.
    if (spd >= 340.0f && maxEdge >= 1024u && skip < 2u) {
        return 2u;
    }
    if (spd >= 180.0f && maxEdge >= 2048u && skip < 2u) {
        return 2u;
    }
    return skip;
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
    const bool isRtOrDs = (Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC)) != 0;
    const UINT maxEdge = Width > Height ? Width : Height;

    // Path A: D3DPOOL_DEFAULT, Usage=0, compressed DXT >= MinEdge (4K/8K/2K/1K)
    // Shrink BEFORE creating the GPU texture, then feed shifted mips inside HookUpdateTexture!
    if (g_fastTexturesOn && IsGameplayStageActive(kStageFastTextures) && dev == g_ftDevice && !isRtOrDs && Usage == 0 &&
        Pool == D3DPOOL_DEFAULT && IsCompressedDxt(Format) &&
        g_fastTexturesMipSkip > 0 && maxEdge >= static_cast<UINT>(g_fastTexturesMinEdge) &&
        (Levels == 0u || Levels >= 5u) && ppTexture) {
        const UINT skipMax = EffectiveMipSkip(maxEdge);
        UINT skip = 0;
        UINT nw = Width, nh = Height;
        UINT testEdge = maxEdge;
        while (skip < skipMax && testEdge >= 1024u) {
            nw = (nw > 4u) ? (nw >> 1) : 4u;
            nh = (nh > 4u) ? (nh >> 1) : 4u;
            testEdge >>= 1;
            ++skip;
        }
        const UINT nLevels = (Levels == 0u) ? 0u : ((Levels > skip) ? (Levels - skip) : 1u);
        if (skip > 0 && (Levels == 0u || nLevels >= 4u)) {
            const HRESULT hr = g_origCreateTexture(dev, nw, nh, nLevels, Usage, Format, Pool, ppTexture, pSharedHandle);
            if (SUCCEEDED(hr) && *ppTexture) {
                const UINT realDstLevels = (*ppTexture)->GetLevelCount();
                const UINT realOrigLevels = realDstLevels + skip;
                AcquireSRWLockExclusive(&g_ftMapLock);
                g_downscaledDst[*ppTexture] = DownscaleInfo{skip, nw, nh, realDstLevels, Format};
                ReleaseSRWLockExclusive(&g_ftMapLock);
                InterlockedIncrement64(&g_ftTexCreated);
                if (maxEdge >= 2048u) InterlockedIncrement64(&g_ftTexLarge2k);
                else if (maxEdge >= 1024u) InterlockedIncrement64(&g_ftTexLarge1k);
                InterlockedAdd64(&g_ftEstVramBytes, EstimateTextureBytes(Width, Height, realOrigLevels, Format));
                InterlockedIncrement64(&g_ftSkippedMips);
                InterlockedAdd64(&g_ftSavedVramBytes, EstimateSkippedBytes(Width, Height, realOrigLevels, Format, skip));
                return hr;
            }
        }
    }

    const HRESULT hr = g_origCreateTexture(dev, Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle);
    if (FAILED(hr) || !g_fastTexturesOn || dev != g_ftDevice) return hr;

    InterlockedIncrement64(&g_ftTexCreated);
    if (!isRtOrDs) {
        if (maxEdge >= 2048u) InterlockedIncrement64(&g_ftTexLarge2k);
        else if (maxEdge >= 1024u) InterlockedIncrement64(&g_ftTexLarge1k);
        InterlockedAdd64(&g_ftEstVramBytes, EstimateTextureBytes(Width, Height, Levels, Format));
    }

    // Path B: D3DPOOL_MANAGED compressed DXT >= MinEdge via official SetLOD()
    if (IsGameplayStageActive(kStageFastTextures) && !isRtOrDs && Pool == D3DPOOL_MANAGED && IsCompressedDxt(Format) &&
        g_fastTexturesMipSkip > 0 && maxEdge >= static_cast<UINT>(g_fastTexturesMinEdge) &&
        ppTexture && *ppTexture) {
        const UINT realLevels = (*ppTexture)->GetLevelCount();
        if (realLevels >= 5u) {
            const UINT skip = EffectiveMipSkip(maxEdge);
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

HRESULT STDMETHODCALLTYPE HookUpdateTexture(
    IDirect3DDevice9* dev,
    IDirect3DBaseTexture9* pSourceTexture,
    IDirect3DBaseTexture9* pDestinationTexture) {
    if (!g_fastTexturesOn || dev != g_ftDevice || !pSourceTexture || !pDestinationTexture) {
        return g_origUpdateTexture(dev, pSourceTexture, pDestinationTexture);
    }

    DownscaleInfo info{};
    bool found = false;
    AcquireSRWLockShared(&g_ftMapLock);
    auto it = g_downscaledDst.find(pDestinationTexture);
    if (it != g_downscaledDst.end()) {
        info = it->second;
        found = true;
    }
    ReleaseSRWLockShared(&g_ftMapLock);

    if (!found) {
        return g_origUpdateTexture(dev, pSourceTexture, pDestinationTexture);
    }

    // Remove entry once copied (one-shot staging upload)
    AcquireSRWLockExclusive(&g_ftMapLock);
    g_downscaledDst.erase(pDestinationTexture);
    ReleaseSRWLockExclusive(&g_ftMapLock);

    static const GUID kIID_IDirect3DTexture9 = {
    0x85c31227, 0x3de5, 0x4f00, {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}
};

    IDirect3DTexture9* srcTex = nullptr;
    if (FAILED(pSourceTexture->QueryInterface(kIID_IDirect3DTexture9, reinterpret_cast<void**>(&srcTex))) || !srcTex) {
        return g_origUpdateTexture(dev, pSourceTexture, pDestinationTexture);
    }

    IDirect3DTexture9* tmpSys = nullptr;
    HRESULT hr = g_origCreateTexture(dev, info.dstW, info.dstH, info.dstLevels, 0, info.fmt, D3DPOOL_SYSTEMMEM, &tmpSys, nullptr);
    if (FAILED(hr) || !tmpSys) {
        srcTex->Release();
        return g_origUpdateTexture(dev, pSourceTexture, pDestinationTexture);
    }

    const UINT srcLevels = srcTex->GetLevelCount();
    const UINT copyLevels = (srcLevels > info.skip && (srcLevels - info.skip) < info.dstLevels)
                                ? (srcLevels - info.skip)
                                : info.dstLevels;
    bool copyOk = true;
    for (UINT lvl = 0; lvl < copyLevels; ++lvl) {
        D3DSURFACE_DESC sdesc{};
        if (FAILED(srcTex->GetLevelDesc(lvl + info.skip, &sdesc))) { copyOk = false; break; }
        D3DLOCKED_RECT slr{}, dlr{};
        if (FAILED(srcTex->LockRect(lvl + info.skip, &slr, nullptr, D3DLOCK_READONLY))) { copyOk = false; break; }
        if (FAILED(tmpSys->LockRect(lvl, &dlr, nullptr, 0))) {
            srcTex->UnlockRect(lvl + info.skip);
            copyOk = false;
            break;
        }
        const UINT rows = ComputeRowCountDxt(sdesc.Height);
        const UINT rowBytes = ComputeDxtRowBytes(sdesc.Width, info.fmt);
        const uint8_t* sp = static_cast<const uint8_t*>(slr.pBits);
        uint8_t* dp = static_cast<uint8_t*>(dlr.pBits);
        const UINT copyPitch = (rowBytes <= static_cast<UINT>(slr.Pitch) && rowBytes <= static_cast<UINT>(dlr.Pitch))
                                   ? rowBytes
                                   : static_cast<UINT>(slr.Pitch < dlr.Pitch ? slr.Pitch : dlr.Pitch);
        for (UINT r = 0; r < rows; ++r) {
            memcpy(dp + r * dlr.Pitch, sp + r * slr.Pitch, copyPitch);
        }
        tmpSys->UnlockRect(lvl);
        srcTex->UnlockRect(lvl + info.skip);
    }

    srcTex->Release();
    if (copyOk) {
        hr = g_origUpdateTexture(dev, tmpSys, pDestinationTexture);
    }
    tmpSys->Release();
    return hr;
}

}  // namespace

void InstallFastTextures() {
    g_fastTexturesOn = Ini("FastTextures", 1) != 0;
    g_fastTexturesMipSkip = static_cast<int>(Ini("FastTexturesMipSkip", 1));
    if (g_fastTexturesMipSkip < 0) g_fastTexturesMipSkip = 0;
    if (g_fastTexturesMipSkip > 2) g_fastTexturesMipSkip = 2;
    g_fastTexturesMinEdge = static_cast<int>(Ini("FastTexturesMinEdge", 1024));
    if (g_fastTexturesMinEdge < 1024) g_fastTexturesMinEdge = 1024;
    Line("[FastTextures] Ready (on=%d, mipSkip=%d, minEdge=%d; DXT SetLOD + DEFAULT/UpdateTexture downscaler)",
         g_fastTexturesOn ? 1 : 0, g_fastTexturesMipSkip, g_fastTexturesMinEdge);
}

void EnsureFastTexturesDeviceHook(void* d3d9Device) {
    if (!g_fastTexturesOn || !d3d9Device || g_origCreateTexture) return;
    auto* dev = static_cast<IDirect3DDevice9*>(d3d9Device);
    void** vtable = *reinterpret_cast<void***>(dev);
    if (!vtable) return;
    DWORD old = 0;
    void** slot23 = &vtable[23];  // IDirect3DDevice9::CreateTexture
    void** slot31 = &vtable[31];  // IDirect3DDevice9::UpdateTexture
    if (VirtualProtect(slot23, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        g_ftDevice = dev;
        g_origCreateTexture = reinterpret_cast<CreateTextureFn>(*slot23);
        *slot23 = reinterpret_cast<void*>(&HookCreateTexture);
        VirtualProtect(slot23, sizeof(void*), old, &old);
    }
    if (VirtualProtect(slot31, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        g_origUpdateTexture = reinterpret_cast<UpdateTextureFn>(*slot31);
        *slot31 = reinterpret_cast<void*>(&HookUpdateTexture);
        VirtualProtect(slot31, sizeof(void*), old, &old);
    }
    Line("[FastTextures] Hooked CreateTexture (vtable[23]) + UpdateTexture (vtable[31])");
}

}  // namespace ws
