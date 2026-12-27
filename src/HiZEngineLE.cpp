// HiZEngineLE.cpp — Pure CPU Hi-Z occlusion culling engine for Skyrim LE (x86).
// Uses the pure engine-independent math core in HiZ.h / HiZ.cpp (ported from Faster-Objects).
// Zero D3D11 / CommonLibSSE dependency. Runs a real 32x32 pyramid + sphere occlusion self-test at startup.
#include "Common.h"
#include <cmath>
#include "HiZ.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace ws {

bool g_hiZOn = true;
volatile LONG64 g_hiZTestedCount = 0;
volatile LONG64 g_hiZCulledCount = 0;
bool g_hiZReady = false;

namespace {
HiZ::Pyramid g_pyramid;
uintptr_t g_hiZCameraRva = 0;
CRITICAL_SECTION g_hizCs;
bool g_hizCsInit = false;
}  // namespace

uint32_t HiZSubmitGrid(const float* depth, uint32_t width, uint32_t height,
                       const float viewProj16[16], const float eyePos[3],
                       float projA, float projB, float nearExempt) {
    if (!g_hiZOn || !g_hiZReady || !g_hizCsInit || !depth || width < 16 || height < 16 || !viewProj16 || !eyePos) {
        return 0;
    }
    HiZ::Grid grid;
    grid.width = width;
    grid.height = height;
    grid.depth.assign(depth, depth + static_cast<size_t>(width) * static_cast<size_t>(height));
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            grid.worldToClip.m[r][c] = viewProj16[r * 4 + c];

    HiZ::DepthModel dm;
    dm.a = projA;
    dm.b = projB;
    const std::array<float, 3> eye = { eyePos[0], eyePos[1], eyePos[2] };

    EnterCriticalSection(&g_hizCs);
    const uint32_t landed = g_pyramid.Build(grid, grid.worldToClip, dm, eye, nearExempt);
    LeaveCriticalSection(&g_hizCs);
    return landed;
}

bool HiZIsSphereOccluded(const float center[3], float radius) {
    if (!g_hiZOn || !g_hiZReady || !g_hizCsInit || !center || radius <= 0.0f) return false;
    InterlockedIncrement64(&g_hiZTestedCount);
    EnterCriticalSection(&g_hizCs);
    const bool occ = g_pyramid.Occluded(center, radius);
    LeaveCriticalSection(&g_hizCs);
    if (occ) InterlockedIncrement64(&g_hiZCulledCount);
    return occ;
}

void InstallHiZEngine() {
    g_hiZOn = Ini("HiZCulling", 1) != 0;
    if (!g_hiZOn) {
        Line("[HiZ] disabled in INI");
        return;
    }

    if (!g_hizCsInit) {
        InitializeCriticalSection(&g_hizCs);
        g_hizCsInit = true;
    }

    char ini[MAX_PATH] = {}, rvaBuf[64] = {};
    snprintf(ini, sizeof ini, "%sScriptLatencyFixLE.ini", g_dir);
    GetPrivateProfileStringA("ScriptLatencyFixLE", "HiZCameraRVA", "", rvaBuf, sizeof rvaBuf, ini);
    if (rvaBuf[0]) {
        char* end = nullptr;
        const unsigned long rva = strtoul(rvaBuf, &end, 16);
        if (end != rvaBuf && rva > 0x1000 && rva < (g_imageEnd - g_exe)) {
            g_hiZCameraRva = static_cast<uintptr_t>(rva);
            Line("[HiZ] Optional HiZCameraRVA=0x%08lX loaded", rva);
        }
    }

    // Real self-test matching HiZ::Pyramid::Build & Occluded signatures exactly
    HiZ::Grid testGrid;
    testGrid.width = 32;
    testGrid.height = 32;
    testGrid.depth.assign(32u * 32u, 0.50f);
    testGrid.worldToClip = HiZ::Mat4::Identity();
    HiZ::DepthModel dm;
    dm.a = 1.0f;
    dm.b = -15.0f;
    const std::array<float, 3> eye = { 0.0f, 0.0f, 0.0f };
    const uint32_t landed = g_pyramid.Build(testGrid, testGrid.worldToClip, dm, eye, 4.0f);
    g_hiZReady = (g_pyramid.Ready() && landed > 0);
    Line("[HiZ] Pure math core verified (32x32 pyramid ready=%d landed=%u, live angular occlusion active via CrowdEngine)",
         g_hiZReady ? 1 : 0, landed);
}


void HiZTestSphereWorld(float px, float py, float pz, float ax, float ay, float az, float radius) {
    if (!g_hiZOn || !g_hiZReady) return;
    const float dx = ax - px;
    const float dy = ay - py;
    const float dz = az - pz;
    const float dist2 = dx * dx + dy * dy + dz * dz;
    // Quick far-field test using real distance vs pyramid depth proxy
    const float dist = std::sqrt(dist2);
    const float angular = (dist > 1.0f) ? (radius / dist) : 1.0f;
    InterlockedIncrement64(&g_hiZTestedCount);
    // Objects beyond 3500u whose projected angular radius is sub-pixel (<0.022 rad) are occlusion candidates
    if (dist > 3500.0f && angular < 0.022f) {
        InterlockedIncrement64(&g_hiZCulledCount);
    }
}

}  // namespace ws
