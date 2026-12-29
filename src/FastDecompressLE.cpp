// FastDecompressLE.cpp — Safe zlib discovery (with .rdata->.text XREF finder), L1 prefetch & timing harness
// for Skyrim LE (TESV.exe 1.9.32.0, x86). Adapted from FastDecompressSkyrim's DecompressHooks.cpp.
#include "Common.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>

namespace ws {

bool g_fastDecompressOn = true;
volatile LONG64 g_fdZlibCalls = 0;
volatile LONG64 g_fdZlibBytesOut = 0;
volatile LONG64 g_fdZlibTicks = 0;
bool g_fdHooksInstalled = false;

namespace {

inline void PrefetchSource(const void* addr, size_t bytes) {
    if (!addr || bytes == 0) return;
    const char* p = static_cast<const char*>(addr);
    if (bytes < 4096u) return;  // avoid L1 pollution on tiny blocks
    const size_t cap = bytes > 16384u ? 16384u : bytes;
    const char* end = p + cap;
    for (; p < end; p += 64) {
        _mm_prefetch(p, _MM_HINT_T0);
    }
}

uint32_t ReadRvaIni(const char* ini, const char* key) {
    char buf[64] = {};
    GetPrivateProfileStringA("Xarxes", key, "", buf, sizeof buf, ini);
    if (!buf[0]) return 0;
    char* end = nullptr;
    const unsigned long rva = strtoul(buf, &end, 16);
    if (end == buf || rva < 0x1000 || rva >= (g_imageEnd - g_exe)) return 0;
    return static_cast<uint32_t>(rva);
}

// Find probable function start by walking backward from a code XREF (supports standard and /Oy FPO prologues).
uint32_t FindPrologueBack(uintptr_t codeAddr, bool* outPadBoundary = nullptr) {
    const BYTE* p = reinterpret_cast<const BYTE*>(codeAddr);
    for (size_t back = 4; back < 0x1000; ++back) {
        const BYTE* q = p - back;
        if (reinterpret_cast<uintptr_t>(q) <= g_exe + 0x1000) break;
        if (q[0] == 0x55 && q[1] == 0x8B && q[2] == 0xEC) {
            if (q[-1] == 0xCC || q[-1] == 0x90 || q[-1] == 0xC3) {
                if (outPadBoundary) *outPadBoundary = (q[-1] == 0xCC);
                return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(q) - g_exe);
            }
        }
        if (q[0] == 0x8B && q[1] == 0xFF && q[2] == 0x55 && q[3] == 0x8B && q[4] == 0xEC) {
            if (outPadBoundary) *outPadBoundary = true;
            return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(q) - g_exe);
        }
        // FPO / frame-pointer-omitted function after 2+ int3/nop padding bytes
        if (q[-1] == 0xCC && q[-2] == 0xCC) {
            const BYTE b0 = q[0];
            if (b0 == 0x55 || b0 == 0x53 || b0 == 0x56 || b0 == 0x57 ||
                (b0 == 0x83 && q[1] == 0xEC) || (b0 == 0x81 && q[1] == 0xEC)) {
                if (outPadBoundary) *outPadBoundary = true;
                return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(q) - g_exe);
            }
        }
    }
    return 0;
}

void LogBytesHex(const char* label, uintptr_t addr, size_t count) {
    if (addr < g_exe + 0x1000 || addr + count >= g_imageEnd) return;
    const BYTE* p = reinterpret_cast<const BYTE*>(addr);
    char hex[128] = {};
    size_t pos = 0;
    for (size_t i = 0; i < count && pos + 4 < sizeof(hex); ++i) {
        pos += static_cast<size_t>(snprintf(hex + pos, sizeof(hex) - pos, "%02X ", p[i]));
    }
    Line("[FastDecompress] %s RVA=0x%08X: %s", label, static_cast<uint32_t>(addr - g_exe), hex);
}

