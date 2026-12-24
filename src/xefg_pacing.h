#pragma once
// Adapted from Coldwood1026/OptiScalerDp4aUnlock (GPL-3.0), OptiScaler/proxies/XeFGPacing.h.
// Wakes up and repairs Intel libxess_fg.dll (1.3.1.78, TimeDateStamp 0x69CB0F4D) own internal
// software frame scheduler (0x21EE30 / 0x224B30) so 2x..6x interpolated frames are evenly paced
// by Intel's own scheduler on AMD & NVIDIA GPUs without a custom external pacer.

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace XeFGPacing
{
using LogFn = void(*)(const char*);
inline std::atomic<LogFn> g_logFn{nullptr};

inline void SetLogger(LogFn fn) { g_logFn.store(fn, std::memory_order_release); }

inline void EmitLog(const char* fmt, ...) {
    auto fn = g_logFn.load(std::memory_order_acquire);
    if (!fn) return;
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fn(buf);
}
constexpr uint32_t PresentThunkRva = 0x25C0;
constexpr uint32_t NativePresentRva = 0x21F730;
constexpr uint32_t PacedCallerRva = 0x2202ED;
constexpr uint32_t LastFrameCallerRva = 0x220467;
constexpr uint32_t LimiterEnabledOffset = 0x340;
constexpr uint32_t BurstLimiterField = 0x28;

constexpr uint32_t SchedThunkRva = 0x3100;
constexpr uint32_t SchedFnRva = 0x21EE30;
constexpr uint32_t BurstGateOffset = 0xC0;
constexpr uint32_t SchedLimiterOffset = 0x340;
constexpr uint32_t SchedEnableOffset = 0x341;

constexpr uint32_t RingSnapshotFnRva = 0x224CF0;
constexpr uint32_t RingOffset = 0x168;

constexpr uint32_t TimestampThunkRva = 0x3430;
constexpr uint32_t TimestampFnRva = 0x224B30;
constexpr uint32_t RingMeasuredOffset = 0x1B8;

constexpr uint32_t PresentThunkSize = 16;

inline const uint8_t TimestampThunkExpected[16] = {
    0xE9, 0xFB, 0x16, 0x22, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
};
inline const uint8_t SchedThunkExpected[16] = {
    0xE9, 0x2B, 0xBD, 0x21, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
};
inline const uint8_t PresentThunkExpected[16] = {
    0xE9, 0x6B, 0xD1, 0x21, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
};

using PresentFn = int64_t (*)(void*, uint32_t, uint32_t, uint64_t, void*, void*, uint64_t);
using SchedFn = bool (*)(void*, void*, uint8_t, void*, uint32_t);
using RingSnapshotFn = void* (*)(void*, void*);
using TimestampFn = void* (*)(void*, int64_t*, void*, void*, uint32_t, uint32_t);

constexpr int32_t SampleCount = 15;

inline uint8_t* g_base = nullptr;
inline PresentFn g_native = nullptr;
inline std::atomic<bool> g_enabled{false};
inline std::atomic<bool> g_officialSchedHooked{false};
inline std::atomic<bool> g_tsHooked{false};

inline LARGE_INTEGER g_freq{};
inline int64_t g_lastBurstQpc = 0;
inline int64_t g_periodNs = 0;
inline int64_t g_intervalQpc = 0;
inline int64_t g_targetQpc = 0;
inline int64_t g_samples[SampleCount]{};
inline int32_t g_sampleCount = 0;
inline int32_t g_samplePos = 0;
inline int64_t g_pacedFrames = 0;
inline int64_t g_pacedBursts = 0;

inline SchedFn g_schedNative = nullptr;
inline RingSnapshotFn g_ringSnapshot = nullptr;
inline int32_t g_schedLogged = 0;
inline uint64_t g_schedLastIndex = ~0ull;
inline std::atomic<int64_t> g_schedCalls{0};
inline std::atomic<int64_t> g_schedRefused{0};
inline int64_t g_schedWaitQpc = 0;
inline int64_t g_lastMultiplier = 0;

inline int64_t g_burstBlockQpc = 0;
inline int64_t g_renderTimeNs = 0;

inline TimestampFn g_tsNative = nullptr;
inline uint8_t* g_ring = nullptr;
inline int64_t g_nextDeadlineNs = 0;
inline int64_t g_burstStepNs = 0;
inline uint32_t g_lastTsIndex = 0;
inline uint32_t g_lastTsCountPlus1 = 0;
inline int64_t g_tsCalls = 0;
inline int64_t g_tsRebased = 0;
inline int64_t g_tsClamped = 0;

inline bool SchedulerUsable(void* ctx)
{
    const auto* ctxBytes = static_cast<const uint8_t*>(ctx);
    return ctxBytes[SchedLimiterOffset] == 0 && ctxBytes[SchedEnableOffset] != 0;
}

inline int64_t NsFromQpc(int64_t delta) { return g_freq.QuadPart > 0 ? (delta * 1000000000LL) / g_freq.QuadPart : 0; }
inline int64_t QpcFromNs(int64_t ns) { return g_freq.QuadPart > 0 ? (ns * g_freq.QuadPart) / 1000000000LL : 0; }
inline double MsFromQpc(int64_t qpc) { return g_freq.QuadPart > 0 ? (qpc * 1000.0) / g_freq.QuadPart : 0.0; }

// Timestamp just before XeFG submits the original frame, after any pacing.
inline std::atomic<int64_t> g_originalSubmitQpc{0};
// A synchronous last frame on the caller thread is already inside Present.
inline thread_local int64_t t_originalSubmitQpc = 0;

inline void ResetRuntimeState()
{
    g_originalSubmitQpc.store(0, std::memory_order_relaxed);
    g_lastBurstQpc = 0;
    g_periodNs = 0;
    g_intervalQpc = 0;
    g_targetQpc = 0;
    g_sampleCount = 0;
    g_samplePos = 0;
    g_pacedFrames = 0;
    g_pacedBursts = 0;
    g_burstBlockQpc = 0;
    g_renderTimeNs = 0;
    g_ring = nullptr;
    g_nextDeadlineNs = 0;
    g_burstStepNs = 0;
    g_lastTsIndex = 0;
    g_lastTsCountPlus1 = 0;
    g_schedLogged = 0;
    g_schedLastIndex = ~0ull;
    g_schedCalls.store(0, std::memory_order_relaxed);
    g_schedRefused.store(0, std::memory_order_relaxed);
    g_schedWaitQpc = 0;
    g_tsCalls = 0;
    g_tsRebased = 0;
    g_tsClamped = 0;
}

inline void PushPeriod(int64_t ns)
{
    if (ns <= 0) return;
    g_samples[g_samplePos] = ns;
    g_samplePos = (g_samplePos + 1) % SampleCount;
    if (g_sampleCount < SampleCount) g_sampleCount++;
    int64_t sorted[SampleCount];
    memcpy(sorted, g_samples, sizeof(int64_t) * g_sampleCount);
    for (int32_t i = 1; i < g_sampleCount; i++) {
        int64_t key = sorted[i];
        int32_t j = i - 1;
        while (j >= 0 && sorted[j] > key) { sorted[j + 1] = sorted[j]; j--; }
        sorted[j + 1] = key;
    }
    g_periodNs = sorted[g_sampleCount / 2];
}

inline void NoteFrame(uint64_t index, uint64_t count, int64_t nowQpc)
{
    if (index > 1) return;
    if (g_lastBurstQpc != 0) PushPeriod(NsFromQpc(nowQpc - g_lastBurstQpc));
    if (g_periodNs > 0) {
        const int64_t blockNs = NsFromQpc(g_burstBlockQpc);
        g_renderTimeNs = g_periodNs > blockNs ? g_periodNs - blockNs : 0;
    }
    g_burstBlockQpc = 0;
    g_lastBurstQpc = nowQpc;
    g_pacedBursts++;
    if (g_periodNs > 0 && g_freq.QuadPart > 0)
        g_intervalQpc = QpcFromNs(g_periodNs / (static_cast<int64_t>(count) + 1));
}

inline void WaitUntil(int64_t targetQpc)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const int64_t yieldBelow = QpcFromNs(200000);
    while (now.QuadPart < targetQpc) {
        if ((targetQpc - now.QuadPart) > yieldBelow) Sleep(0);
        else YieldProcessor();
        QueryPerformanceCounter(&now);
    }
}

