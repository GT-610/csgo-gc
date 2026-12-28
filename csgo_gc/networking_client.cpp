#include "stdafx.h"
#include "networking_client.h"
#include "gc_client.h"
#include "inventory_sync_trace.h"

namespace
{
constexpr auto FastRetryDelay = std::chrono::seconds{ 2 };
}

NetworkingClient::NetworkingClient(ISteamNetworkingMessages *networkingMessages,
    ISteamNetworkingSockets *sockets, ISteamNetworkingUtils *utils,
    bool probeEnabled, uint32_t pauseCallbacksMs, bool singleClose, uint32_t redialDelayMs, bool sync,
    bool upgrade)
    : m_networkingMessages{ networkingMessages }
    , m_sessionRequest{ this, &NetworkingClient::OnSessionRequest }
    , m_sessionFailed{ this, &NetworkingClient::OnSessionFailed }
{
    m_socketsProbe.Configure(sockets, utils, probeEnabled, pauseCallbacksMs, singleClose, redialDelayMs, sync, upgrade);
    m_batchDeltas = m_socketsProbe.SyncEnabled() && GetConfig().m_networkingSocketsProbeBatchDeltas;
}

void NetworkingClient::AnnounceSockets(uint32_t transports)
{
    // Any build with the probe compiled in can answer, so a player only has to
    // enable the probe itself. Forced sync has its own path and does not use
    // this offer.
    if (!m_socketsProbe.SyncEnabled() || m_socketsProbe.ForcedSync() || !m_cacheSyncId.IsValid()) return;
    if (!(transports & InventorySync::TransportSockets)) return;
    auto ready = InventorySync::BuildSocketsReady(m_cacheSyncId,
        InventorySync::TransportMessages | InventorySync::TransportSockets);
    // A stale or duplicate announcement is harmless; the server only dials after
    // it validates this cache generation.
    const auto result = SendRaw(ready.Data(), ready.Size(), NetMessageHandshakeSendFlags, true);
    if (result != k_EResultOK)
        Platform::Print("NetworkingClient: Sockets ready announcement failed: %d\n", static_cast<int>(result));
    else
        Platform::Print("NetworkingClient: announced Sockets capability to %llu (cache generation %llu, revision %llu)\n",
            m_serverSteamId.load(), m_cacheSyncId.generation, m_cacheRevision);
    m_socketsProbe.AllowIncoming(true);
}

void NetworkingClient::ApplyTicketChanges()
{
    auto [changes, batchSeq] = DetachTicketChanges();
    ApplyDetachedTicketChanges(batchSeq, std::move(changes));
}

std::pair<std::vector<std::pair<uint32_t, std::vector<uint8_t>>>, uint64_t> NetworkingClient::DetachTicketChanges()
{
    std::lock_guard lock{ m_ticketMutex };
    std::pair<std::vector<std::pair<uint32_t, std::vector<uint8_t>>>, uint64_t> out;
    out.first.swap(m_ticketChanges);
    out.second = m_ticketChangeSeq;
    return out;
}

void NetworkingClient::ApplyDetachedTicketChanges(uint64_t batchSeq,
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> &&changes)
{
    for (auto &[handle, ticket] : changes)
    {
        RemoveTicket(handle);
        if (!ticket.empty()) m_tickets[handle].buffer = std::move(ticket);
    }
    if (!changes.empty()) m_socketsProbe.AllowIncoming(!m_tickets.empty());
    // Only acknowledge cancellations queued at or before this batch was detached.
    // A cancellation posted after the detach keeps the gate closed until its
    // own removal is applied.
    std::lock_guard lock{ m_ticketMutex };
    for (auto it = m_pendingCancellations.begin(); it != m_pendingCancellations.end();)
    {
        if (it->second <= batchSeq) it = m_pendingCancellations.erase(it);
        else ++it;
    }
    RefreshRevocationGateLocked();
}

