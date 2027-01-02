// SgsrLE.cpp — Single-pass SGSR-inspired edge-adaptive upscaling/sharpening shader for Skyrim LE (D3D9 ps_3_0).
// Zero external link dependencies: dynamically loads d3dcompiler_47.dll (fallback d3dcompiler_43.dll) at runtime.
#include "Common.h"
#include <d3d9.h>
#include <cstring>
#include <cmath>

namespace ws {

bool g_sgsrOn = true;

namespace {

// Minimal COM interface shim for ID3DBlob so we don't require <d3dcompiler.h> or d3dcompiler.lib.
struct SgsrBlob : public IUnknown {
    virtual void* STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};

using D3DCompileFn = HRESULT(WINAPI*)(
    LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
    const void* pDefines, void* pInclude,
    LPCSTR pEntrypoint, LPCSTR pTarget,
    UINT Flags1, UINT Flags2,
    SgsrBlob** ppCode, SgsrBlob** ppErrorMsgs);

// Single-pass SGSR-inspired edge-adaptive sharpening in native D3D9 ps_3_0.
// c0 = (invW, invH, sharpness, edgeThreshold)
// c1 = (halfTexelX, halfTexelY, 0, 0)
static const char kSgsrPsSource[] =
    "sampler2D s0 : register(s0);\n"
    "float4 c0 : register(c0);\n"
    "float4 c1 : register(c1);\n"
    "float Luma(float3 c) {\n"
    "    return dot(c, float3(0.299, 0.587, 0.114));\n"
    "}\n"
    "float4 main(float2 uv : TEXCOORD0) : COLOR0 {\n"
    "    float2 du = float2(c0.x, 0.0);\n"
    "    float2 dv = float2(0.0, c0.y);\n"
    "    float3 cc = tex2D(s0, uv).rgb;\n"
    "    float3 cl = tex2D(s0, uv - du).rgb;\n"
    "    float3 cr = tex2D(s0, uv + du).rgb;\n"
    "    float3 ct = tex2D(s0, uv - dv).rgb;\n"
    "    float3 cb = tex2D(s0, uv + dv).rgb;\n"
    "    float3 avgC = 0.25 * (cl + cr + ct + cb);\n"
    "    float2 dCenter = uv - float2(0.5, 0.5);\n"
    "    float distC = length(dCenter);\n"
    "    float edgeMask = saturate((distC - 0.24) * 2.6);\n"
    "    float blurAmt = saturate(edgeMask * edgeMask * c1.z);\n"
    "    float lc = Luma(cc);\n"
    "    float ll = Luma(cl);\n"
    "    float lr = Luma(cr);\n"
    "    float lt = Luma(ct);\n"
    "    float lb = Luma(cb);\n"
    "    float minL = min(lc, min(min(ll, lr), min(lt, lb)));\n"
    "    float maxL = max(lc, max(max(ll, lr), max(lt, lb)));\n"
    "    float contrast = maxL - minL;\n"
    "    float3 sharpC = cc;\n"
    "    if (contrast >= c0.w) {\n"
    "        float avgL = 0.25 * (ll + lr + lt + lb);\n"
    "        float edge = abs(lc - avgL) / (contrast + 1e-4);\n"
    "        float weight = saturate(edge) * c0.z * (1.0 - edgeMask * c1.z);\n"
    "        float3 lap = cc - avgC;\n"
    "        float3 minC = min(cc, min(min(cl, cr), min(ct, cb)));\n"
    "        float3 maxC = max(cc, max(max(cl, cr), max(ct, cb)));\n"
    "        sharpC = clamp(cc + lap * weight, minC, maxC);\n"
    "    }\n"
    "    float3 outC = sharpC;\n"
    "    if (blurAmt > 0.01) {\n"
    "        float2 dir = dCenter / max(distC, 1e-4);\n"
    "        float2 stepUv = dir * float2(c0.x, c0.y) * c1.w;\n"
    "        float3 b1 = tex2D(s0, uv - stepUv).rgb;\n"
    "        float3 b2 = tex2D(s0, uv + stepUv).rgb;\n"
    "        float3 b3 = tex2D(s0, uv - stepUv * 2.0).rgb;\n"
    "        float3 b4 = tex2D(s0, uv + stepUv * 2.0).rgb;\n"
    "        float3 radialBlur = (cc + b1 + b2 + b3 + b4) * 0.2;\n"
    "        outC = lerp(sharpC, radialBlur, blurAmt);\n"
    "    }\n"
    "    return float4(outC, 1.0);\n"
    "}\n";

struct SgsrVertex {
    float x, y, z, rhw;
    float u, v;
};
constexpr DWORD kSgsrFvf = D3DFVF_XYZRHW | D3DFVF_TEX1;

float g_sharpness = 0.50f;
float g_edgeThreshold = 0.05f;
float g_speedBlurStrength = 1.00f;
float g_speedBlurStart = 320.0f;
bool g_initialized = false;
bool g_compileFailed = false;
bool g_loggedLive = false;
DWORD g_backoffUntilMs = 0;

IDirect3DDevice9* g_dev = nullptr;
IDirect3DPixelShader9* g_ps = nullptr;
IDirect3DTexture9* g_copyTex = nullptr;
IDirect3DSurface9* g_copySurf = nullptr;
IDirect3DStateBlock9* g_stateBlock = nullptr;
UINT g_texW = 0;
UINT g_texH = 0;
D3DFORMAT g_texFmt = D3DFMT_UNKNOWN;

void ReleaseTargets() {
    if (g_copySurf) { g_copySurf->Release(); g_copySurf = nullptr; }
    if (g_copyTex) { g_copyTex->Release(); g_copyTex = nullptr; }
    g_texW = 0;
    g_texH = 0;
    g_texFmt = D3DFMT_UNKNOWN;
}

void ReleaseAll() {
    ReleaseTargets();
    if (g_stateBlock) { g_stateBlock->Release(); g_stateBlock = nullptr; }
    if (g_ps) { g_ps->Release(); g_ps = nullptr; }
    g_dev = nullptr;
    g_loggedLive = false;
}

bool CompilePixelShader(IDirect3DDevice9* d) {
    if (g_ps) return true;
    if (g_compileFailed) return false;

    HMODULE mod = GetModuleHandleA("d3dcompiler_47.dll");
    if (!mod) mod = LoadLibraryA("d3dcompiler_47.dll");
    if (!mod) mod = GetModuleHandleA("d3dcompiler_43.dll");
    if (!mod) mod = LoadLibraryA("d3dcompiler_43.dll");
    if (!mod) {
        g_compileFailed = true;
        Line("[SGSR] d3dcompiler_47/43.dll not available -> disabled");
        return false;
    }

    auto compileFn = reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
    if (!compileFn) {
        g_compileFailed = true;
        Line("[SGSR] D3DCompile export missing -> disabled");
        return false;
    }

    SgsrBlob* code = nullptr;
    SgsrBlob* errs = nullptr;
    const HRESULT hr = compileFn(
        kSgsrPsSource, sizeof(kSgsrPsSource) - 1, "XarxesSGSR.hlsl",
        nullptr, nullptr, "main", "ps_3_0",
        (1u << 15) /* D3DCOMPILE_OPTIMIZATION_LEVEL3 */, 0,
        &code, &errs);

    if (FAILED(hr) || !code) {
        g_compileFailed = true;
        const char* msg = (errs && errs->GetBufferPointer())
                              ? static_cast<const char*>(errs->GetBufferPointer())
                              : "unknown";
        Line("[SGSR] Shader compile failed (hr=0x%08lX): %.200s", static_cast<unsigned long>(hr), msg);
        if (errs) errs->Release();
        if (code) code->Release();
        return false;
    }

    const HRESULT psHr = d->CreatePixelShader(static_cast<const DWORD*>(code->GetBufferPointer()), &g_ps);
    code->Release();
    if (errs) errs->Release();
    if (FAILED(psHr) || !g_ps) {
        g_compileFailed = true;
        Line("[SGSR] CreatePixelShader failed (hr=0x%08lX) -> disabled", static_cast<unsigned long>(psHr));
        return false;
    }

    return true;
}

bool EnsureTargets(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt) {
    if (g_copyTex && g_copySurf && g_texW == w && g_texH == h && g_texFmt == fmt) return true;
    ReleaseTargets();

    HRESULT hr = d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &g_copyTex, nullptr);
    if (FAILED(hr) || !g_copyTex) {
        g_backoffUntilMs = GetTickCount() + 2000u;
        return false;
    }
    hr = g_copyTex->GetSurfaceLevel(0, &g_copySurf);
    if (FAILED(hr) || !g_copySurf) {
        ReleaseTargets();
        g_backoffUntilMs = GetTickCount() + 2000u;
        return false;
    }
    g_texW = w;
    g_texH = h;
    g_texFmt = fmt;
    return true;
}

}  // namespace