inline void PaceFrame(uint64_t index, uint64_t count)
{
    const int64_t multiplier = static_cast<int64_t>(count) + 1;
    if (multiplier <= 2) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    NoteFrame(index, count, now.QuadPart);
    if (index <= 1) {
        if (g_periodNs <= 0 || g_intervalQpc <= 0) return;
        g_targetQpc = now.QuadPart + g_intervalQpc;
    } else {
        if (g_intervalQpc <= 0) return;
        g_targetQpc += g_intervalQpc;
    }
    const int64_t latest = now.QuadPart + QpcFromNs(g_periodNs);
    if (g_targetQpc > latest) g_targetQpc = latest;
    WaitUntil(g_targetQpc);
    g_pacedFrames++;
}

inline void ScheduleFrame(void* ctx, uint8_t* burst, uint64_t index)
{
    if (g_schedNative == nullptr || g_ringSnapshot == nullptr) return;
    g_ring = reinterpret_cast<uint8_t*>(ctx) + RingOffset;
    alignas(16) uint8_t timing[0x20]{};
    g_ringSnapshot(reinterpret_cast<uint8_t*>(ctx) + RingOffset, timing);

    const uint8_t gate = burst[BurstGateOffset] & 1;
    const uint64_t count = *reinterpret_cast<uint64_t*>(burst + 8);

    LARGE_INTEGER before;
    QueryPerformanceCounter(&before);
    NoteFrame(index, count, before.QuadPart);

    const bool scheduled = g_schedNative(ctx, burst, gate, timing, static_cast<uint32_t>(index));

    LARGE_INTEGER after;
    QueryPerformanceCounter(&after);
    g_schedCalls.fetch_add(1, std::memory_order_relaxed);
    if (!scheduled) g_schedRefused.fetch_add(1, std::memory_order_relaxed);
    g_schedWaitQpc += after.QuadPart - before.QuadPart;
    g_burstBlockQpc += after.QuadPart - before.QuadPart;

    if (g_schedLogged < 4 && index != g_schedLastIndex) {
        g_schedLastIndex = index;
        g_schedLogged++;
        EmitLog("XeFGPacing: frame %llu/%llu -> %s in %.3f ms (limiter=%u enable=%u ringSamples=%llu median=%.2fms)",
                (unsigned long long)index, (unsigned long long)(count + 1),
                scheduled ? "SCHEDULED" : "REFUSED",
                MsFromQpc(after.QuadPart - before.QuadPart),
                (unsigned)reinterpret_cast<uint8_t*>(ctx)[SchedLimiterOffset],
                (unsigned)reinterpret_cast<uint8_t*>(ctx)[SchedEnableOffset],
                (unsigned long long)*reinterpret_cast<uint64_t*>(timing),
                (*reinterpret_cast<uint64_t*>(timing + 8)) / 1000000.0);
    }
}