void NetworkingClient::PublishServer(uint64_t steamId)
{
    // Publish and reconcile the gate in one critical section, so a cancellation
    // recorded before or during this handshake is already gating before any
    // caller can send to steamId.
    std::lock_guard lock{ m_ticketMutex };
    m_serverSteamId.store(steamId, std::memory_order_release);
    RefreshRevocationGateLocked();
}

void NetworkingClient::RefreshRevocationGateLocked()
{
    const uint64_t server = m_serverSteamId.load(std::memory_order_acquire);
    bool blocked = false;
    for (const auto &[handle, seq] : m_pendingCancellations)
    {
        const auto peer = m_ticketPeers.find(handle);
        const uint64_t bound = (peer != m_ticketPeers.end()) ? peer->second : 0;
        // While no server is published yet, a cancellation of a ticket already
        // bound to some server pre-arms the gate for that binding.
        if (server ? (bound == server) : (bound != 0))
        {
            blocked = true;
            break;
        }
    }
    m_ticketRevocationPending.store(blocked, std::memory_order_release);
}

void NetworkingClient::Tick(SharedGC &gc)
{
    if (!m_socketsProbe.SyncEnabled()) return m_socketsProbe.Tick();
    m_socketsProbe.Tick();
    // Never hold m_stateMutex across the SDK RunCallbacks pump. Keep pump and
    // client state locking strictly separate so neither thread can invert them.
    std::lock_guard lock{ m_stateMutex };
    ApplyTicketChanges();
    const auto now = std::chrono::steady_clock::now();
    if (std::exchange(m_clearGCContext, false))
        gc.PostToGC(GCEvent::SOCacheRequest, 0, nullptr, 0, m_gcEventGeneration);
    for (const auto &event : m_socketsProbe.Drain())
    {
        const auto size = static_cast<uint32_t>(event.payload.size());
        GCMessageRead message{ 0, event.payload.data(), size };
        if (!message.IsValid()) continue;
        if (message.TypeMasked() == k_EMsgNetworkConnect)
        {
            HandleMessage(&gc, event.peer, message, now);
            continue;
        }
        if (!m_socketsProbe.Bound() || event.peer != m_serverSteamId) continue;
        if (!HandleMessage(&gc, event.peer, message, now) && message.IsProtobuf())
            gc.PostToGC(GCEvent::NetMessage, event.peer, event.payload.data(), size, m_gcEventGeneration);
    }
    if (std::exchange(m_refreshMusicKitState, false))
        gc.PostToGC(GCEvent::RefreshMusicKitState, m_serverSteamId.load(), nullptr, 0, m_gcEventGeneration);
    m_backoff.Refill(now);
    Pump(now);
}

bool NetworkingClient::RouteNetMessage(const EventData &event)
{
    // Only claim the event when this session is actually served by Sockets.
    // An upgrade-mode client keeps feeding Messages until the dial succeeds.
    if (!m_socketsProbe.SyncEnabled()) return false;
    if (UseSockets() && m_hostQueuedNetMessages.load(std::memory_order_acquire) == 0)
    {
        SendHostEvent(event);
        return true;
    }
    // Events are already waiting in the host queue. Route this one behind
    // them so a switch to Sockets cannot deliver a delta before the snapshot
    // that the worker produced a moment earlier.
    m_hostQueuedNetMessages.fetch_add(1, std::memory_order_release);
    return false;
}

void NetworkingClient::SetNetworkingMessages(ISteamNetworkingMessages *networkingMessages)
{
    assert(networkingMessages);
    m_networkingMessages = networkingMessages;
}

