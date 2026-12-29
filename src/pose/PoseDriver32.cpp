#include "PoseDriver32.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

#if defined(RUNTIME)
#define POSE_LOG(fmt, ...) _MESSAGE(fmt, ##__VA_ARGS__)
#else
#include <cstdio>
#define POSE_LOG(fmt, ...) std::printf(fmt "\n", ##__VA_ARGS__)
#endif

namespace SkyDodgeLE::Pose {

    namespace {

#if defined(_WIN32)
        // Minimal 32-bit MSVC RTTI layout (TESV.exe is Win32 x86).
        struct RttiTypeDescriptor32 {
            std::uint32_t pVFTable;
            std::uint32_t spare;
            char          name[1];
        };

        struct RttiCompleteObjectLocator32 {
            std::uint32_t signature;        // 0 for 32-bit MSVC
            std::uint32_t offset;           // 0 for primary vtable
            std::uint32_t cdOffset;
            std::uint32_t pTypeDescriptor;  // VA in x86
            std::uint32_t pClassDescriptor;
        };

        bool GetModuleSection(
            std::uintptr_t       base,
            const char*          secName,
            std::uintptr_t&      outStart,
            std::size_t&         outSize)
        {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
            if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) return false;

            const auto* sec = IMAGE_FIRST_SECTION(nt);
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
                char nameBuf[9]{};
                std::memcpy(nameBuf, sec->Name, 8);
                if (std::strcmp(nameBuf, secName) == 0) {
                    outStart = base + sec->VirtualAddress;
                    outSize  = sec->Misc.VirtualSize;
                    return true;
                }
            }
            return false;
        }

        struct RttiHit32 {
            std::string   name;
            std::uint32_t offset;
            std::uint32_t vtbl;
        };

        struct RawRttiHit32 {
            char          name[161];
            std::uint32_t offset;
            std::uint32_t vtbl;
        };

        // Pure POD helper (no C++ objects with destructors -> MSVC C2712-safe with __try).
        bool ContainsLowerAsciiRaw(const char* haystack, const char* needleLower) {
            if (!haystack || !needleLower || !*needleLower) return false;
            for (const char* h = haystack; *h; ++h) {
                const char* p = h;
                const char* q = needleLower;
                while (*p && *q) {
                    const char ch = (*p >= 'A' && *p <= 'Z') ? static_cast<char>(*p - 'A' + 'a') : *p;
                    if (ch != *q) break;
                    ++p;
                    ++q;
                }
                if (!*q) return true;
            }
            return false;
        }

        std::size_t RawScanRttiSubstring(
            std::uintptr_t dataStart,
            std::size_t    dataSize,
            std::uintptr_t rdataStart,
            std::size_t    rdataSize,
            const char*    needleLower,
            RawRttiHit32*  outHits,
            std::size_t    maxHits)
        {
            std::size_t count = 0;
            __try {
                const auto* dataPtr = reinterpret_cast<const char*>(dataStart);
                const auto* rdataU32 = reinterpret_cast<const std::uint32_t*>(rdataStart);
                const std::size_t rdataCount = rdataSize / sizeof(std::uint32_t);

                for (std::size_t i = 8; i + 8 < dataSize && count < maxHits; ++i) {
                    if (dataPtr[i] != '.' || dataPtr[i + 1] != '?' || dataPtr[i + 2] != 'A') continue;
                    const char kind = dataPtr[i + 3];
                    if (kind != 'V' && kind != 'U') continue;

                    char nameBuf[161]{};
                    std::size_t len = 0;
                    while (len < 160 && (i + len) < dataSize && dataPtr[i + len] != '\0') {
                        nameBuf[len] = dataPtr[i + len];
                        ++len;
                    }
                    if (len < 6 || (i + len) >= dataSize || dataPtr[i + len] != '\0') continue;
                    if (!ContainsLowerAsciiRaw(nameBuf, needleLower)) continue;

                    const std::uint32_t typeDescVA = static_cast<std::uint32_t>(dataStart + i - 8);
                    for (std::size_t j = 0; j + 5 <= rdataCount && count < maxHits; ++j) {
                        if (rdataU32[j] != 0 || rdataU32[j + 3] != typeDescVA) continue;
                        const std::uint32_t colOffset = rdataU32[j + 1];
                        const std::uint32_t colVA = static_cast<std::uint32_t>(rdataStart + j * sizeof(std::uint32_t));
                        for (std::size_t k = 0; k + 2 <= rdataCount; ++k) {
                            if (rdataU32[k] == colVA) {
                                RawRttiHit32& dst = outHits[count++];
                                std::memcpy(dst.name, nameBuf, sizeof(dst.name));
                                dst.offset = colOffset;
                                dst.vtbl   = static_cast<std::uint32_t>(rdataStart + (k + 1) * sizeof(std::uint32_t));
                                break;
                            }
                        }
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return count;
            }
            return count;
        }

        // Dumps every ret imm16 / ret+int3 site found in a function body (pure POD, C2712-safe).
        struct RetHit32 { int offset; int bytes; };
        int SafeCollectRets(std::uint32_t fn, int maxBytes, RetHit32* outHits, int maxHits) {
            int count = 0;
            __try {
                const auto* code = reinterpret_cast<const std::uint8_t*>(fn);
                for (int i = 0; i + 3 <= maxBytes && count < maxHits; ++i) {
                    if (code[i] == 0xC2 && code[i + 2] == 0x00 && (code[i + 1] % 4 == 0) && code[i + 1] <= 0x20) {
                        if (code[i + 3] == 0xCC || code[i + 3] == 0x90) {
                            outHits[count++] = { i, static_cast<int>(code[i + 1]) };
                        }
                    } else if (code[i] == 0xC3 && code[i + 1] == 0xCC) {
                        outHits[count++] = { i, 0 };
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return count;
            }
            return count;
        }

        // Scans up to maxBytes of a Win32 __thiscall function for ret imm16 (C2 xx 00) or ret (C3)
        // to determine exact stack argument bytes without risking a mismatched hook.
        int SafeScanRetImm16(std::uint32_t fn, int maxBytes = 1024) {
            __try {
                const auto* code = reinterpret_cast<const std::uint8_t*>(fn);
                for (int i = 0; i + 3 <= maxBytes; ++i) {
                    if (code[i] == 0xC2 && code[i + 2] == 0x00 && (code[i + 1] % 4 == 0) && code[i + 1] <= 0x20) {
                        // Prefer ret followed by int3 padding (0xCC) or function boundary.
                        if (i + 3 >= maxBytes || code[i + 3] == 0xCC || code[i + 3] == 0x90) {
                            return static_cast<int>(code[i + 1]);
                        }
                    }
                    if (code[i] == 0xC3 && i + 1 < maxBytes && code[i + 1] == 0xCC) {
                        return 0;
                    }
                }
                return -1;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return -2;
            }
        }

        // Verified hkbBehaviorGraph::generate in TESV.exe 1.9.32.0 (from x32dbg):
        //   00BC8340: 55             push ebp
        //   00BC8341: 8B EC          mov  ebp, esp
        //   00BC8343: 83 E4 F0       and  esp, FFFFFFF0
        //   00BC8346: A1 74 86 BB 01 mov  eax, [01BB8674]
        //   ...
        //   00BC85B1: C2 14 00       ret  0x14  (5 x 4-byte stack args + ecx)
        constexpr std::uint32_t kHkbBehaviorGraphGenerateVA = 0x00BC8340u;
        constexpr std::size_t   kHkbGenStealLen = 6u; // 55 8B EC 83 E4 F0 (no rel operands)

        using HkbGenerateFn = void (__thiscall *)(
            void*         self,      // ecx = hkbBehaviorGraph*
            void*         context,   // [ebp+0x08]
            void*         genCtx,    // [ebp+0x0C]
            std::uint32_t flag,      // [ebp+0x10] (uint8_t promoted to stack slot)
            float         deltaTime, // [ebp+0x14]
            void*         output     // [ebp+0x18] = hkbGeneratorOutput*
        );

        static HkbGenerateFn g_origHkbGenerate = nullptr;
        static std::uint8_t* g_trampoline      = nullptr;
        static volatile long g_outLogCount     = 0;
        static volatile long g_dodgeLogCount   = 0;
        static volatile long g_gctxLogCount    = 0;
        static volatile long g_dtLogCount      = 0;
        static volatile long g_totalGenCalls   = 0;
        static volatile long g_trackProbeLogs  = 0;
        static volatile long g_poseApplyLogs   = 0;
        static LARGE_INTEGER g_qpcFreq{};
        static LARGE_INTEGER g_lastApplyQpc{};

        // Havok 2010.2 (32-bit Win32) hkbGeneratorOutput layout confirmed in TESV.exe 1.9.32.0:
        //   genCtx (+0x00) = m_tracks (Tracks*)
        //   m_tracks (+0x00) = int32 m_capacity, (+0x04) = int32 m_numTracks
        //   m_tracks (+0x10 + i*0x10) = TrackHeader[i] (16 bytes each)
        struct HkbTrackHeader32 {
            std::int16_t m_capacity;
            std::int16_t m_numData;
            std::int16_t m_dataOffset;
            std::int16_t m_elementSizeBytes;
            float        m_onFraction;
            std::uint8_t m_flags;
            std::uint8_t m_pad[3];
        };
        static_assert(sizeof(HkbTrackHeader32) == 16, "HkbTrackHeader32 must be 16 bytes");

        struct HkQsTransform32 {
            float pos[4];
            float rot[4];
            float scale[4];
        };
        static_assert(sizeof(HkQsTransform32) == 48, "HkQsTransform32 must be 48 bytes");

        static float ComputeRealFrameDt() {
            if (g_qpcFreq.QuadPart == 0) {
                QueryPerformanceFrequency(&g_qpcFreq);
                QueryPerformanceCounter(&g_lastApplyQpc);
                return 1.0f / 60.0f;
            }
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const double sec = static_cast<double>(now.QuadPart - g_lastApplyQpc.QuadPart)
                             / static_cast<double>(g_qpcFreq.QuadPart);
            g_lastApplyQpc = now;
            if (sec < 0.0005) return 0.0005f;
            if (sec > 0.05)   return 0.05f;
            return static_cast<float>(sec);
        }

        // Pure POD SEH reader for m_tracks + TrackHeader[0] (C2712-safe).
        struct TrackProbe32 {
            void*            tracksPtr;
            std::int32_t     capacity;
            std::int32_t     numTracks;
            HkbTrackHeader32 h0;
            std::uint32_t    raw[12];
            bool             valid;
        };

        bool SafeProbeGeneratorOutput(void* genCtx, TrackProbe32& out) {
            std::memset(&out, 0, sizeof(out));
            if (!genCtx) return false;
            __try {
                void* tracks = *reinterpret_cast<void**>(genCtx);
                if (!tracks) return false;
                const auto* u = reinterpret_cast<const std::uint32_t*>(tracks);
                for (int i = 0; i < 12; ++i) out.raw[i] = u[i];
                out.tracksPtr = tracks;
                out.capacity  = static_cast<std::int32_t>(u[0]);
                out.numTracks = static_cast<std::int32_t>(u[1]);
                std::memcpy(&out.h0, reinterpret_cast<const std::uint8_t*>(tracks) + 0x10, sizeof(out.h0));
                out.valid = true;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // Pure POD pose read/write with quaternion sanity verification (C2712-safe).
        bool SafeReadPoseFromTracks(const TrackProbe32& tp, BoneTransform32* outBuf, std::size_t maxBones, std::size_t& outCount) {
            outCount = 0;
            if (!tp.valid || !tp.tracksPtr) return false;
            if (tp.numTracks < 1 || tp.numTracks > 128) return false;
            if (tp.h0.m_elementSizeBytes != static_cast<std::int16_t>(sizeof(HkQsTransform32))) return false;
            if (tp.h0.m_numData < 10 || tp.h0.m_numData > 256) return false;
            if (tp.h0.m_dataOffset <= 0) return false;

            const std::size_t count = (static_cast<std::size_t>(tp.h0.m_numData) < maxBones)
                                    ? static_cast<std::size_t>(tp.h0.m_numData)
                                    : maxBones;
            __try {
                const auto* base = reinterpret_cast<const std::uint8_t*>(tp.tracksPtr);
                const auto* qt = reinterpret_cast<const HkQsTransform32*>(base + tp.h0.m_dataOffset);
                // Verify bone 0 and bone 1 quaternions are unit-length finite floats before trusting pointer.
                for (int check = 0; check < 2; ++check) {
                    const float qx = qt[check].rot[0], qy = qt[check].rot[1], qz = qt[check].rot[2], qw = qt[check].rot[3];
                    const float len2 = qx*qx + qy*qy + qz*qz + qw*qw;
                    if (!(len2 > 0.5f && len2 < 1.5f)) return false;
                }
                for (std::size_t i = 0; i < count; ++i) {
                    outBuf[i].pos[0]   = qt[i].pos[0];
                    outBuf[i].pos[1]   = qt[i].pos[1];
                    outBuf[i].pos[2]   = qt[i].pos[2];
                    outBuf[i].rot[0]   = qt[i].rot[0];
                    outBuf[i].rot[1]   = qt[i].rot[1];
                    outBuf[i].rot[2]   = qt[i].rot[2];
                    outBuf[i].rot[3]   = qt[i].rot[3];
                    outBuf[i].scale[0] = qt[i].scale[0];
                    outBuf[i].scale[1] = qt[i].scale[1];
                    outBuf[i].scale[2] = qt[i].scale[2];
                }
                outCount = count;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool SafeWritePoseToTracks(const TrackProbe32& tp, const BoneTransform32* inBuf, std::size_t count) {
            if (!tp.valid || !tp.tracksPtr || count == 0) return false;
            __try {
                auto* base = reinterpret_cast<std::uint8_t*>(tp.tracksPtr);
                auto* qt = reinterpret_cast<HkQsTransform32*>(base + tp.h0.m_dataOffset);
                for (std::size_t i = 0; i < count; ++i) {
                    qt[i].pos[0]   = inBuf[i].pos[0];
                    qt[i].pos[1]   = inBuf[i].pos[1];
                    qt[i].pos[2]   = inBuf[i].pos[2];
                    qt[i].rot[0]   = inBuf[i].rot[0];
                    qt[i].rot[1]   = inBuf[i].rot[1];
                    qt[i].rot[2]   = inBuf[i].rot[2];
                    qt[i].rot[3]   = inBuf[i].rot[3];
                    qt[i].scale[0] = inBuf[i].scale[0];
                    qt[i].scale[1] = inBuf[i].scale[1];
                    qt[i].scale[2] = inBuf[i].scale[2];
                }
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool SafeReadDwords(const void* ptr, std::uint32_t* out, int count) {
            if (!ptr || !out || count <= 0) return false;
            __try {
                const auto* u = reinterpret_cast<const std::uint32_t*>(ptr);
                for (int i = 0; i < count; ++i) out[i] = u[i];
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool SafeReadBytesAt(std::uint32_t addr, std::uint8_t* out, int n) {
            __try {
                const auto* p = reinterpret_cast<const std::uint8_t*>(addr);
                for (int i = 0; i < n; ++i) out[i] = p[i];
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool InstallInlineHook6(std::uint32_t targetVA, const std::uint8_t* expect, std::size_t expectLen, void* hookFn, void** outOrig) {
            if (!expect || expectLen < kHkbGenStealLen || !hookFn || !outOrig) return false;
            std::uint8_t have[16]{};
            if (expectLen > sizeof(have)) return false;
            if (!SafeReadBytesAt(targetVA, have, static_cast<int>(expectLen))) return false;
            if (std::memcmp(have, expect, expectLen) != 0) return false;

            std::uint8_t* tramp = static_cast<std::uint8_t*>(
                VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            if (!tramp) return false;

            std::memcpy(tramp, have, kHkbGenStealLen);
            tramp[kHkbGenStealLen] = 0xE9; // JMP rel32 back to targetVA + 6
            const std::int32_t relBack = static_cast<std::int32_t>(
                (targetVA + kHkbGenStealLen) - (reinterpret_cast<std::uintptr_t>(tramp) + kHkbGenStealLen + 5u));
            std::memcpy(tramp + kHkbGenStealLen + 1u, &relBack, sizeof(relBack));
            FlushInstructionCache(GetCurrentProcess(), tramp, 32);

            DWORD oldProt = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(targetVA), kHkbGenStealLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
                VirtualFree(tramp, 0, MEM_RELEASE);
                return false;
            }
            auto* site = reinterpret_cast<std::uint8_t*>(targetVA);
            site[0] = 0xE9; // JMP rel32 to hookFn
            const std::int32_t relHook = static_cast<std::int32_t>(
                reinterpret_cast<std::uintptr_t>(hookFn) - (targetVA + 5u));
            std::memcpy(site + 1, &relHook, sizeof(relHook));
            site[5] = 0x90; // NOP pad
            VirtualProtect(reinterpret_cast<void*>(targetVA), kHkbGenStealLen, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), site, kHkbGenStealLen);

            g_trampoline = tramp;
            *outOrig = tramp;
            return true;
        }

        void __fastcall HookHkbBehaviorGraphGenerate(
            void*         self,
            void*         /*edx*/,
            void*         context,
            void*         genCtx,
            std::uint32_t flag,
            float         deltaTime,
            void*         output)
        {
            if (g_origHkbGenerate) {
                g_origHkbGenerate(self, context, genCtx, flag, deltaTime, output);
            }

            const long total = InterlockedIncrement(&g_totalGenCalls);

            // Live pose probe & write inside hkbBehaviorGraph::generate (confirmed 64,972 calls/session).
            if (genCtx != nullptr && PoseDriver32::Get().IsActorPlaying(0x14u)) {
                TrackProbe32 tp{};
                const bool probed = SafeProbeGeneratorOutput(genCtx, tp);
                if (probed && g_trackProbeLogs < 6) {
                    const long pi = InterlockedIncrement(&g_trackProbeLogs);
                    if (pi <= 6) {
                        POSE_LOG("SkyDodgeLE [Pose]: tracks#%ld ptr=%p cap=%d nTrk=%d h0(cap=%d nData=%d off=%d elem=%d on=%.2f fl=%02X)",
                            pi, tp.tracksPtr, tp.capacity, tp.numTracks,
                            tp.h0.m_capacity, tp.h0.m_numData, tp.h0.m_dataOffset,
                            tp.h0.m_elementSizeBytes, tp.h0.m_onFraction, tp.h0.m_flags);
                        POSE_LOG("SkyDodgeLE [Pose]: tracks#%ld raw[0..7]=%08X %08X %08X %08X | %08X %08X %08X %08X",
                            pi, tp.raw[0], tp.raw[1], tp.raw[2], tp.raw[3],
                            tp.raw[4], tp.raw[5], tp.raw[6], tp.raw[7]);
                    }
                }
                if (probed) {
                    BoneTransform32 localPose[256]{};
                    std::size_t nBones = 0;
                    if (SafeReadPoseFromTracks(tp, localPose, 256, nBones)) {
                        std::uint8_t skipMask[256]{};
                        skipMask[0] = 1; // keep NPC Root safe while testing pose write
                        const float stepDt = ComputeRealFrameDt();
                        if (PoseDriver32::Get().ApplyToPoseBuffer(0x14u, localPose, nBones, stepDt, skipMask)) {
                            const bool wrote = SafeWritePoseToTracks(tp, localPose, nBones);
                            if (g_poseApplyLogs < 8) {
                                const long ai = InterlockedIncrement(&g_poseApplyLogs);
                                if (ai <= 8) {
                                    POSE_LOG("SkyDodgeLE [Pose]: APPLY#%ld wrote=%d nBones=%u dt=%.4f self=%p",
                                        ai, wrote ? 1 : 0, static_cast<unsigned>(nBones), stepDt, self);
                                }
                            }
                        }
                    }
                }
            }
            const char* tag = nullptr;
            long tagIdx = 0;

            if (output != nullptr && g_outLogCount < 4) {
                tagIdx = InterlockedIncrement(&g_outLogCount);
                if (tagIdx <= 4) tag = "out";
            } else if (PoseDriver32::Get().IsActorPlaying(0x14u) && g_dodgeLogCount < 6) {
                tagIdx = InterlockedIncrement(&g_dodgeLogCount);
                if (tagIdx <= 6) tag = "dodge";
            } else if (deltaTime > 0.0001f && g_dtLogCount < 4) {
                tagIdx = InterlockedIncrement(&g_dtLogCount);
                if (tagIdx <= 4) tag = "dt";
            } else if (total == 50 || total == 200 || total == 1000) {
                tagIdx = total;
                tag = "tick";
            } else if (genCtx != nullptr && g_gctxLogCount < 2) {
                tagIdx = InterlockedIncrement(&g_gctxLogCount);
                if (tagIdx <= 2) tag = "gctx";
            }

            if (tag) {
                std::uint32_t gD[12]{};
                std::uint32_t outD[12]{};
                std::uint32_t ctxD[8]{};
                const bool okG   = SafeReadDwords(genCtx, gD, 12);
                const bool okOut = SafeReadDwords(output, outD, 12);
                const bool okCtx = SafeReadDwords(context, ctxD, 8);
                POSE_LOG("SkyDodgeLE [Pose]: gen[%s#%ld total=%ld] self=%p ctx=%p(ok=%d) genCtx=%p(ok=%d) flag=%u dt=%.4f out=%p(ok=%d)",
                    tag, tagIdx, total, self, context, okCtx ? 1 : 0, genCtx, okG ? 1 : 0,
                    static_cast<unsigned>(flag & 0xFFu), deltaTime, output, okOut ? 1 : 0);
                if (okG) {
                    POSE_LOG("SkyDodgeLE [Pose]: gen[%s#%ld] gCtx[0..7]=%08X %08X %08X %08X | %08X %08X %08X %08X",
                        tag, tagIdx, gD[0], gD[1], gD[2], gD[3], gD[4], gD[5], gD[6], gD[7]);
                }
                if (okOut) {
                    POSE_LOG("SkyDodgeLE [Pose]: gen[%s#%ld] out[0..7]=%08X %08X %08X %08X | %08X %08X %08X %08X",
                        tag, tagIdx, outD[0], outD[1], outD[2], outD[3], outD[4], outD[5], outD[6], outD[7]);
                }
                if (okCtx) {
                    POSE_LOG("SkyDodgeLE [Pose]: gen[%s#%ld] ctx[0..5]=%08X %08X %08X %08X %08X %08X",
                        tag, tagIdx, ctxD[0], ctxD[1], ctxD[2], ctxD[3], ctxD[4], ctxD[5]);
                }
            }
        }

        bool InstallVtblSlot(std::uint32_t vtbl, int slot, std::uint32_t expectFn, void* hookFn, void** outOrig) {
            std::uint32_t fn = 0;
            __try {
                fn = *reinterpret_cast<const std::uint32_t*>(vtbl + slot * 4);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
            if (fn != expectFn) return false;
            const std::uint32_t addr = vtbl + slot * 4;
            DWORD oldProt = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(addr), sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
            *outOrig = *reinterpret_cast<void**>(addr);
            *reinterpret_cast<void**>(addr) = hookFn;
            VirtualProtect(reinterpret_cast<void*>(addr), sizeof(void*), oldProt, &oldProt);
            return *outOrig != nullptr;
        }

        bool SafeReadVtblEntry(std::uint32_t vtbl, int idx, std::uint32_t& outFn, std::uint8_t outProlog[8]) {
            __try {
                const auto* vt = reinterpret_cast<const std::uint32_t*>(vtbl);
                const std::uint32_t fn = vt[idx];
                outFn = fn;
                if (fn >= 0x00400000u && fn < 0x01000000u) {
                    const auto* code = reinterpret_cast<const std::uint8_t*>(fn);
                    for (int i = 0; i < 8; ++i) outProlog[i] = code[i];
                    return true;
                }
                for (int i = 0; i < 8; ++i) outProlog[i] = 0;
                return false;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                outFn = 0;
                for (int i = 0; i < 8; ++i) outProlog[i] = 0;
                return false;
            }
        }

        // Pure POD helper (no C++ objects with destructors -> MSVC C2712-safe with __try).
        bool SafeReadVtbl8(std::uint32_t vtbl, std::uint32_t out[8]) {
            __try {
                const auto* vt = reinterpret_cast<const std::uint32_t*>(vtbl);
                for (int i = 0; i < 8; ++i) out[i] = vt[i];
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        void FindVTablesByRttiSubstring(
            const char*             needleLower,
            std::vector<RttiHit32>& outHits,
            std::size_t             maxHits = 8)
        {
            const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(GetModuleHandleA(nullptr));
            if (!base || !needleLower || !*needleLower || maxHits == 0) return;

            std::uintptr_t dataStart = 0, rdataStart = 0;
            std::size_t    dataSize  = 0, rdataSize  = 0;
            if (!GetModuleSection(base, ".data", dataStart, dataSize)) return;
            if (!GetModuleSection(base, ".rdata", rdataStart, rdataSize)) return;

            RawRttiHit32 rawBuf[16]{};
            const std::size_t cap = (maxHits < 16) ? maxHits : 16;
            const std::size_t found = RawScanRttiSubstring(
                dataStart, dataSize, rdataStart, rdataSize, needleLower, rawBuf, cap);
            for (std::size_t i = 0; i < found; ++i) {
                outHits.push_back({ std::string(rawBuf[i].name), rawBuf[i].offset, rawBuf[i].vtbl });
            }
        }

        std::uint32_t FindPrimaryVTableByRtti(const char* mangledName) {
            const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(GetModuleHandleA(nullptr));
            if (!base || !mangledName) return 0;

            const std::size_t nameLen = std::strlen(mangledName) + 1; // include '\0'

            std::uintptr_t dataStart = 0, rdataStart = 0;
            std::size_t    dataSize  = 0, rdataSize  = 0;
            if (!GetModuleSection(base, ".data", dataStart, dataSize)) return 0;
            if (!GetModuleSection(base, ".rdata", rdataStart, rdataSize)) return 0;

            __try {
                std::uint32_t typeDescVA = 0;
                const auto* dataPtr = reinterpret_cast<const std::uint8_t*>(dataStart);
                if (dataSize > nameLen + 8) {
                    for (std::size_t i = 8; i + nameLen <= dataSize; ++i) {
                        if (std::memcmp(dataPtr + i, mangledName, nameLen) == 0) {
                            typeDescVA = static_cast<std::uint32_t>(dataStart + i - 8);
                            break;
                        }
                    }
                }
                if (!typeDescVA) return 0;

                std::uint32_t colVA = 0;
                const auto* rdataU32 = reinterpret_cast<const std::uint32_t*>(rdataStart);
                const std::size_t rdataCount = rdataSize / sizeof(std::uint32_t);
                for (std::size_t i = 0; i + 5 <= rdataCount; ++i) {
                    if (rdataU32[i] == 0 && rdataU32[i + 1] == 0 && rdataU32[i + 3] == typeDescVA) {
                        colVA = static_cast<std::uint32_t>(rdataStart + i * sizeof(std::uint32_t));
                        break;
                    }
                }
                if (!colVA) return 0;

                for (std::size_t i = 0; i + 2 <= rdataCount; ++i) {
                    if (rdataU32[i] == colVA) {
                        return static_cast<std::uint32_t>(rdataStart + (i + 1) * sizeof(std::uint32_t));
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
            return 0;
        }
#endif

    } // namespace

    PoseDriver32& PoseDriver32::Get() {
        static PoseDriver32 instance;
        return instance;
    }

    std::size_t PoseDriver32::LoadClips(const char* dirPath) {
        std::size_t failed = 0;
        std::string log;
        std::size_t loaded = m_bank.LoadDirectory(dirPath, &failed, &log);
        POSE_LOG("SkyDodgeLE [Pose]: LoadClips '%s' -> loaded=%u failed=%u",
            dirPath ? dirPath : "(null)",
            static_cast<unsigned>(loaded),
            static_cast<unsigned>(failed));
        if (!log.empty()) {
            POSE_LOG("SkyDodgeLE [Pose]: %s", log.c_str());
        }
        // Optional TUDM / (DMC) pack folder (zero Nemesis):
        // drop roll_forward.hkx..roll_forwardleft.hkx (or sidestep_*.hkx) in Data\meshes\skydodge\tudm
        if (dirPath && std::strstr(dirPath, "simpledodge") != nullptr) {
            // 1) Optional dedicated folder: Data\meshes\skydodge\tudm
            std::size_t tFail = 0;
            std::string tLog;
            const std::size_t tLoaded = m_bank.LoadDirectory("Data\\meshes\\skydodge\\tudm", &tFail, &tLog);
            if (tLoaded > 0 || tFail > 0) {
                POSE_LOG("SkyDodgeLE [Pose]: LoadClips 'Data\\meshes\\skydodge\\tudm' -> loaded=%u failed=%u",
                    static_cast<unsigned>(tLoaded),
                    static_cast<unsigned>(tFail));
                if (!tLog.empty()) POSE_LOG("SkyDodgeLE [Pose]: %s", tLog.c_str());
            }
            loaded += tLoaded;

            // 2) Zero-copy auto-detection directly from Data\meshes\actors\character\animations
            //    Works when TUDM / DMC is installed in MO2 with ESP disabled and WITHOUT Nemesis.
            static const char* kTudmStems[16] = {
                "roll_forward", "roll_forwardright", "roll_right", "roll_backwardright",
                "roll_backward", "roll_backwardleft", "roll_left", "roll_forwardleft",
                "sidestep_forward", "sidestep_forwardright", "sidestep_right", "sidestep_backwardright",
                "sidestep_backward", "sidestep_backwardleft", "sidestep_left", "sidestep_forwardleft"
            };
            std::size_t vLoaded = 0;
            std::size_t vFailed = 0;
            for (const char* stem : kTudmStems) {
                if (m_bank.FindClip(stem)) continue; // keep explicit skydodge\tudm override
                const std::string full = std::string("Data\\meshes\\actors\\character\\animations\\") + stem + ".hkx";
                std::string err;
                if (m_bank.LoadClipFromHkx(stem, full.c_str(), err)) {
                    ++vLoaded;
                } else if (err.find("failed to read file") == std::string::npos) {
                    ++vFailed;
                    POSE_LOG("SkyDodgeLE [Pose]: TUDM FAIL '%s': %s", stem, err.c_str());
                }
            }
            if (vLoaded > 0 || vFailed > 0) {
                POSE_LOG("SkyDodgeLE [Pose]: AutoDetect TUDM/DMC 'Data\\meshes\\actors\\character\\animations' -> loaded=%u failed=%u",
                    static_cast<unsigned>(vLoaded),
                    static_cast<unsigned>(vFailed));
            }
            loaded += vLoaded;
        }
        return loaded;
    }

    bool PoseDriver32::StartDodge(std::uint32_t formID, const PosePlayParams32& params) {
        if (formID == 0) return false;
        const ClipData32* clip = m_bank.FindDodgeClip(params.isRoll, params.dir8);
        if (!clip || clip->numFrames == 0 || clip->duration <= 1e-4f) {
            return false;
        }

        std::lock_guard<std::mutex> lock(m_lock);
        PoseSlot32 slot;
        slot.formID        = formID;
        slot.clip          = clip;
        slot.params        = params;
        slot.params.speedScale      = std::max(0.1f, params.speedScale);
        slot.params.blendInSec      = std::max(0.0f, params.blendInSec);
        slot.params.blendOutSec     = std::max(0.0f, params.blendOutSec);
        slot.active        = true;
        slot.fadingOut     = false;
        slot.timeSec       = 0.0f;
        slot.motionTimeSec = 0.0f;
        slot.blendTimeSec  = 0.0f;
        slot.fadeOutTimeSec = 0.0f;
        slot.currentWeight = (slot.params.blendInSec <= 1e-4f) ? 1.0f : 0.0f;
        m_slots[formID] = slot;
#if defined(_WIN32)
        POSE_LOG("SkyDodgeLE [Pose]: StartDodge form=%08X dir=%d isRoll=%d clip='%s' genCallsSoFar=%ld",
            formID, params.dir8, params.isRoll ? 1 : 0, clip->id.c_str(), g_totalGenCalls);
#endif
        return true;
    }

    void PoseDriver32::StopDodge(std::uint32_t formID, float fadeOutSec) {
        std::lock_guard<std::mutex> lock(m_lock);
        auto it = m_slots.find(formID);
        if (it == m_slots.end() || !it->second.active) return;
        it->second.fadingOut = true;
        it->second.fadeOutTimeSec = 0.0f;
        it->second.params.blendOutSec = std::max(0.0f, fadeOutSec);
        if (it->second.params.blendOutSec <= 1e-4f) {
            it->second.active = false;
            it->second.currentWeight = 0.0f;
        }
    }

    void PoseDriver32::ClearActor(std::uint32_t formID) {
        std::lock_guard<std::mutex> lock(m_lock);
        m_slots.erase(formID);
    }

    void PoseDriver32::ClearAll() {
        std::lock_guard<std::mutex> lock(m_lock);
        m_slots.clear();
    }

    bool PoseDriver32::IsActorPlaying(std::uint32_t formID) const {
        std::lock_guard<std::mutex> lock(m_lock);
        const auto it = m_slots.find(formID);
        return it != m_slots.end() && it->second.active;
    }

    bool PoseDriver32::GetSlotStatus(
        std::uint32_t formID,
        float&        outTime,
        float&        outDuration,
        float&        outWeight,
        bool&         outFadingOut) const
    {
        std::lock_guard<std::mutex> lock(m_lock);
        const auto it = m_slots.find(formID);
        if (it == m_slots.end() || !it->second.active || !it->second.clip) return false;
        outTime      = it->second.timeSec;
        outDuration  = it->second.clip->duration;
        outWeight    = it->second.currentWeight;
        outFadingOut = it->second.fadingOut;
        return true;
    }

    float PoseDriver32::ComputeWeight(const PoseSlot32& slot) {
        float wIn = 1.0f;
        if (slot.params.blendInSec > 1e-4f) {
            wIn = std::clamp(slot.blendTimeSec / slot.params.blendInSec, 0.0f, 1.0f);
        }
        float wOut = 1.0f;
        if (slot.fadingOut) {
            if (slot.params.blendOutSec > 1e-4f) {
                wOut = 1.0f - std::clamp(slot.fadeOutTimeSec / slot.params.blendOutSec, 0.0f, 1.0f);
            } else {
                wOut = 0.0f;
            }
        }
        return std::clamp(wIn * wOut, 0.0f, 1.0f);
    }

    bool PoseDriver32::ApplyToPoseBuffer(
        std::uint32_t       formID,
        BoneTransform32*    poseBuf,
        std::size_t         numBones,
        float               dtSec,
        const std::uint8_t* boneSkipMask)
    {
        if (!poseBuf || numBones == 0) return false;

        std::lock_guard<std::mutex> lock(m_lock);
        auto it = m_slots.find(formID);
        if (it == m_slots.end() || !it->second.active || !it->second.clip) return false;

        PoseSlot32& slot = it->second;
        const float safeDt = std::max(0.0f, dtSec);
        slot.blendTimeSec += safeDt;

        if (!slot.fadingOut) {
            slot.timeSec += safeDt * slot.params.speedScale;
            if (slot.timeSec >= slot.clip->duration) {
                slot.timeSec = slot.clip->duration;
                slot.fadingOut = true;
                slot.fadeOutTimeSec = 0.0f;
            }
        } else {
            slot.fadeOutTimeSec += safeDt;
        }

        slot.currentWeight = ComputeWeight(slot);
        if (slot.fadingOut && slot.currentWeight <= 1e-4f) {
            slot.active = false;
            return false;
        }

        ClipBank32::SampleLocalPose(
            *slot.clip,
            slot.timeSec,
            poseBuf,
            numBones,
            boneSkipMask,
            slot.currentWeight);
        return true;
    }

    bool PoseDriver32::ConsumeRootDelta(
        std::uint32_t formID,
        float         outDisp[3],
        float         outRot[4])
    {
        outDisp[0] = outDisp[1] = outDisp[2] = 0.0f;
        outRot[0]  = outRot[1]  = outRot[2]  = 0.0f;
        outRot[3]  = 1.0f;

        std::lock_guard<std::mutex> lock(m_lock);
        auto it = m_slots.find(formID);
        if (it == m_slots.end() || !it->second.active || !it->second.clip) return false;

        PoseSlot32& slot = it->second;
        if (slot.timeSec <= slot.motionTimeSec) return false;

        const BoneTransform32 delta = ClipBank32::SampleRootDelta(
            *slot.clip,
            slot.motionTimeSec,
            slot.timeSec);
        slot.motionTimeSec = slot.timeSec;

        const float s = slot.params.rootMotionScale * slot.currentWeight;
        outDisp[0] = delta.pos[0] * s;
        outDisp[1] = delta.pos[1] * s;
        outDisp[2] = delta.pos[2] * s;
        std::memcpy(outRot, delta.rot, sizeof(delta.rot));
        return true;
    }

    HookTargets32 PoseDriver32::ProbeHookTargets() {
        HookTargets32 out{};
        out.probed = true;

#if defined(_WIN32)
        out.bshkbAnimGraphVtbl   = FindPrimaryVTableByRtti(".?AVBShkbAnimationGraph@@");
        out.bhkCharProxyVtbl     = FindPrimaryVTableByRtti(".?AVbhkCharProxyController@@");
        out.bhkCharRigidBodyVtbl = FindPrimaryVTableByRtti(".?AVbhkCharRigidBodyController@@");
        out.charVtbl             = FindPrimaryVTableByRtti(".?AVCharacter@@");
        out.playerCharVtbl       = FindPrimaryVTableByRtti(".?AVPlayerCharacter@@");

        POSE_LOG("SkyDodgeLE [Pose]: RTTI probe exact BShkbAnimationGraph=0x%08X bhkCharProxy=0x%08X bhkCharRigidBody=0x%08X Character=0x%08X Player=0x%08X",
            out.bshkbAnimGraphVtbl,
            out.bhkCharProxyVtbl,
            out.bhkCharRigidBodyVtbl,
            out.charVtbl,
            out.playerCharVtbl);

        static const char* kPatterns[] = {
            "bshkbanimationgraph",
            "hkbbehaviorgraph",
            "hkbgeneratoroutput",
            "bhkcharproxy",
            "bhkcharrigidbody",
            "bhkcharactercontroller",
            "ianimationgraphmanagerholder"
        };
        for (const char* pat : kPatterns) {
            std::vector<RttiHit32> hits;
            FindVTablesByRttiSubstring(pat, hits, 8);
            if (hits.empty()) {
                POSE_LOG("SkyDodgeLE [Pose]: RTTI scan '%s' -> 0 hits", pat);
                continue;
            }
            for (const auto& h : hits) {
                std::uint32_t vt[8]{};
                if (SafeReadVtbl8(h.vtbl, vt)) {
                    POSE_LOG("SkyDodgeLE [Pose]: RTTI hit '%s' off=0x%X vtbl=0x%08X [0..7]=%08X %08X %08X %08X %08X %08X %08X %08X",
                        h.name.c_str(), h.offset, h.vtbl,
                        vt[0], vt[1], vt[2], vt[3], vt[4], vt[5], vt[6], vt[7]);
                } else {
                    POSE_LOG("SkyDodgeLE [Pose]: RTTI hit '%s' off=0x%X vtbl=0x%08X (read fault)",
                        h.name.c_str(), h.offset, h.vtbl);
                }
            }
        }
        // Dump hkbBehaviorGraph (0x0112592C) vtbl[0..31] + 8-byte prologues to identify generate().
        constexpr std::uint32_t kHkbBehaviorGraphVtbl = 0x0112592Cu;
        for (int i = 0; i < 32; ++i) {
            std::uint32_t fn = 0;
            std::uint8_t pb[8]{};
            const bool isCode = SafeReadVtblEntry(kHkbBehaviorGraphVtbl, i, fn, pb);
            if (isCode) {
                const int retBytes = SafeScanRetImm16(fn, 12288);
                POSE_LOG("SkyDodgeLE [Pose]: hkbBG[%02d]=0x%08X ret=%d  %02X %02X %02X %02X %02X %02X %02X %02X",
                    i, fn, retBytes, pb[0], pb[1], pb[2], pb[3], pb[4], pb[5], pb[6], pb[7]);
            } else {
                POSE_LOG("SkyDodgeLE [Pose]: hkbBG[%02d]=0x%08X  (non-text)", i, fn);
            }
        }
        // Install byte-signature-guarded 6-byte inline trampoline on hkbBehaviorGraph::generate (0x00BC8340).
        static const std::uint8_t kExpectGen[11] = {
            0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0xA1, 0x74, 0x86, 0xBB, 0x01
        };
        const bool okGen = InstallInlineHook6(
            kHkbBehaviorGraphGenerateVA,
            kExpectGen,
            sizeof(kExpectGen),
            reinterpret_cast<void*>(&HookHkbBehaviorGraphGenerate),
            reinterpret_cast<void**>(&g_origHkbGenerate));
        out.processPoseHooked = okGen;
        POSE_LOG("SkyDodgeLE [Pose]: hkbBehaviorGraph::generate inline hook @0x%08X -> %s (tramp=%p)",
            kHkbBehaviorGraphGenerateVA, okGen ? "INSTALLED" : "SIG-MISMATCH", static_cast<void*>(g_trampoline));
#endif

        m_targets = out;
        return out;
    }

} // namespace SkyDodgeLE::Pose