inline bool ProviderPacesLastFrame(void* ctx, const uint8_t* burst, uint64_t count)
{
    if (count <= 2) return false;
    const auto* ctxBytes = reinterpret_cast<const uint8_t*>(ctx);
    return ctxBytes[LimiterEnabledOffset] != 0 && *reinterpret_cast<const uint32_t*>(burst + BurstLimiterField) == 0;
}

inline void TryPace(void* ctx, void* arg5, void* arg6, uint64_t arg7, bool isLast)
{
    if (arg5 == nullptr) return;
    const uint8_t flag = static_cast<uint8_t>(arg7);
    if ((flag == 1) == isLast) return;

    auto* burst = reinterpret_cast<uint8_t*>(arg5) - 0x38;
    const uint64_t count = *reinterpret_cast<uint64_t*>(burst + 8);
    if (count < 1 || count > 5) return;

    g_lastMultiplier = static_cast<int64_t>(count) + 1;
    uint64_t index = count;
    if (!isLast) {
        auto* frames = *reinterpret_cast<uint8_t**>(burst);
        if (frames == nullptr || reinterpret_cast<uint8_t*>(arg6) < frames) return;
        const uint64_t offset = reinterpret_cast<uint8_t*>(arg6) - frames;
        if ((offset % 8) != 0) return;
        index = offset / 8;
        if (index < 1 || index >= count) return;
    }

    if (g_schedNative != nullptr && SchedulerUsable(ctx)) {
        if (!isLast) ScheduleFrame(ctx, burst, index);
        return;
    }
    if (isLast && ProviderPacesLastFrame(ctx, burst, count)) return;
    PaceFrame(index, count);
}