void NetworkingClient::Update(ClientGC *gc, std::chrono::steady_clock::time_point now)
{
    if (m_socketsProbe.ForcedSync()) return;
    std::unique_lock<std::recursive_mutex> lock{ m_stateMutex, std::defer_lock };
    if (m_socketsProbe.SyncEnabled()) lock.lock();
    if (m_clearGCContext && gc)
    {
        gc->PostToGC(GCEvent::SOCacheRequest, 0, nullptr, 0, m_gcEventGeneration);
        m_clearGCContext = false;
    }
    if (m_tickets.empty() && !m_serverSteamId) return;
    SteamNetworkingMessage_t *message;
    while (m_networkingMessages.load()->ReceiveMessagesOnChannel(NetMessageChannel, &message, 1))
    {
        if (message->m_cbSize >= 0)
            HandleIncomingMessage(gc, message->m_identityPeer.GetSteamID64(), message->GetData(),
                message->GetSize(), now);
        message->Release();
    }
    if (gc && std::exchange(m_refreshMusicKitState, false))
        gc->PostToGC(GCEvent::RefreshMusicKitState, m_serverSteamId.load(), nullptr, 0, m_gcEventGeneration);
    m_backoff.Refill(now);
    Pump(now);
    FlushOrdinary(now);
}

void NetworkingClient::HandleIncomingMessage(ClientGC *gc, uint64_t steamId, const void *data, uint32_t size,
    std::chrono::steady_clock::time_point now)
{
    if (m_socketsProbe.ForcedSync() || size > InventorySync::MaxPacketBytes) return;
    std::unique_lock<std::recursive_mutex> lock{ m_stateMutex, std::defer_lock };
    if (m_socketsProbe.SyncEnabled()) lock.lock();
    GCMessageRead message{ 0, data, size };
    if (!message.IsValid()) return;
    if (HandleMessage(gc, steamId, message, now)) return;
    if (gc && m_serverSteamId && steamId == m_serverSteamId)
        gc->PostToGC(GCEvent::NetMessage, steamId, data, size, m_gcEventGeneration);
}

