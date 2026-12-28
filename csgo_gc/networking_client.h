#pragma once

#include "inventory_sync.h"
#include "networking_retry.h"
#include "gc_shared.h"
#include "networking_sockets_probe.h"

class ClientGC;
struct EventData;
struct AuthTicket
{
    uint64_t steamId{};
    std::vector<uint8_t> buffer;
};

class NetworkingClient : public GCWorkerService
{
public:
    NetworkingClient(ISteamNetworkingMessages *networkingMessages,
        ISteamNetworkingSockets *sockets, ISteamNetworkingUtils *utils,
        bool probeEnabled, uint32_t pauseCallbacksMs, bool singleClose = false, uint32_t redialDelayMs = 2000,
        bool sync = false, bool upgrade = false);
    explicit NetworkingClient(ISteamNetworkingMessages *networkingMessages)
        : NetworkingClient(networkingMessages, nullptr, nullptr, false, 0) {}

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
    bool NeedsTicks() const override { return m_socketsProbe.Enabled(); }
    void Tick(SharedGC &gc) override;
    bool RouteNetMessage(const EventData &event) override;
    void Stop() override { m_socketsProbe.Stop(); }

private:
    friend struct SyncTests::SocketRecovery;
    friend struct SyncTests::UpgradeNegotiation;
    void ApplyTicketChanges();
    std::pair<std::vector<std::pair<uint32_t, std::vector<uint8_t>>>, uint64_t> DetachTicketChanges();
    void ApplyDetachedTicketChanges(uint64_t batchSeq,
        std::vector<std::pair<uint32_t, std::vector<uint8_t>>> &&changes);
    // Tells a Sockets-capable server that this peer will accept a dial. Sent
    // over Messages so a peer running an older build simply never answers.
    void AnnounceSockets(uint32_t transports);
    void RemoveTicket(uint32_t handle);
    void PublishServer(uint64_t steamId);
    // Called with m_ticketMutex held: recomputes the outbound send gate from
    // unapplied cancellations and the active server.
    void RefreshRevocationGateLocked();
    bool HandleMessage(SharedGC *gc, uint64_t steamId, GCMessageRead &message,
        std::chrono::steady_clock::time_point now);
    // overMessages forces the Messages path even when this session has been
    // upgraded, which is how the peer is told it may dial Sockets.
    EResult SendRaw(const void *data, uint32_t size, int flags = NetMessageHandshakeSendFlags,
        bool overMessages = false);
    bool UseSockets() const
    {
        return m_socketsProbe.ForcedSync()
            || (m_socketsProbe.UpgradeEnabled() && m_socketsProbe.Bound());
    }
    void ClearPending();
    void RequestResync(const char *reason);
    // The server allocates distinct cache generations to concurrent clients.
    uint64_t RetrySeed() const { return m_serverSteamId ^ m_cacheSyncId.generation; }
    InventorySync::Batch TakePendingBatch(bool full);
    void Pump(std::chrono::steady_clock::time_point now);
    void FlushOrdinary(std::chrono::steady_clock::time_point now);

    // Refreshed from the game thread while the worker may still send Messages.
    std::atomic<ISteamNetworkingMessages *> m_networkingMessages;
    NetworkingSocketsProbe m_socketsProbe{ NetworkingSocketsProbe::Role::Client };
    std::atomic<uint64_t> m_serverSteamId{};
    uint64_t m_transportGeneration{};
    uint64_t m_gcEventGeneration{}; // Invalidates queued work between the host and ClientGC.
    InventorySync::SyncId m_cacheSyncId;
    std::unordered_set<uint64_t> m_retiredInstances;
    uint64_t m_cacheRevision{};
    std::queue<std::vector<uint8_t>> m_pending;
    size_t m_pendingBytes{};
    bool m_batchDeltas{};
    std::vector<uint8_t> m_inFlight;
    // Sockets can redial without a new login. Keep the last ACKed envelope so
    // the same-cache handshake can prove this retained baseline is reachable;
    // the server treats that replay as a duplicate and never delivers it again.
    std::vector<uint8_t> m_lastCommittedSocketsBatch;
    std::chrono::steady_clock::time_point m_nextSend{};
    NetRetry::Backoff m_backoff;
    bool m_retryPending{};
    bool m_failureRecorded{};
    bool m_waitingSnapshot{};
    bool m_resync{};
    // Events handed to the host queue before the socket bound; a direct-routed
    // event must not overtake them.
    std::atomic<uint32_t> m_hostQueuedNetMessages{};
    // CancelAuthTicket runs on the game thread but ticket state is applied by
    // the worker. Block outbound traffic to the active server only when a ticket
    // bound to it is being removed, until that removal has been applied.
    std::atomic<bool> m_ticketRevocationPending{};

    bool m_clearGCContext{};
    bool m_refreshMusicKitState{};
    std::unordered_map<uint32_t, AuthTicket> m_tickets;
    std::mutex m_ticketMutex;
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> m_ticketChanges;
    // Guarded by m_ticketMutex. Sequence numbers prevent a batch detached
    // before a newer cancellation from clearing that cancellation's gate, and
    // m_ticketPeers scopes cancellation suppression to the affected session.
    // Every unapplied cancellation is recorded here (even if its ticket peer is
    // not yet associated), then reconciled at association and publication.
    uint64_t m_ticketChangeSeq{};
    std::unordered_map<uint32_t, uint64_t> m_pendingCancellations;
    std::unordered_map<uint32_t, uint64_t> m_ticketPeers;

    NetRetry::OrdinaryQueue m_ordinary;
    // Guards cache revision, pending/in-flight envelopes, tickets and generation
    // counters when an upgrade session runs the host Update and the GC worker Tick
    // concurrently. Never hold this while calling m_socketsProbe.Tick(), which takes
    // the host callback pump mutex.
    std::recursive_mutex m_stateMutex;

    STEAM_CALLBACK(NetworkingClient, OnSessionRequest,
        SteamNetworkingMessagesSessionRequest_t, m_sessionRequest);
    STEAM_CALLBACK(NetworkingClient, OnSessionFailed,
        SteamNetworkingMessagesSessionFailed_t, m_sessionFailed);
};