inline int64_t Detour(void* ctx, uint32_t a2, uint32_t a3, uint64_t a4, void* arg5, void* arg6, uint64_t arg7)
{
    if (g_enabled.load(std::memory_order_acquire)) {
        auto* caller = reinterpret_cast<uint8_t*>(_ReturnAddress());
        if (caller == g_base + PacedCallerRva) TryPace(ctx, arg5, arg6, arg7, false);
        else if (caller == g_base + LastFrameCallerRva) {
            TryPace(ctx, arg5, arg6, arg7, true);
            LARGE_INTEGER stamp{};
            QueryPerformanceCounter(&stamp);
            t_originalSubmitQpc = stamp.QuadPart;
            g_originalSubmitQpc.store(stamp.QuadPart, std::memory_order_release);
        }
    }
    return g_native(ctx, a2, a3, a4, arg5, arg6, arg7);
}

inline bool SchedForwarder(void* ctx, void* burst, uint8_t gate, void* timing, uint32_t index)
{
    return g_schedNative != nullptr && g_schedNative(ctx, burst, gate, timing, index);
}

inline void* TsDetour(void* a1, int64_t* out, void* lookup, void* timing, uint32_t index, uint32_t countPlus1)
{
    void* const result = g_tsNative(a1, out, lookup, timing, index, countPlus1);
    if (out == nullptr || timing == nullptr || index == 0 || index > 5 || countPlus1 < 2) return result;

    const int64_t median = *reinterpret_cast<const int64_t*>(reinterpret_cast<const uint8_t*>(timing) + 8);
    const int64_t unit = median / static_cast<int64_t>(countPlus1);
    if (unit <= 0) return result;

    g_tsCalls++;
    const bool fresh = index == 1 || index <= g_lastTsIndex || countPlus1 != g_lastTsCountPlus1;
    if (fresh) {
        int64_t nativeUnit = unit;
        if (g_ring != nullptr) {
            float f = *reinterpret_cast<const float*>(g_ring + RingMeasuredOffset);
            if (!(f >= 0.125f) || f > 500.0f) f = 500.0f;
            const int64_t fNs = static_cast<int64_t>(f * 1000000.0f);
            const int64_t clampedUnit = fNs / static_cast<int64_t>(countPlus1);
            if (clampedUnit < nativeUnit) {
                nativeUnit = clampedUnit;
                g_tsClamped++;
            }
        }
        g_nextDeadlineNs = *out + static_cast<int64_t>(index) * (unit - nativeUnit);
        g_burstStepNs = unit;
        g_tsRebased++;
    } else {
        g_nextDeadlineNs += g_burstStepNs;
    }
    g_lastTsIndex = index;
    g_lastTsCountPlus1 = countPlus1;
    *out = g_nextDeadlineNs;
    return result;
}