bool NetworkingClient::HandleMessage(SharedGC *gc, uint64_t steamId, GCMessageRead &message,
    std::chrono::steady_clock::time_point now)
{
    if (message.IsProtobuf()) return false;
    if (message.TypeUnmasked() == k_EMsgNetworkConnect)
    {
        uint32_t ticketSize = message.ReadUint32();
        const void *ticket = message.ReadData(ticketSize);
        if (!message.IsValid() || !ticketSize) return true;
        InventorySync::ConnectExtension connect;
        auto extension = InventorySync::ReadConnectExtension(message, connect);
        if (extension == InventorySync::ExtensionResult::Malformed) return true;
        // Forced sync has no Messages fallback, so a peer that cannot speak v2
        // must not be half-upgraded. Upgrade mode accepts v1 and stays on
        // Messages for that peer.
        if (m_socketsProbe.ForcedSync() && extension != InventorySync::ExtensionResult::Supported) return true;
        auto id = connect.id;
        bool validTicket = false;
        for (auto &[handle, auth] : m_tickets)
        {
            if (auth.buffer.size() == ticketSize && !memcmp(auth.buffer.data(), ticket, ticketSize))
            {
                if (m_socketsProbe.SyncEnabled() && auth.steamId && auth.steamId != steamId) return true;
                auth.steamId = steamId;
                {
                    std::lock_guard lock{ m_ticketMutex };
                    m_ticketPeers[handle] = steamId;
                    RefreshRevocationGateLocked();
                }
                validTicket = true;
                break;
            }
        }
        if (!validTicket) return true;
        if (extension != InventorySync::ExtensionResult::Supported) id = {};
        if (steamId == m_serverSteamId && m_cacheSyncId.IsValid())
        {
            // Once negotiated, neither a delayed legacy packet nor an old epoch may
            // replace this baseline. A repeated handshake is not a new snapshot.
            if (!id.IsValid() || m_retiredInstances.contains(id.instance)
                || (id.instance == m_cacheSyncId.instance && id.generation < m_cacheSyncId.generation)) return true;
            if (id == m_cacheSyncId)
            {
                if (m_socketsProbe.SyncEnabled() && !m_socketsProbe.Bound())
                {
                    m_socketsProbe.BindClient(steamId);
                    // A repeated handshake that could not bind (the connection
                    // is not up yet) must not touch the retry state. Even a
                    // successful bind keeps the budget: a repeated handshake
                    // is not a completed sync.
                    if (m_socketsProbe.Bound())
                    {
                        ++m_transportGeneration;
                        m_refreshMusicKitState = true;
                    }
                }
                if (m_cacheRevision)
                    Platform::Print("NetworkingClient: same-cache handshake from %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
                        steamId, m_transportGeneration, m_cacheSyncId.generation, m_cacheRevision);
                // A repeated Messages handshake proves the server is alive, but it is
                // not a successful sync and must not hand out fresh fast probes. A
                // Sockets redial may be observed only by the server; align with its
                // probe cadence without refilling the retry budget.
                if (m_socketsProbe.SyncEnabled())
                {
                    if (m_inFlight.empty() && !m_retryPending && !m_lastCommittedSocketsBatch.empty())
                    {
                        const auto result = SendRaw(m_lastCommittedSocketsBatch.data(),
                            static_cast<uint32_t>(m_lastCommittedSocketsBatch.size()));
                        Platform::Print("NetworkingClient: Sockets replay committed batch (transport generation %llu, cache generation %llu, revision %llu, bytes=%u, result=%d)\n",
                            m_transportGeneration, m_cacheSyncId.generation, m_cacheRevision,
                            static_cast<uint32_t>(m_lastCommittedSocketsBatch.size()), int(result));
                    }
                    m_nextSend = std::min(m_nextSend, now + FastRetryDelay);
                }
                AnnounceSockets(connect.transports);
                Pump(now);
                return true;
            }
            if (id.instance != m_cacheSyncId.instance) m_retiredInstances.insert(m_cacheSyncId.instance);
        }
        else m_retiredInstances.clear();
        ClearPending();
        // A new cache generation on the same transport is not a new login.
        if (steamId != m_serverSteamId || id.instance != m_cacheSyncId.instance) m_backoff = {};
        m_backoff.Interrupted();
        m_ordinary = {};
        m_failureRecorded = false;
        m_cacheSyncId = id;
        if (m_serverSteamId != steamId) ++m_transportGeneration;
        PublishServer(steamId);
        if (m_socketsProbe.SyncEnabled()) m_socketsProbe.BindClient(steamId);
        else NetworkingSocketsProbe::SetClientExpectedPeer(steamId);
        AnnounceSockets(connect.transports);
        ++m_gcEventGeneration;
        m_resync = false;
        m_clearGCContext = false;
        m_refreshMusicKitState = false;
        m_waitingSnapshot = id.IsValid();
        Platform::Print("NetworkingClient: %s SOCache handshake with %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
            id.IsValid() ? "versioned" : "legacy", steamId, m_transportGeneration,
            id.generation, m_cacheRevision);
        if (gc) gc->PostToGC(GCEvent::SOCacheRequest, steamId, nullptr, 0, m_gcEventGeneration);
        return true;
    }
    if (message.TypeUnmasked() == k_EMsgNetworkInventoryStatus)
    {
        InventorySync::Status status;
        if (steamId != m_serverSteamId || !InventorySync::ReadStatus(message, status)
            || !m_cacheSyncId.IsValid() || status.id != m_cacheSyncId || m_resync) return true;
        if (!status.ready)
        {
            Platform::Print("NetworkingClient: server reports missing cache (transport generation %llu, cache generation %llu, local revision %llu)\n",
                m_transportGeneration, status.id.generation, m_cacheRevision);
            if (m_cacheRevision) RequestResync("server reported a missing baseline");
            return true;
        }
        if ((m_socketsProbe.SyncEnabled() || m_socketsProbe.SingleCloseEnabled())
            && status.revision == m_cacheRevision && m_cacheRevision)
        {
            Platform::Print("NetworkingClient: received matching %s status (transport generation %llu, cache instance %llu, cache generation %llu, revision %llu)\n",
                m_socketsProbe.SyncEnabled() ? "Sockets" : "Messages", m_transportGeneration,
                m_cacheSyncId.instance, m_cacheSyncId.generation, m_cacheRevision);
        }
        if (status.revision == m_cacheRevision)
        {
            // An old status does not acknowledge an outstanding delta.
            if (m_inFlight.empty() && !m_retryPending)
            {
                m_backoff.Healthy(now);
                m_failureRecorded = false;
            }
            return true;
        }
        if (status.revision < m_cacheRevision) return true; // delayed status is not a rollback
        if (m_inFlight.empty() || status.revision != m_cacheRevision + 1)
        {
            RequestResync("server revision did not match the in-flight batch");
            return true;
        }
        m_cacheRevision = status.revision;
        InventorySync::Trace("ack", m_cacheRevision);
        if (m_socketsProbe.SyncEnabled() || m_socketsProbe.SingleCloseEnabled())
        {
            Platform::Print("NetworkingClient: received %s ACK (transport generation %llu, cache instance %llu, cache generation %llu, revision %llu)\n",
                m_socketsProbe.SyncEnabled() ? "Sockets" : "Messages", m_transportGeneration,
                m_cacheSyncId.instance, m_cacheSyncId.generation, m_cacheRevision);
            if (m_cacheRevision == 1) m_socketsProbe.ArmSingleClose(steamId);
        }
        if (UseSockets())
        {
            m_lastCommittedSocketsBatch = std::move(m_inFlight);
            // Only a new commit proves forward progress. Isolated ACK losses
            // on different revisions must not consume one outage's budget.
            m_backoff = {};
        }
        m_inFlight.clear();
        m_retryPending = false;
        m_backoff.Healthy(now);
        m_failureRecorded = false;
        m_nextSend = now;
        Pump(now);
        return true;
    }
    // Private frames never reach client.dll, including unknown/misdirected frames.
    return message.TypeUnmasked() == k_EMsgNetworkInventoryBatch
        || message.TypeUnmasked() == k_EMsgNetworkInventoryResync;
}