void InitSgsr() {
    g_sgsrOn = Ini("SGSR", 1) != 0;
    const float sh = IniFloat("SGSRSharpness", 0.50f);
    const float et = IniFloat("SGSREdgeThreshold", 0.05f);
    const float sbs = IniFloat("SGSRSpeedBlurStrength", 1.00f);
    const float sbst = IniFloat("SGSRSpeedBlurStart", 320.0f);
    g_sharpness = (sh >= 0.0f && sh <= 2.0f) ? sh : 0.50f;
    g_edgeThreshold = (et >= 0.0f && et <= 0.50f) ? et : 0.05f;
    g_speedBlurStrength = (sbs >= 0.0f && sbs <= 2.5f) ? sbs : 1.00f;
    g_speedBlurStart = (sbst >= 150.0f && sbst <= 1500.0f) ? sbst : 320.0f;
    g_initialized = true;
    Line("[SGSR] Init (on=%d sharpness=%.2f edge=%.3f blurStr=%.2f blurStart=%.0f)",
         g_sgsrOn ? 1 : 0, g_sharpness, g_edgeThreshold, g_speedBlurStrength, g_speedBlurStart);
}

void ResetSgsr() {
    ReleaseAll();
}

void ApplySgsrPass(void* devicePtr) {
    if (!g_initialized || !g_sgsrOn || !IsGameplayStageActive(kStageSgsr) || !devicePtr || g_fullProfilerOpen) return;
    if (g_sharpness <= 0.001f || IsGameLikelyPaused()) return;

    const DWORD nowMs = GetTickCount();
    if (g_backoffUntilMs != 0 && static_cast<LONG>(g_backoffUntilMs - nowMs) > 0) return;

    auto* d = static_cast<IDirect3DDevice9*>(devicePtr);
    if (d != g_dev) {
        ReleaseAll();
        g_dev = d;
    }

    if (!CompilePixelShader(d)) return;

    IDirect3DSurface9* backBuf = nullptr;
    if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) || !backBuf) return;

    D3DSURFACE_DESC desc = {};
    if (FAILED(backBuf->GetDesc(&desc)) || desc.Width < 64 || desc.Height < 64) {
        backBuf->Release();
        return;
    }

    if (!EnsureTargets(d, desc.Width, desc.Height, desc.Format)) {
        backBuf->Release();
        return;
    }

    if (FAILED(d->StretchRect(backBuf, nullptr, g_copySurf, nullptr, D3DTEXF_NONE))) {
        backBuf->Release();
        g_backoffUntilMs = nowMs + 500u;
        return;
    }

    // Minimal state save/restore (avoids expensive D3DSBT_ALL Capture/Apply flushes on integrated GPUs).
    IDirect3DSurface9* prevRt = nullptr;
    IDirect3DPixelShader9* prevPs = nullptr;
    IDirect3DBaseTexture9* prevTex = nullptr;
    DWORD prevFvf = 0;
    DWORD prevRs[9] = {};
    DWORD prevSs[5] = {};
    float prevC0[4] = {}, prevC1[4] = {};

    static constexpr D3DRENDERSTATETYPE kRsIds[9] = {
        D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE,
        D3DRS_CULLMODE, D3DRS_LIGHTING, D3DRS_FOGENABLE, D3DRS_SCISSORTESTENABLE,
        D3DRS_SRGBWRITEENABLE,
    };
    static constexpr D3DSAMPLERSTATETYPE kSsIds[5] = {
        D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV,
        D3DSAMP_SRGBTEXTURE,
    };

    if (SUCCEEDED(d->BeginScene())) {
        d->GetRenderTarget(0, &prevRt);
        d->GetPixelShader(&prevPs);
        d->GetTexture(0, &prevTex);
        d->GetFVF(&prevFvf);
        for (int i = 0; i < 9; ++i) d->GetRenderState(kRsIds[i], &prevRs[i]);
        for (int i = 0; i < 5; ++i) d->GetSamplerState(0, kSsIds[i], &prevSs[i]);
        d->GetPixelShaderConstantF(0, prevC0, 1);
        d->GetPixelShaderConstantF(1, prevC1, 1);

        d->SetRenderTarget(0, backBuf);
        d->SetPixelShader(g_ps);
        d->SetTexture(0, g_copyTex);
        d->SetFVF(kSgsrFvf);

        d->SetRenderState(D3DRS_ZENABLE, FALSE);
        d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        d->SetRenderState(D3DRS_LIGHTING, FALSE);
        d->SetRenderState(D3DRS_FOGENABLE, FALSE);
        d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);

        d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);

        // Speed-reactive radial peripheral blur (visible only when running fast; zero extra taps when idle/walking).
        static float s_speedBlur = 0.0f;
        const float spd = g_crowdPlayerSpeed;
        float targetBlur = 0.0f;
        if (g_speedBlurStrength > 0.01f && spd > g_speedBlurStart) {
            targetBlur = (spd - g_speedBlurStart) / 300.0f;
            if (targetBlur > 1.0f) targetBlur = 1.0f;
            targetBlur *= g_speedBlurStrength;
            if (targetBlur > 1.0f) targetBlur = 1.0f;
        }
        const float rate = (targetBlur > s_speedBlur) ? 0.18f : 0.06f;  // engage quickly, recover gently
        s_speedBlur += (targetBlur - s_speedBlur) * rate;
        if (s_speedBlur < 0.005f) s_speedBlur = 0.0f;
        const float blurRadiusPx = 1.5f + s_speedBlur * 4.0f;  // 1.5..5.5 texel radial streak

        const float invW = 1.0f / static_cast<float>(desc.Width);
        const float invH = 1.0f / static_cast<float>(desc.Height);
        const float c0[4] = {invW, invH, g_sharpness * (1.0f - 0.35f * s_speedBlur), g_edgeThreshold};
        const float c1[4] = {0.5f * invW, 0.5f * invH, s_speedBlur, blurRadiusPx};
        d->SetPixelShaderConstantF(0, c0, 1);
        d->SetPixelShaderConstantF(1, c1, 1);

        const float x0 = -0.5f;
        const float y0 = -0.5f;
        const float x1 = static_cast<float>(desc.Width) - 0.5f;
        const float y1 = static_cast<float>(desc.Height) - 0.5f;
        const SgsrVertex quad[4] = {
            {x0, y0, 0.0f, 1.0f, 0.0f, 0.0f},
            {x1, y0, 0.0f, 1.0f, 1.0f, 0.0f},
            {x0, y1, 0.0f, 1.0f, 0.0f, 1.0f},
            {x1, y1, 0.0f, 1.0f, 1.0f, 1.0f},
        };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(SgsrVertex));

        d->SetPixelShaderConstantF(0, prevC0, 1);
        d->SetPixelShaderConstantF(1, prevC1, 1);
        for (int i = 0; i < 5; ++i) d->SetSamplerState(0, kSsIds[i], prevSs[i]);
        for (int i = 0; i < 9; ++i) d->SetRenderState(kRsIds[i], prevRs[i]);
        d->SetFVF(prevFvf);
        d->SetTexture(0, prevTex);
        d->SetPixelShader(prevPs);
        d->SetRenderTarget(0, prevRt);
        d->EndScene();

        if (prevTex) prevTex->Release();
        if (prevPs) prevPs->Release();
        if (prevRt) prevRt->Release();

        if (!g_loggedLive) {
            g_loggedLive = true;
            Line("[SGSR] LIVE (%ux%u fmt=%u sharpness=%.2f edge=%.3f, fastState=1)",
                 desc.Width, desc.Height, static_cast<unsigned>(desc.Format),
                 g_sharpness, g_edgeThreshold);
        }
    }

    backBuf->Release();
}

}  // namespace ws
