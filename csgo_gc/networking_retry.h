#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <vector>

// Retry pacing shared by the GC client and server.
namespace NetRetry
{
constexpr uint32_t MaxFastProbes = 6;
constexpr auto StableWindow = std::chrono::seconds{ 30 };
constexpr auto BudgetRefillInterval = std::chrono::seconds{ 15 };
constexpr auto MaxIdleDelay = std::chrono::seconds{ 600 };
constexpr uint32_t MaxOrdinaryFailures = 3;
constexpr size_t MaxOrdinaryPendingBytes = 1 << 20;
constexpr size_t MaxOrdinaryPendingMessages = 256;
using Time = std::chrono::steady_clock::time_point;

inline uint64_t Mix(uint64_t value)
{
    value += 0x9E3779B97F4A7C15ull;
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
    return value ^ (value >> 31);
}

// Deterministic +/-25% jitter: peers with different Steam ids (and the same
// peer across attempts) spread their probes without a per-process RNG.
inline std::chrono::milliseconds Jitter(std::chrono::milliseconds base, uint64_t seed, uint32_t attempt)
{
    if (base.count() <= 0) return base;
    const uint64_t hash = Mix(seed ^ (uint64_t{ attempt } * 0xD1B54A32D192ED03ull));
    const int64_t percent = 75 + static_cast<int64_t>(hash % 51);
    return std::chrono::milliseconds{ base.count() * percent / 100 };
}

// Fast probes after the initial handshake: 2, 4, 8, 16, 30 seconds.
inline std::chrono::seconds FastProbeDelay(uint32_t attempts)
{
    std::chrono::seconds delay{ 2 };
    for (uint32_t i = 1; i < attempts && delay < std::chrono::seconds{ 30 }; ++i)
        delay *= 2;
    return std::min(delay, std::chrono::seconds{ 30 });
}

// Once the fast probes are spent: 60s, 120s, 240s, 480s, then 600s cap.
inline std::chrono::seconds IdleProbeDelay(uint32_t level)
{
    std::chrono::seconds delay{ 60 };
    for (uint32_t i = 0; i < level && delay < MaxIdleDelay; ++i)
        delay *= 2;
    return std::min(delay, MaxIdleDelay);
}

// Charge only retries that actually go out, not the initial send, a failure
// callback, or an attempt deferred by a busy lane. A fresh burst is 1 + 5.
class Backoff
{
public:
    std::chrono::milliseconds Delay(uint64_t peer) const
    {
        if (m_credits) return Jitter(FastProbeDelay(m_fast + 1), peer, m_fast + 1);
        return Jitter(IdleProbeDelay(m_idle), peer, 100 + m_idle);
    }

    void Retried()
    {
        Interrupted();
        if (m_credits)
        {
            --m_credits;
            ++m_fast;
        }
        else ++m_idle;
    }

    void Interrupted() { m_stable = false; }

    void Healthy(Time now)
    {
        m_fast = m_idle = 0;
        if (!m_stable) m_nextCredit = now + StableWindow;
        m_stable = true;
    }

    void Refill(Time now)
    {
        while (m_stable && m_credits < MaxFastProbes && now >= m_nextCredit)
        {
            ++m_credits;
            m_nextCredit += BudgetRefillInterval;
        }
    }

private:
    uint32_t m_credits{ MaxFastProbes - 1 };
    uint32_t m_fast{};
    uint32_t m_idle{};
    bool m_stable{};
    Time m_nextCredit{};
};

// Ordinary notifications have no revision/ACK. Preserve FIFO order, but
// bound both memory and the number of tiny messages held during an outage.
class OrdinaryQueue
{
public:
    void Push(const void *data, uint32_t size)
    {
        if (!size || size > MaxOrdinaryPendingBytes) return;
        while (m_pending.size() >= MaxOrdinaryPendingMessages || m_bytes + size > MaxOrdinaryPendingBytes)
            Pop();
        const auto *bytes = static_cast<const uint8_t *>(data);
        m_pending.emplace_back(bytes, bytes + size);
        m_bytes += size;
    }

    // False means repeated failures exhausted the queue's retries. The owner
    // closes the transport and schedules recovery outside the queue.
    template<typename Send>
    bool Flush(uint64_t peer, Time now, Send send)
    {
        if (now < m_nextSend) return true;
        while (!m_pending.empty())
        {
            auto &payload = m_pending.front();
            if (send(payload.data(), static_cast<uint32_t>(payload.size())))
            {
                Pop();
                m_failures = 0;
                m_nextSend = {};
                continue;
            }
            if (++m_failures >= MaxOrdinaryFailures)
            {
                *this = {};
                return false;
            }
            m_nextSend = now + Jitter(std::chrono::seconds{ 1u << (m_failures - 1) }, peer, 0x4f5244u + m_failures);
            break;
        }
        return true;
    }

private:
    void Pop()
    {
        m_bytes -= m_pending.front().size();
        m_pending.pop_front();
    }

    std::deque<std::vector<uint8_t>> m_pending;
    size_t m_bytes{};
    uint32_t m_failures{};
    Time m_nextSend{};
};

// Tidal lanes: first connect, recovery, and resync each own a small reserve.
// Unused reserve spills into a shared bucket that any lane may borrow when its
// own reserve is empty. Admission is by elapsed time, never by callback count.
class TidalBudget
{
public:
    enum class Lane { FirstConnect, Recovery, Resync, Count };

    bool TryTake(Lane lane, std::chrono::steady_clock::time_point now)
    {
        Refill(now);
        auto &bucket = m_lanes[static_cast<size_t>(lane)];
        if (bucket.tokens >= 1.0)
        {
            bucket.tokens -= 1.0;
            return true;
        }
        if (m_shared.tokens >= 1.0)
        {
            m_shared.tokens -= 1.0;
            return true;
        }
        return false;
    }

private:
    struct Bucket
    {
        double tokens{};
        double capacity{};
        double rate{};
    };

    void Refill(std::chrono::steady_clock::time_point now)
    {
        if (!m_initialized)
        {
            m_updated = now;
            m_initialized = true;
            return;
        }
        if (now <= m_updated) return;
        const double seconds = std::chrono::duration<double>(now - m_updated).count();
        m_updated = now;
        for (auto &bucket : m_lanes)
        {
            bucket.tokens += bucket.rate * seconds;
            if (bucket.tokens > bucket.capacity)
            {
                // A lane that is not using its share lends the excess to the
                // shared bucket instead of wasting it.
                m_shared.tokens = std::min(m_shared.capacity, m_shared.tokens + bucket.tokens - bucket.capacity);
                bucket.tokens = bucket.capacity;
            }
        }
        m_shared.tokens = std::min(m_shared.capacity, m_shared.tokens + m_shared.rate * seconds);
    }

    // First connect keeps the largest reserve, recovery next, resync last.
    Bucket m_lanes[static_cast<size_t>(Lane::Count)]{
        { 4.0, 4.0, 2.0 },
        { 2.0, 2.0, 1.0 },
        { 1.0, 1.0, 0.5 },
    };
    Bucket m_shared{ 0.0, 4.0, 2.0 };
    std::chrono::steady_clock::time_point m_updated{};
    bool m_initialized{};
};
}