void NetworkingClient::ClearPending()
{
    m_pending = {};
    m_pendingBytes = 0;
    m_inFlight.clear();
    m_lastCommittedSocketsBatch.clear();
    m_cacheRevision = 0;
    m_waitingSnapshot = false;
    m_retryPending = false;
    m_nextSend = {};
}

void NetworkingClient::RequestResync(const char *reason)
{
    if (!m_cacheSyncId.IsValid() || m_resync) return;
    const auto previousRevision = m_cacheRevision;
    ClearPending();
    ++m_gcEventGeneration; // invalidate work already queued to or from ClientGC
    m_clearGCContext = true;
    m_resync = true;
    m_backoff.Interrupted();
    Platform::Print("NetworkingClient: requesting SOCache resync with %llu (transport generation %llu, cache generation %llu, previous revision %llu): %s\n",
        m_serverSteamId.load(), m_transportGeneration, m_cacheSyncId.generation, previousRevision, reason);
}

InventorySync::Batch NetworkingClient::TakePendingBatch(bool full)
{
    // Pack only work already waiting behind an ACK. One revision still names
    // one immutable envelope. Never hold the first SO to wait for more work.
    constexpr size_t MaxDeltas = 8;
    constexpr size_t MaxCombinedPayload = 16 * 1024;
    static_assert(MaxDeltas <= InventorySync::MaxMessages);
    static_assert(MaxCombinedPayload + MaxDeltas * sizeof(uint32_t) + 128 <= InventorySync::MaxPacketBytes);
    InventorySync::Batch batch{ m_cacheSyncId, m_cacheRevision, m_cacheRevision + 1, full, {} };
    size_t bytes = 0;
    while (!m_pending.empty() && batch.messages.size() < MaxDeltas)
    {
        auto &next = m_pending.front();
        if (!batch.messages.empty())
        {
            // A large single update is already checked by SendHostEvent. Send
            // it alone; a snapshot or a direct music-kit frame is a FIFO barrier.
            if (!m_batchDeltas || full || bytes + next.size() > MaxCombinedPayload) break;
            GCMessageRead inner{ 0, next.data(), static_cast<uint32_t>(next.size()) };
            if (!inner.IsProtobuf() || inner.TypeUnmasked() == k_ESOMsg_CacheSubscribed) break;
        }
        bytes += next.size();
        m_pendingBytes -= next.size();
        batch.messages.push_back(std::move(next));
        m_pending.pop();
    }
    return batch;
}

