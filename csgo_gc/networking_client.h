#pragma once

#include "inventory_sync.h"
#include "networking_retry.h"

class ClientGC;
struct EventData;
struct AuthTicket
{
    uint64_t steamId{};
    std::vector<uint8_t> buffer;
};

class NetworkingClient
{
public:
    NetworkingClient(ISteamNetworkingMessages *networkingMessages);
    void SetNetworkingMessages(ISteamNetworkingMessages *networkingMessages);
    void Update(ClientGC *gc, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void SendMessage(const void *data, uint32_t size,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void SendHostEvent(const EventData &event,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void HandleIncomingMessage(ClientGC *gc, uint64_t steamId, const void *data, uint32_t size,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void HandleSessionFailed(uint64_t steamId);
    void SetAuthTicket(uint32_t handle, const void *data, uint32_t size);
    void ClearAuthTicket(uint32_t handle);

private:
    bool HandleMessage(ClientGC *gc, uint64_t steamId, GCMessageRead &message,
        std::chrono::steady_clock::time_point now);
    EResult SendRaw(const void *data, uint32_t size, int flags = NetMessageHandshakeSendFlags);
    void ClearPending();
    void RequestResync(const char *reason);
    // The server allocates distinct cache generations to concurrent clients.
    uint64_t RetrySeed() const { return m_serverSteamId ^ m_cacheSyncId.generation; }
    void Pump(std::chrono::steady_clock::time_point now);
    void FlushOrdinary(std::chrono::steady_clock::time_point now);

    ISteamNetworkingMessages *m_networkingMessages;
    uint64_t m_serverSteamId{};
    uint64_t m_transportGeneration{};
    uint64_t m_gcEventGeneration{}; // Invalidates queued work between the host and ClientGC.
    InventorySync::SyncId m_cacheSyncId;
    std::unordered_set<uint64_t> m_retiredInstances;
    uint64_t m_cacheRevision{};
    std::queue<std::vector<uint8_t>> m_pending;
    size_t m_pendingBytes{};
    std::vector<uint8_t> m_inFlight;
    std::chrono::steady_clock::time_point m_nextSend{};
    NetRetry::Backoff m_backoff;
    bool m_retryPending{};
    bool m_failureRecorded{};
    bool m_waitingSnapshot{};
    bool m_resync{};
    bool m_clearGCContext{};
    bool m_refreshMusicKitState{};
    std::unordered_map<uint32_t, AuthTicket> m_tickets;

    NetRetry::OrdinaryQueue m_ordinary;

    STEAM_CALLBACK(NetworkingClient, OnSessionRequest,
        SteamNetworkingMessagesSessionRequest_t, m_sessionRequest);
    STEAM_CALLBACK(NetworkingClient, OnSessionFailed,
        SteamNetworkingMessagesSessionFailed_t, m_sessionFailed);
};
