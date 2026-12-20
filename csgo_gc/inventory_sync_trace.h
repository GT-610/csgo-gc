#pragma once

#include "config.h"
#include "platform.h"
#include <chrono>

namespace InventorySync
{
using TraceClock = std::chrono::steady_clock;

inline long long Micros(TraceClock::duration d)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(d).count();
}

// Keep the callback entry timestamp even if the worker handles it much later.
// Record on dispatch, never while holding a Steam callback or queue lock.
inline void TraceTransport(const char *stage, int result = 0,
    TraceClock::time_point start = {}, TraceClock::time_point end = {})
{
    if (!GetConfig().m_networkingSyncTrace) return;
    if (end == TraceClock::time_point{}) end = TraceClock::now();
    if (start == TraceClock::time_point{}) start = end;
    Platform::Print("SyncTransport: stage=%s us=%lld elapsed_us=%lld result=%d\n",
        stage, Micros(start.time_since_epoch()), Micros(end - start), result);
}

// Report long gaps between entries separately from time spent in RunCallbacks.
// Instances are thread-local or worker-owned. Avoid logging every frame.
struct PumpTrace
{
    TraceClock::time_point previous{};

    void Finish(const char *gap, const char *call, TraceClock::time_point entered,
        TraceClock::time_point returned = TraceClock::now())
    {
        if (previous != TraceClock::time_point{} && entered - previous >= std::chrono::milliseconds{ 250 })
            TraceTransport(gap, 0, previous, entered);
        previous = entered;
        if (returned - entered >= std::chrono::milliseconds{ 50 })
            TraceTransport(call, 0, entered, returned);
    }
};

// No peer, ticket or object identifiers. Compare clocks only on the same host.
// The game queue holds the original SO, not its private envelope; use FIFO
// order for enqueue/retrieve events in a single-peer trial, not a guessed revision.
inline void Trace(const char *stage, uint64_t revision, size_t bytes = 0, uint32_t type = 0, size_t count = 0)
{
    if (!GetConfig().m_networkingSyncTrace) return;
    const auto stamp = TraceClock::now().time_since_epoch();
    Platform::Print("InventorySync: stage=%s us=%lld revision=%llu bytes=%zu type=%u count=%zu\n",
        stage, Micros(stamp),
        static_cast<unsigned long long>(revision), bytes, type, count);
}
}