void NetworkingClient::Pump(std::chrono::steady_clock::time_point now)
{
    if (!m_serverSteamId || !m_cacheSyncId.IsValid() || now < m_nextSend) return;
    if (m_ticketRevocationPending.load(std::memory_order_acquire)) return;
    if (UseSockets() && !m_socketsProbe.Bound()) return;
    auto send = [&](const void *data, uint32_t size)
    {
        const bool firstBatchSend = UseSockets() && !m_retryPending && !m_inFlight.empty();
        if (m_retryPending) m_backoff.Retried();
        const auto result = SendRaw(data, size);
        if (result != k_EResultOK) m_backoff.Interrupted();
        m_retryPending = true;
        // One early replay for a small, accepted Sockets envelope. Never
        // accelerate a saturated SDK send queue, a resync, a Messages fallback,
        // or repeated silence after the first retry.
        const auto delay = firstBatchSend && result == k_EResultOK && size <= 16 * 1024
            ? NetRetry::Jitter(std::chrono::milliseconds{ 600 }, RetrySeed(), 1)
            : m_backoff.Delay(RetrySeed());
        m_nextSend = now + delay;
        return result;
    };
    if (m_resync)
    {
        auto request = InventorySync::BuildResyncRequest(m_cacheSyncId);
        send(request.Data(), request.Size());
        return;
    }
    if (m_inFlight.empty())
    {
        while (m_inFlight.empty())
        {
            if (m_pending.empty()) return;
            auto &payload = m_pending.front();
            GCMessageRead inner{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
            if (!inner.IsProtobuf() && inner.TypeUnmasked() == k_EMsgNetworkMusicKitMVPState)
            {
                // Keep the legacy private frame, but send it only after earlier SO batches commit.
                if (send(payload.data(), static_cast<uint32_t>(payload.size())) != k_EResultOK) return;
                m_pendingBytes -= payload.size();
                m_pending.pop();
                m_retryPending = false; // Direct state has no ACK.
                m_nextSend = now;
                continue;
            }
            auto batch = TakePendingBatch(inner.TypeUnmasked() == k_ESOMsg_CacheSubscribed);
            auto message = InventorySync::BuildBatch(batch);
            const auto *bytes = static_cast<const uint8_t *>(message.Data());
            m_inFlight.assign(bytes, bytes + message.Size());
        }
    }
    InventorySync::Trace("send", m_cacheRevision + 1, m_inFlight.size());
    const auto result = send(m_inFlight.data(), static_cast<uint32_t>(m_inFlight.size()));
    if (m_socketsProbe.SyncEnabled())
        Platform::Print("NetworkingClient: Sockets batch generation=%llu revision=%llu bytes=%u paused=%d result=%d\n",
            m_cacheSyncId.generation, m_cacheRevision + 1, static_cast<uint32_t>(m_inFlight.size()),
            int(m_socketsProbe.NormalCallbacksPaused()), int(result));
}

void NetworkingClient::SendHostEvent(const EventData &event, std::chrono::steady_clock::time_point now)
{
    std::unique_lock<std::recursive_mutex> lock{ m_stateMutex, std::defer_lock };
    if (m_socketsProbe.SyncEnabled())
    {
        // Release the backlog slot only after taking the state lock. If we
        // decremented first, a worker event could see an empty backlog, route
        // directly and be handled before this older event.
        lock.lock();
        auto queued = m_hostQueuedNetMessages.load(std::memory_order_acquire);
        while (queued &&
            !m_hostQueuedNetMessages.compare_exchange_weak(queued, queued - 1,
                std::memory_order_acq_rel))
        {
        }
    }
    // A cancelled event routed through the host queue still releases its
    // backlog slot above, so reauthorization cannot leave direct routing
    // permanently disabled.
    if (m_ticketRevocationPending.load(std::memory_order_acquire)) return;
    if (!m_serverSteamId || event.id != m_serverSteamId || event.generation != m_gcEventGeneration) return;
    GCMessageRead message{ 0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()) };
    if (!message.IsValid()) return;
    const bool isSOCache = message.IsProtobuf() && InventorySync::IsSOCacheMessage(message.TypeUnmasked());
    const bool isMusicKitState = !message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkMusicKitMVPState;
    if (!m_cacheSyncId.IsValid() || (!isSOCache && !isMusicKitState))
    {
        SendMessage(event.buffer.data(), static_cast<uint32_t>(event.buffer.size()), now);
        return;
    }
    if (m_resync) return;
    if (message.TypeUnmasked() == k_ESOMsg_CacheSubscribed)
    {
        if (!m_waitingSnapshot) { RequestResync("unexpected full snapshot"); return; }
        m_waitingSnapshot = false;
    }
    else if (m_waitingSnapshot) return;
    // Keep a single in-flight envelope and a bounded FIFO. Every emitted SO retains
    // its exact order; ACK loss replays only the envelope, not the game operation.
    if (event.buffer.size() > InventorySync::MaxPacketBytes - 128
        || m_pendingBytes + event.buffer.size() > InventorySync::MaxPendingBytes
        || m_cacheRevision == UINT64_MAX)
    {
        RequestResync("pending sync exceeded its limits");
        return;
    }
    if (isSOCache) InventorySync::Trace("enqueue", 0, event.buffer.size(), message.TypeUnmasked());
    if (isSOCache && message.TypeUnmasked() == k_ESOMsg_CacheSubscribed)
        InventorySync::TraceLoadout("enqueue", event.buffer.data(), static_cast<uint32_t>(event.buffer.size()));
    m_pending.push(event.buffer);
    m_pendingBytes += event.buffer.size();
    Pump(now);
}