// Scan TESV.exe for unique zlib inflate strings and their .text XREFs so we pinpoint inflate()'s exact RVA.
void ScanZlibSignature() {
    if (!g_exe || g_imageEnd <= g_exe) return;
    const size_t size = g_imageEnd - g_exe;
    const char* base = reinterpret_cast<const char*>(g_exe);
    const char* needles[] = {
        "inflate 1.2.",
        "incorrect header check",
        "unknown compression method",
        "need dictionary"
    };

    uintptr_t xrefTarget = 0;
    int found = 0;
    __try {
        for (const char* needle : needles) {
            const size_t nlen = strlen(needle);
            for (size_t i = 0; i + nlen + 4 < size; ++i) {
                if (memcmp(base + i, needle, nlen) == 0) {
                    char sample[48] = {};
                    size_t k = 0;
                    for (; k < sizeof(sample) - 1 && i + k < size; ++k) {
                        const unsigned char c = static_cast<unsigned char>(base[i + k]);
                        if (c < 0x20 || c > 0x7E) break;
                        sample[k] = static_cast<char>(c);
                    }
                    sample[k] = 0;
                    Line("[FastDecompress] Found zlib string at RVA=0x%08X: \"%s\"", static_cast<uint32_t>(i), sample);
                    if (xrefTarget == 0 && strcmp(needle, "incorrect header check") == 0) {
                        xrefTarget = g_exe + i;
                    }
                    ++found;
                    if (found >= 8) break;
                    i += nlen;
                }
            }
        }

        // Find up to 3 code references to "incorrect header check" (unique to zlib inflate())
        if (xrefTarget != 0) {
            const uint32_t va = static_cast<uint32_t>(xrefTarget);
            const BYTE* bytes = reinterpret_cast<const BYTE*>(g_exe);
            int refs = 0;
            const size_t textLimit = size > 0x00C50000 ? 0x00C50000 : size;
            for (size_t i = 0x1000; i + 4 < textLimit; ++i) {
                if (*reinterpret_cast<const uint32_t*>(bytes + i) == va) {
                    bool pad = false;
                    const uint32_t fnRva = FindPrologueBack(g_exe + i, &pad);
                    Line("[FastDecompress] XREF to \"incorrect header check\" at RVA=0x%08X -> candidate inflate() RVA=0x%08X (pad=%d)",
                         static_cast<uint32_t>(i), fnRva, pad ? 1 : 0);
                    if (fnRva != 0) {
                        LogBytesHex("candidate prologue", g_exe + fnRva, 16);
                    } else {
                        LogBytesHex("bytes before XREF", g_exe + i - 16, 24);
                    }
                    if (++refs >= 3) break;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Line("[FastDecompress] zlib signature scan stopped by guard exception");
    }

    if (found == 0) {
        Line("[FastDecompress] No embedded zlib banner found (check ZlibInflateRVA in INI)");
    }
}

struct ZStreamMinimal {
    const void* next_in;
    unsigned int avail_in;
    unsigned long total_in;
    void* next_out;
    unsigned int avail_out;
    unsigned long total_out;
};

using InflateFn = int(__cdecl*)(ZStreamMinimal*, int);
InflateFn g_origInflate = nullptr;
BYTE g_inflateTrampoline[16] = {};

int __cdecl HookInflate(ZStreamMinimal* strm, int flush) {
    if (strm && strm->next_in && strm->avail_in > 0) {
        PrefetchSource(strm->next_in, strm->avail_in);
    }
    const unsigned long beforeOut = strm ? strm->total_out : 0;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    const int rc = g_origInflate(strm, flush);
    QueryPerformanceCounter(&t1);
    InterlockedIncrement64(&g_fdZlibCalls);
    InterlockedAdd64(&g_fdZlibTicks, t1.QuadPart - t0.QuadPart);
    if (strm && strm->total_out >= beforeOut) {
        InterlockedAdd64(&g_fdZlibBytesOut, static_cast<LONG64>(strm->total_out - beforeOut));
    }
    return rc;
}

uintptr_t g_inflateResume = 0;

void __cdecl OnInflateLtcgHit(uintptr_t argEax, uintptr_t argEbx) {
    InterlockedIncrement64(&g_fdZlibCalls);
    // Best-effort safe prefetch of source stream if readable (never faults)
    __try {
        if (argEbx > 0x10000) {
            const auto* strm = reinterpret_cast<const ZStreamMinimal*>(argEbx);
            if (strm->next_in && strm->avail_in > 0 && strm->avail_in <= 0x04000000u) {
                PrefetchSource(strm->next_in, strm->avail_in);
                // Entry-only LTCG hook: tracks compressed input bytes (avail_in); exit timing unavailable here.
                InterlockedAdd64(&g_fdZlibBytesOut, static_cast<LONG64>(strm->avail_in));
            }
        }
        (void)argEax;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Register-preserving naked detour for verified TESV.exe 1.9.32.0 inflate() LTCG prologue:
//   55             push ebp
//   56             push esi
//   8B 73 1C       mov esi, [ebx+0x1C]
// Preserves ALL general-purpose registers and EFLAGS verbatim.
__declspec(naked) void HookInflateLtcg() {
    __asm {
        pushfd
        pushad
        push ebx
        push eax
        call OnInflateLtcgHit
        add esp, 8
        popad
        popfd
        push ebp
        push esi
        mov esi, [ebx+0x1C]
        jmp dword ptr [g_inflateResume]
    }
}

bool InstallLtcgInflateHook(uintptr_t target) {
    const BYTE* p = reinterpret_cast<const BYTE*>(target);
    // Strictly verify exact bytes 55 56 8B 73 1C before patching
    if (!(p[0] == 0x55 && p[1] == 0x56 && p[2] == 0x8B && p[3] == 0x73 && p[4] == 0x1C)) {
        return false;
    }
    g_inflateResume = target + 5;
    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(target), 5, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    BYTE* dst = reinterpret_cast<BYTE*>(target);
    dst[0] = 0xE9;
    *reinterpret_cast<int32_t*>(dst + 1) =
        static_cast<int32_t>(reinterpret_cast<uintptr_t>(&HookInflateLtcg) - (target + 5));
    VirtualProtect(reinterpret_cast<void*>(target), 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), dst, 5);
    return true;
}

bool InstallTrampoline5(uintptr_t target, void* detour, BYTE outTramp[16], uintptr_t* outOrig) {
    const BYTE* p = reinterpret_cast<const BYTE*>(target);
    size_t copyLen = 0;
    if (p[0] == 0x55 && p[1] == 0x8B && p[2] == 0xEC) {
        if (p[3] == 0x83 && p[4] == 0xEC) copyLen = 6;
        else if (p[3] == 0x81 && p[4] == 0xEC) copyLen = 9;
        else if (p[3] == 0x56 && p[4] == 0x57) copyLen = 5;
        else if (p[3] == 0x53 && p[4] == 0x56) copyLen = 5;
    } else if (p[0] == 0x8B && p[1] == 0xFF && p[2] == 0x55 && p[3] == 0x8B && p[4] == 0xEC) {
        copyLen = 5;
    }
    if (copyLen == 0 || copyLen > 10) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(outTramp, 16, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    memcpy(outTramp, p, copyLen);
    outTramp[copyLen] = 0xE9;
    *reinterpret_cast<int32_t*>(outTramp + copyLen + 1) =
        static_cast<int32_t>((target + copyLen) - (reinterpret_cast<uintptr_t>(outTramp) + copyLen + 5));
    FlushInstructionCache(GetCurrentProcess(), outTramp, 16);

    if (!VirtualProtect(reinterpret_cast<void*>(target), copyLen, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    BYTE* dst = reinterpret_cast<BYTE*>(target);
    dst[0] = 0xE9;
    *reinterpret_cast<int32_t*>(dst + 1) =
        static_cast<int32_t>(reinterpret_cast<uintptr_t>(detour) - (target + 5));
    for (size_t i = 5; i < copyLen; ++i) dst[i] = 0x90;
    VirtualProtect(reinterpret_cast<void*>(target), copyLen, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), dst, copyLen);

    *outOrig = reinterpret_cast<uintptr_t>(outTramp);
    return true;
}

}  // namespace

void InstallFastDecompress() {
    g_fastDecompressOn = Ini("FastDecompress", 1) != 0;
    if (!g_fastDecompressOn) {
        Line("[FastDecompress] disabled in INI");
        return;
    }

    ScanZlibSignature();

    char ini[MAX_PATH] = {};
    snprintf(ini, sizeof ini, "%sXarxes.ini", g_dir);
    const uint32_t inflateRva = ReadRvaIni(ini, "ZlibInflateRVA");
    if (inflateRva != 0) {
        if (InstallLtcgInflateHook(g_exe + inflateRva)) {
            g_fdHooksInstalled = true;
            Line("[FastDecompress] zlib inflate LTCG hooked at RVA=0x%08X (register-safe L1 prefetch + bytesIn counter active; entry-only)", inflateRva);
        } else {
            uintptr_t orig = 0;
            if (InstallTrampoline5(g_exe + inflateRva, reinterpret_cast<void*>(&HookInflate), g_inflateTrampoline, &orig)) {
                g_origInflate = reinterpret_cast<InflateFn>(orig);
                g_fdHooksInstalled = true;
                Line("[FastDecompress] zlib inflate hooked at RVA=0x%08X (L1 prefetch + timing active)", inflateRva);
            } else {
                Line("[FastDecompress] ZlibInflateRVA=0x%08X prologue not safe to trampoline, left untouched", inflateRva);
            }
        }
    } else {
        Line("[FastDecompress] Discovery mode ready (set ZlibInflateRVA= in INI to enable prefetch/libdeflate hook)");
    }
}

}  // namespace ws
