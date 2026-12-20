#pragma once

#include "config.h"
#include "platform.h"
#include <chrono>

namespace InventorySync
{
// No peer, ticket or object identifiers. Compare clocks only on the same host.
// The game queue holds the original SO, not its private envelope; use FIFO
// order for enqueue/retrieve events in a single-peer trial, not a guessed revision.
inline void Trace(const char *stage, uint64_t revision, size_t bytes = 0, uint32_t type = 0, size_t count = 0)
{
    if (!GetConfig().m_networkingSyncTrace) return;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch();
    Platform::Print("InventorySync: stage=%s us=%lld revision=%llu bytes=%zu type=%u count=%zu\n",
        stage, static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(stamp).count()),
        static_cast<unsigned long long>(revision), bytes, type, count);
}
}