EResult NetworkingClient::SendRaw(const void *data, uint32_t size, int flags, bool overMessages)
{
    if (!m_serverSteamId) return k_EResultNoConnection;
    if (m_ticketRevocationPending.load(std::memory_order_acquire)) return k_EResultNoConnection;
    if (!overMessages && UseSockets()) return m_socketsProbe.SendClient(m_serverSteamId, data, size);
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(m_serverSteamId);
    EResult result = m_networkingMessages.load()->SendMessageToUser(identity, data, size,
        flags, NetMessageChannel);
    if (result != k_EResultOK)
        Platform::Print("NetworkingClient: send to %llu failed: %d\n", m_serverSteamId.load(), static_cast<int>(result));
    return result;
}

void NetworkingClient::FlushOrdinary(std::chrono::steady_clock::time_point now)
{
    if (m_ordinary.Flush(RetrySeed(), now, [&](const void *data, uint32_t size)
    {
        return SendRaw(data, size, NetMessageSendFlags) == k_EResultOK;
    })) return;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(m_serverSteamId);
    m_networkingMessages.load()->CloseSessionWithUser(identity);
    HandleSessionFailed(m_serverSteamId);
}

void NetworkingClient::SendMessage(const void *data, uint32_t size, std::chrono::steady_clock::time_point now)
{
    if (!m_serverSteamId) return;
    if (m_ticketRevocationPending.load(std::memory_order_acquire)) return;
    std::unique_lock<std::recursive_mutex> lock{ m_stateMutex, std::defer_lock };
    if (m_socketsProbe.SyncEnabled()) lock.lock();
    if (UseSockets())
    {
        SendRaw(data, size);
        return;
    }
    m_ordinary.Push(data, size);
    FlushOrdinary(now);
}