inline bool WriteVerified(uint8_t* dst, const uint8_t* bytes, uint32_t size)
{
    DWORD oldProtect = 0;
    if (!VirtualProtect(dst, size, PAGE_EXECUTE_READWRITE, &oldProtect)) return false;
    memcpy(dst, bytes, size);
    FlushInstructionCache(GetCurrentProcess(), dst, size);
    DWORD ignored = 0;
    VirtualProtect(dst, size, oldProtect, &ignored);
    return memcmp(dst, bytes, size) == 0;
}

inline bool HookThunk(uint8_t* base, uint32_t rva, uint32_t targetRva, const uint8_t* expected, void* detour, void** nativeOut)
{
    uint8_t* thunk = base + rva;
    if (memcmp(thunk, expected, PresentThunkSize) != 0) {
        EmitLog("XeFGPacing: thunk at 0x%X has unexpected bytes, skipping hook (non-1.3.1.78 build?)", rva);
        return false;
    }
    uint8_t replacement[PresentThunkSize] = {
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
    };
    auto target = reinterpret_cast<uint64_t>(detour);
    memcpy(replacement + 6, &target, sizeof(target));
    if (!WriteVerified(thunk, replacement, PresentThunkSize)) {
        EmitLog("XeFGPacing: failed to patch thunk at 0x%X", rva);
        return false;
    }
    *nativeOut = base + targetRva;
    return true;
}

// Idempotent install for a given loaded libxess_fg.dll base.
inline bool Install(uint8_t* base)
{
    if (g_enabled.load(std::memory_order_acquire) && g_base == base) {
        ResetRuntimeState();
        return true;
    }
    if (base == nullptr) return false;
    QueryPerformanceFrequency(&g_freq);
    if (g_freq.QuadPart <= 0) return false;

    g_base = base;
    ResetRuntimeState();

    void* native = nullptr;
    if (!HookThunk(base, PresentThunkRva, NativePresentRva, PresentThunkExpected, &Detour, &native))
        return false;
    g_native = reinterpret_cast<PresentFn>(native);
    g_ringSnapshot = reinterpret_cast<RingSnapshotFn>(base + RingSnapshotFnRva);
    g_enabled.store(true, std::memory_order_release);

    g_schedNative = reinterpret_cast<SchedFn>(base + SchedFnRva);
    if (HookThunk(base, SchedThunkRva, SchedFnRva, SchedThunkExpected, &SchedForwarder, &native)) {
        g_officialSchedHooked.store(true, std::memory_order_release);
    } else {
        g_schedNative = nullptr;
        g_officialSchedHooked.store(false, std::memory_order_release);
    }

    void* tsNative = nullptr;
    if (HookThunk(base, TimestampThunkRva, TimestampFnRva, TimestampThunkExpected, &TsDetour, &tsNative)) {
        g_tsNative = reinterpret_cast<TimestampFn>(tsNative);
        g_tsHooked.store(true, std::memory_order_release);
    } else {
        g_tsHooked.store(false, std::memory_order_release);
    }

    EmitLog("XeFGPacing: installed on libxess_fg.dll (officialSched=%d, tsHook=%d)",
            g_officialSchedHooked.load(std::memory_order_relaxed) ? 1 : 0,
            g_tsHooked.load(std::memory_order_relaxed) ? 1 : 0);
    return true;
}

inline bool IsOfficialSchedulerActive()
{
    return g_enabled.load(std::memory_order_relaxed) &&
           g_officialSchedHooked.load(std::memory_order_relaxed) &&
           g_tsHooked.load(std::memory_order_relaxed);
}
} // namespace XeFGPacing