void NetworkingClient::SetAuthTicket(uint32_t handle, const void *data, uint32_t size)
{
    if (m_socketsProbe.SyncEnabled())
    {
        std::lock_guard lock{ m_ticketMutex };
        auto &ticket = m_ticketChanges.emplace_back().second;
        m_ticketChanges.back().first = handle;
        const auto *bytes = static_cast<const uint8_t *>(data);
        if (bytes && size) ticket.assign(bytes, bytes + size);
        ++m_ticketChangeSeq;
        return;
    }
    if (m_tickets.contains(handle)) ClearAuthTicket(handle);
    auto &ticket = m_tickets[handle];
    if (size)
    {
        const auto *bytes = static_cast<const uint8_t *>(data);
        ticket.buffer.assign(bytes, bytes + size);
    }
}

void NetworkingClient::ClearAuthTicket(uint32_t handle)
{
    if (m_socketsProbe.SyncEnabled())
    {
        std::lock_guard lock{ m_ticketMutex };
        const uint64_t seq = ++m_ticketChangeSeq;
        m_ticketChanges.push_back({ handle, {} });
        m_pendingCancellations[handle] = seq;
        RefreshRevocationGateLocked();
        return;
    }
    RemoveTicket(handle);
}

void NetworkingClient::RemoveTicket(uint32_t handle)
{
    auto it = m_tickets.find(handle);
    if (it == m_tickets.end()) return;
    if (it->second.steamId)
    {
        SteamNetworkingIdentity identity;
        identity.SetSteamID64(it->second.steamId);
        if (!m_socketsProbe.SyncEnabled()) m_networkingMessages.load()->CloseChannelWithUser(identity, NetMessageChannel);
        if (it->second.steamId == m_serverSteamId)
        {
            m_serverSteamId = 0;
            m_cacheSyncId = {};
            m_retiredInstances.clear();
            ClearPending();
            m_backoff = {};
            m_ordinary = {};
            ++m_gcEventGeneration;
            m_clearGCContext = true;
            m_refreshMusicKitState = false;
            m_resync = false;
            if (m_socketsProbe.SyncEnabled()) m_socketsProbe.CloseClient();
            else NetworkingSocketsProbe::SetClientExpectedPeer(0);
        }
    }
    {
        std::lock_guard lock{ m_ticketMutex };
        m_ticketPeers.erase(handle);
    }
    m_tickets.erase(it);
}

void NetworkingClient::HandleSessionFailed(uint64_t steamId)
{
    if (m_socketsProbe.ForcedSync() || !steamId || steamId != m_serverSteamId) return;
    std::lock_guard lock{ m_stateMutex };

    ++m_transportGeneration;
    // A failure never refills the retry budget or moves the next probe earlier.
    // It only ends the stability window that was earning credits back.
    m_backoff.Interrupted();
    if (!m_failureRecorded)
    {
        m_failureRecorded = true;
        m_refreshMusicKitState = true;
    }
    Platform::Print("NetworkingClient: transport failed for %llu (transport generation %llu, cache generation %llu, revision %llu); retaining pending sync state\n",
        steamId, m_transportGeneration, m_cacheSyncId.generation, m_cacheRevision);
}

void NetworkingClient::OnSessionRequest(SteamNetworkingMessagesSessionRequest_t *param)
{
    // Upgrade mode keeps serving inventory over Messages until Sockets is
    // actually bound (and falls back to Messages afterwards). Only forced sync
    // refuses Messages sessions. Previously SyncEnabled() also matched upgrade
    // mode, so a probe-enabled client never accepted the server's Messages
    // bootstrap and every session died with "App did not respond".
    if (!m_socketsProbe.ForcedSync() && param->m_identityRemote.GetSteamID().BGameServerAccount())
        m_networkingMessages.load()->AcceptSessionWithUser(param->m_identityRemote);
}

void NetworkingClient::OnSessionFailed(SteamNetworkingMessagesSessionFailed_t *param)
{
    Platform::Print("NetworkingClient::OnSessionFailed: %s\n", param->m_info.m_szEndDebug);
    HandleSessionFailed(param->m_info.m_identityRemote.GetSteamID64());
}
