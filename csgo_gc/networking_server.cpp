#include "stdafx.h"
#include "networking_server.h"
#include "gc_shared.h"
#include "inventory_sync_trace.h"
#include <utility>

constexpr std::chrono::seconds StatusIdleDelay{ 60 };
// Bound bursts when several lanes have accumulated credit during an idle period.
constexpr unsigned MaxProbesPerUpdate = 2;

constexpr uint32_t MaxConnectAttempts = 6;
// The provisional client socket waits 10 s for CONNECT. Probe at 0, 2 and 6 s;
// an idle, already bound client need not send any inventory in response.
constexpr uint32_t MaxSocketRecoveryAttempts = 3;
constexpr std::chrono::seconds ConnectRetryIdleDelay{ 60 };

static std::chrono::seconds ConnectRetryDelay(uint32_t attempts)
{
    std::chrono::seconds delay{ 2 };
    for (uint32_t i = 1; i < attempts && delay < std::chrono::seconds{ 30 }; ++i)
        delay *= 2;
    return std::min(delay, std::chrono::seconds{ 30 });
}

static uint64_t NewInstanceId()
{
    std::random_device random;
    uint64_t value = (uint64_t{ random() } << 32) | random();
    return value ? value : 1;
}

NetworkingServer::NetworkingServer(ISteamNetworkingMessages *networkingMessages,
    ISteamNetworkingSockets *sockets, ISteamNetworkingUtils *utils,
    bool probeEnabled, uint32_t pauseCallbacksMs, bool singleClose, uint32_t redialDelayMs, bool sync,
    bool upgrade)
    : m_networkingMessages{ networkingMessages }
    , m_instance{ NewInstanceId() }
    , m_sessionRequest{ this, &NetworkingServer::OnSessionRequest }
    , m_sessionFailed{ this, &NetworkingServer::OnSessionFailed }
{
    m_socketsProbe.Configure(sockets, utils, probeEnabled, pauseCallbacksMs, singleClose, redialDelayMs, sync, upgrade);
    if (m_socketsProbe.SyncEnabled())
    {
        const auto &fault = GetConfig().m_networkingSocketsProbeDeltaFault;
        if (fault == "before_validation") m_deltaFault = DeltaFault::BeforeValidation;
        else if (fault == "drop_ack") m_deltaFault = DeltaFault::DropAck;
        else if (fault == "before_ack") m_deltaFault = DeltaFault::BeforeAck;
        m_deltaFaultCount = std::min(GetConfig().m_networkingSocketsProbeDeltaFaultCount, 32u);
    }
}

uint64_t NetworkingServer::TransportGeneration(uint64_t steamId) const
{
    auto it = m_clients.find(steamId);
    return it == m_clients.end() ? 0 : it->second.transportGeneration;
}

uint64_t NetworkingServer::CacheGeneration(uint64_t steamId) const
{
    return CacheSyncId(steamId).generation;
}

InventorySync::SyncId NetworkingServer::CacheSyncId(uint64_t steamId) const
{
    auto it = m_clients.find(steamId);
    return it == m_clients.end() ? InventorySync::SyncId{} : it->second.cacheSyncId;
}

uint64_t NetworkingServer::CacheRevision(uint64_t steamId) const
{
    auto it = m_clients.find(steamId);
    return it == m_clients.end() ? 0 : it->second.cacheRevision;
}

bool NetworkingServer::CacheReady(uint64_t steamId) const
{
    auto it = m_clients.find(steamId);
    return it != m_clients.end() && it->second.cacheReady;
}

void NetworkingServer::ReceiveMessages(SharedGC &gc)
{
    if (m_clients.empty() || m_socketsProbe.ForcedSync()) return;

    // Poll Steam once per callback, even when the channel stays busy. Leave
    // excess messages queued in Steam rather than holding them across frames.
    SteamNetworkingMessage_t *messages[32];
    const int count = m_steamTrace.Measure(Op::Receive, 0, [&]
        { return m_networkingMessages->ReceiveMessagesOnChannel(NetMessageChannel, messages, std::size(messages)); });
    for (int i = 0; i < count; ++i)
    {
        auto *message = messages[i];
        const auto peer = message->m_identityPeer.GetSteamID64();
        const int size = message->m_cbSize;
        if (size >= 0 && HandleIncomingMessage(peer, message->GetData(), static_cast<uint32_t>(size)))
            gc.PostToGC(GCEvent::NetMessage, peer, message->GetData(), static_cast<uint32_t>(size), CacheGeneration(peer));
        message->Release();
    }
}

void NetworkingServer::DrainSockets(SharedGC &gc)
{
    if (!m_socketsProbe.SyncEnabled()) return;
    using Type = NetworkingSocketsProbe::EventType;
    for (const auto &event : m_socketsProbe.Drain())
    {
        const auto it = m_clients.find(event.peer);
        if (it == m_clients.end() || it->second.authEpoch != event.epoch) continue;
        auto &session = it->second;
        if (event.type == Type::Connected)
        {
            const auto now = std::chrono::steady_clock::now();
            session.socket = event.handle;
            session.connectAttempts = 0;
            if (!m_socketsProbe.ForcedSync()) session.transport = Transport::Sockets;
            session.transportRecoveryPending = session.cacheReady;
            SendConnectMessage(event.peer, session, now);
            continue;
        }
        if (event.type == Type::Closed)
        {
            // A bound socket closes by handle. A dial that fails before
            // Connected publishes a Closed for a handle the session never
            // stored (including handle 0 when ConnectP2P itself failed); accept
            // that only for the attempt that is still pending, so a closure
            // from a retired attempt cannot release a newer offer slot.
            const bool boundClose = session.socket != 0 && event.handle == session.socket;
            const bool pendingUpgradeDial = m_socketsProbe.UpgradeEnabled()
                && session.socket == 0 && session.socketsRequested
                && event.attempt == session.dialAttempt;
            if (!boundClose && !pendingUpgradeDial) continue;
            session.socket = 0;
            session.transportGeneration = ++m_nextTransportGeneration;
            if (!m_socketsProbe.ForcedSync())
            {
                // A failed socket is not a cache failure. Fall back to Messages
                // and let this peer offer an upgrade again later.
                session.transport = Transport::Messages;
                session.connectAttempts = 0;
                session.socketsRequested = false;
                // A ready cache would otherwise skip CONNECT entirely, leaving
                // any earlier Messages-side ordinary gate closed. Make one
                // Messages CONNECT due so a healthy ACK can reopen it.
                session.transportRecoveryPending = session.cacheReady;
                session.nextConnect = std::chrono::steady_clock::now();
                Platform::Print("NetworkingServer: %llu fell back to Messages after losing its Sockets session (cache generation %llu, revision %llu)\n",
                    event.peer, session.cacheSyncId.generation, session.cacheRevision);
            }
            continue;
        }
        if (event.handle != session.socket) continue;
        // While a session is served over Sockets, Messages can still carry a
        // stale Ready announcement. Never accept it on the same socket.
        const auto size = static_cast<uint32_t>(event.payload.size());
        GCMessageRead message{ 0, event.payload.data(), size };
        if (!message.IsValid()) continue;
        if (message.TypeMasked() == k_EMsgNetworkInventoryBatch && !session.cacheReady
            && !m_droppedSnapshot && GetConfig().m_networkingSocketsProbeDropFirstSnapshot)
        {
            InventorySync::Batch batch;
            if (InventorySync::ReadBatch(message, batch) && batch.id == session.cacheSyncId && batch.full)
            {
                m_droppedSnapshot = true;
                Platform::Print("NetworkingServer: dropping first Sockets snapshot before validation handle=%u generation=%llu revision=%llu\n",
                    event.handle, session.cacheSyncId.generation, session.cacheRevision);
                InterruptSocket(event.peer, session);
                continue;
            }
        }
        if (HandleIncomingMessage(event.peer, event.payload.data(), size))
            gc.PostToGC(GCEvent::NetMessage, event.peer, event.payload.data(), size, session.cacheSyncId.generation);
    }
}

void NetworkingServer::InterruptSocket(uint64_t steamId, ClientSession &session)
{
    m_socketsProbe.Interrupt(steamId, session.socket);
    session.socket = 0;
    session.transportGeneration = ++m_nextTransportGeneration;
    if (!m_socketsProbe.ForcedSync())
    {
        // The socket is already marked dead locally; route control and status
        // replies over Messages immediately instead of queueing them to handle 0
        // until the peer's close event arrives.
        session.transport = Transport::Messages;
        session.socketsRequested = false;
    }
}

bool NetworkingServer::InjectDeltaFault(uint64_t steamId, ClientSession &session,
    uint64_t revision, bool beforeValidation)
{
    // Fault consecutive deltas once each, never their retries or a duplicate ACK.
    if (m_deltaFault == DeltaFault::None || beforeValidation != (m_deltaFault == DeltaFault::BeforeValidation)
        || !session.socket || session.injectedDeltaFaults >= m_deltaFaultCount
        || revision != 2u + session.injectedDeltaFaults) return false;
    ++session.injectedDeltaFaults;
    Platform::Print("NetworkingServer: Sockets delta fault=%s revision=%llu\n",
        beforeValidation ? "before_validation" : m_deltaFault == DeltaFault::DropAck ? "drop_ack" : "before_ack",
        static_cast<unsigned long long>(revision));
    if (m_deltaFault == DeltaFault::DropAck)
        session.nextStatus = std::chrono::steady_clock::now() + StatusIdleDelay;
    else
        InterruptSocket(steamId, session);
    return true;
}

bool NetworkingServer::ReceiveMessage(SteamNetworkingMessage_t *&message)
{
    if (m_socketsProbe.ForcedSync()) return false;
    // A dropped/internal message must not stop polling other peers on the channel.
    while (m_networkingMessages->ReceiveMessagesOnChannel(NetMessageChannel, &message, 1))
    {
        if (message->m_cbSize >= 0 && HandleIncomingMessage(message->m_identityPeer.GetSteamID64(),
            message->GetData(), static_cast<uint32_t>(message->GetSize()))) return true;
        message->Release();
    }
    return false;
}

bool NetworkingServer::HandleIncomingMessage(uint64_t steamId, const void *data, uint32_t size)
{
    auto it = m_clients.find(steamId);
    if (it == m_clients.end() || (!m_socketsProbe.SyncEnabled() && !it->second.sentProbe)
        || size > InventorySync::MaxPacketBytes) return false;
    auto &session = it->second;
    GCMessageRead message{ 0, data, size };
    if (!message.IsValid()) return false;
    if (!message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkSocketsReady)
    {
        InventorySync::SyncId id;
        uint32_t transports = 0;
        if (!InventorySync::ReadSocketsReady(message, id, transports)) return false;
        // Only a peer that named the current cache generation may be dialled.
        // This arrives over Messages, so an older client never sends it and
        // simply keeps receiving inventory the way it does today.
        if (!m_socketsProbe.UpgradeEnabled() || id != session.cacheSyncId
            || !(transports & InventorySync::TransportSockets) || session.socket || session.socketsRequested)
            return false;
        session.socketsRequested = true;
        ++session.dialAttempt;
        m_socketsProbe.ConnectToClient(steamId, session.authEpoch, session.dialAttempt);
        Platform::Print("NetworkingServer: %llu offered Sockets transport (cache generation %llu, revision %llu); dialling\n",
            steamId, session.cacheSyncId.generation, session.cacheRevision);
        return false;
    }
    if (!message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkInventoryResync)
    {
        InventorySync::SyncId id;
        const bool valid = InventorySync::ReadResyncRequest(message, id);
        const auto now = std::chrono::steady_clock::now();
        if (valid && id == session.cacheSyncId && now >= session.nextResync)
        {
            InvalidateCache(steamId, session, "client requested resync");
            session.nextResync = now + std::chrono::seconds{ 2 };
            session.lane = NetRetry::TidalBudget::Lane::Resync;
            session.nextConnect = now;
            session.deferProbe = true;
        }
        else if (valid && id.instance == session.cacheSyncId.instance && id.generation <= session.cacheSyncId.generation
            && session.cacheReady && !session.repeatConnect && now >= session.nextConnect)
        {
            // An older request can still need a single reply after our cache is
            // ready. Coalesce duplicates without moving the deadline again.
            session.repeatConnect = true;
            session.deferProbe = true;
        }
        return false;
    }
    if (!message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkInventoryBatch)
    {
        InventorySync::Batch batch;
        if (!InventorySync::ReadBatch(message, batch) || batch.id != session.cacheSyncId
            || session.protocol == Protocol::Legacy) return false;
        if (session.cacheReady && batch.revision <= session.cacheRevision)
        {
            InventorySync::Trace("duplicate", batch.revision, size);
            // A replay over the new Sockets connection shows the peer can send
            // inventory again. Messages keeps its own recovery state here.
            if (m_socketsProbe.SyncEnabled() && UseSockets(session)) session.transportRecoveryPending = false;
            SendStatus(steamId, session, StatusKind::BatchAck);
            return false;
        }
        if ((!session.cacheReady && !batch.full)
            || (session.cacheReady && batch.baseRevision != session.cacheRevision))
        {
            InvalidateCache(steamId, session, "missing baseline or revision gap");
            session.lane = NetRetry::TidalBudget::Lane::Resync;
            session.nextConnect = std::chrono::steady_clock::now();
            session.deferProbe = true;
            return false;
        }
        InventorySync::Trace("receive", batch.revision, size);
        if (!batch.full && InjectDeltaFault(steamId, session, batch.revision, true)) return false;
        // A batch for the current baseline shows that the peer can send again.
        // Do not probe while the worker validates it; SendStatus restores the
        // recovery state if the committed ACK cannot be queued.
        session.transportRecoveryPending = false;
        return true;
    }
    if (message.IsProtobuf() && InventorySync::IsSOCacheMessage(message.TypeUnmasked()))
    {
        if (m_socketsProbe.ForcedSync() || session.protocol == Protocol::Versioned) return false;
        if (message.TypeUnmasked() == k_ESOMsg_CacheSubscribed)
            session.legacySnapshotReceived = true;
        // The worker and host preserve receive order. Early deltas can be
        // validated now, but only a committed snapshot lets them reach the game.
        if (!session.cacheReady && !session.legacySnapshotReceived) return false;
    }
    return true;
}

EResult NetworkingServer::SendToUser(Op op, uint64_t steamId, const void *data, uint32_t size, int flags)
{
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    auto &entry = m_steamTrace.Begin(op, steamId);
    EResult result = m_networkingMessages->SendMessageToUser(identity, data, size, flags, NetMessageChannel);
    m_steamTrace.Finish(entry, result);
    if (result != k_EResultOK)
        Platform::Print("SendMessageToUser failed for %llu: %d (%s elapsed_us=%lld)\n",
            static_cast<unsigned long long>(steamId), static_cast<int>(result), entry.operation,
            static_cast<long long>(entry.elapsedUs));
    return result;
}

void NetworkingServer::CloseSession(uint64_t steamId)
{
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    m_steamTrace.Measure(Op::CloseSession, steamId, [&] { return m_networkingMessages->CloseSessionWithUser(identity); });
}

void NetworkingServer::InvalidateCache(uint64_t steamId, ClientSession &session, const char *reason)
{
    const auto previous = session.cacheSyncId.generation;
    const auto revision = session.cacheRevision;
    session.cacheSyncId = { m_instance, ++m_nextCacheGeneration };
    session.cacheReady = false;
    session.transportRecoveryPending = false;
    session.repeatConnect = false;
    session.allowOrdinary = false;
    session.legacySnapshotReceived = false;
    session.cacheRevision = 0;
    session.connectAttempts = 0;
    if (m_socketsProbe.ForcedSync())
        session.nextConnect = std::chrono::steady_clock::now();
    session.backoff.Interrupted();
    session.ordinary = {};
    Platform::Print("NetworkingServer: %s for %llu (transport generation %llu, cache generation %llu -> %llu, previous revision %llu)\n",
        reason, steamId, session.transportGeneration, previous, session.cacheSyncId.generation, revision);
    // Preserve a negotiated protocol until EndAuthSession; never silently downgrade.
}

void NetworkingServer::MarkHealthy(ClientSession &session, std::chrono::steady_clock::time_point now)
{
    session.transportRecoveryPending = false;
    session.repeatConnect = false;
    session.allowOrdinary = true;
    session.expeditedProbe = false;
    session.backoff.Healthy(now);
}

EResult NetworkingServer::SendControl(uint64_t steamId, const ClientSession &session, const GCMessageWrite &message)
{
    if (UseSockets(session))
        // Handshake and status are small control frames. Queue them ahead of
        // any inventory payload so a large batch cannot delay the reply that
        // unblocks it.
        return m_socketsProbe.QueueSend(steamId, session.socket, message.Data(), message.Size(), true);
    return SendToUser(Op::Status, steamId, message.Data(), message.Size(), NetMessageHandshakeSendFlags);
}

void NetworkingServer::SendConnectMessage(uint64_t steamId, ClientSession &session,
    std::chrono::steady_clock::time_point now)
{
    GCMessageWrite message{ k_EMsgNetworkConnect };
    message.WriteUint32(static_cast<uint32_t>(session.ticket.size()));
    if (!session.ticket.empty())
        message.WriteData(session.ticket.data(), static_cast<uint32_t>(session.ticket.size()));
    InventorySync::WriteConnectExtension(message, session.cacheSyncId,
        m_socketsProbe.SyncEnabled()
            ? InventorySync::TransportMessages | InventorySync::TransportSockets
            : InventorySync::TransportMessages);
    if (UseSockets(session))
    {
        EResult result = SendControl(steamId, session, message);
        InventorySync::TraceTransport("connect_queued", static_cast<int>(result));
        if (session.transportRecoveryPending && result == k_EResultOK)
        {
            // Queueing CONNECT does not mean the client bound this socket. Repeat
            // the retained revision with each probe, always after the handshake.
            SendStatus(steamId, session, StatusKind::Scheduled, now);
            Platform::Print("NetworkingServer: queued transport recovery handshake for %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
                steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
        }
        if (!session.cacheReady && session.connectAttempts == 0)
            Platform::Print("NetworkingServer: requesting full SOCache from %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
                steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
        else if (!session.cacheReady && session.connectAttempts == MaxConnectAttempts - 1)
            Platform::Print("NetworkingServer: %llu exhausted fast probes (transport generation %llu); continuing every 60s\n",
                steamId, session.transportGeneration);
        if (session.connectAttempts < MaxConnectAttempts) ++session.connectAttempts;
        if (session.transportRecoveryPending && session.connectAttempts >= MaxSocketRecoveryAttempts)
        {
            session.transportRecoveryPending = false;
            Platform::Print("NetworkingServer: %llu exhausted transport recovery probes; retaining cache generation %llu\n",
                steamId, session.cacheSyncId.generation);
        }
        session.nextConnect = now + (session.connectAttempts >= MaxConnectAttempts
            ? ConnectRetryIdleDelay : ConnectRetryDelay(session.connectAttempts));
        return;
    }
    // Only a scheduled retry may restart a broken session. A first send can
    // still create a new session implicitly with ordinary Reliable flags.
    const int flags = session.sentProbe ? NetMessageHandshakeSendFlags : NetMessageSendFlags;
    EResult result = SendToUser(Op::Connect, steamId, message.Data(), message.Size(), flags);
    session.allowOrdinary = result == k_EResultOK;
    if (result != k_EResultOK)
    {
        // A stalled host may have skipped the previous probe's status pass.
        // Do not let that stale status reopen a session after a failed retry.
        session.nextStatus = NetRetry::Time::max();
        if (result == k_EResultNoConnection) CloseSession(steamId);
    }
    else if (session.transportRecoveryPending)
    {
        // Steam accepted the send, but the peer may never receive the handshake.
        session.nextStatus = now;
        Platform::Print("NetworkingServer: queued transport recovery handshake for %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
            steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
    }
    if (!session.sentProbe)
        Platform::Print("NetworkingServer: requesting full SOCache from %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
            steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
    else session.backoff.Retried();
    session.sentProbe = true;
    session.repeatConnect = false;
    // Steam can accept a handshake without ever reporting delivery or failure.
    // Only the first actual send may spend a new login's reserved capacity.
    if (session.lane == NetRetry::TidalBudget::Lane::FirstConnect)
        session.lane = NetRetry::TidalBudget::Lane::Recovery;
    session.nextConnect = now + session.backoff.Delay(steamId);
    // A one-shot reply on an otherwise healthy cache has no scheduled retry.
    if (result != k_EResultOK && session.cacheReady && !session.transportRecoveryPending)
        HandleSessionFailed(steamId, now);
}

void NetworkingServer::SendStatus(uint64_t steamId, ClientSession &session, StatusKind kind,
    std::chrono::steady_clock::time_point now)
{
    auto message = InventorySync::BuildStatus({ session.cacheSyncId, session.cacheRevision, session.cacheReady });
    if (UseSockets(session))
    {
        const auto result = SendControl(steamId, session, message);
        Platform::Print("NetworkingServer: Sockets status peer=%llu handle=%u instance=%llu generation=%llu revision=%llu queue_result=%d\n",
            steamId, session.socket, session.cacheSyncId.instance, session.cacheSyncId.generation, session.cacheRevision, int(result));
        if (kind == StatusKind::BatchAck && result == k_EResultOK)
            MarkHealthy(session, now);
        session.nextStatus = now + ConnectRetryIdleDelay;
        return;
    }
    const auto result = SendToUser(Op::Status, steamId, message.Data(), message.Size(), NetMessageSendFlags);
    if (m_socketsProbe.SingleCloseEnabled())
    {
        Platform::Print("NetworkingServer: Messages status for %llu (transport generation %llu, cache instance %llu, cache generation %llu, revision %llu, ready %d, recovery pending %d, send result %d)\n",
            steamId, session.transportGeneration, session.cacheSyncId.instance, session.cacheSyncId.generation,
            session.cacheRevision, int(session.cacheReady), int(session.transportRecoveryPending), static_cast<int>(result));
    }
    if (result == k_EResultNoConnection || result == k_EResultConnectFailed)
    {
        // A peer close need not post a callback. Let the next CONNECT restart
        // the session; repeated failed ACKs must not reset its backoff.
        HandleSessionFailed(steamId, now);
        return;
    }
    if (kind == StatusKind::BatchAck)
    {
        if (result == k_EResultOK) MarkHealthy(session, now);
        else if (!session.transportRecoveryPending)
        {
            // The snapshot committed, but its ACK never entered Steam's send
            // queue. Resume via a scheduled CONNECT rather than marking the
            // path healthy or leaving ordinary traffic blocked indefinitely.
            session.transportRecoveryPending = true;
            session.allowOrdinary = false;
            session.backoff.Interrupted();
            session.lane = NetRetry::TidalBudget::Lane::Recovery;
            session.nextConnect = now + session.backoff.Delay(steamId);
        }
    }
    // A scheduled status alone is not evidence of a round trip.
    session.nextStatus = session.transportRecoveryPending ? NetRetry::Time::max() : now + StatusIdleDelay;
}

void NetworkingServer::Update(std::chrono::steady_clock::time_point now)
{
    // Serve older deadlines first so a busy peer cannot starve a waiting one.
    std::vector<std::pair<std::chrono::steady_clock::time_point, uint64_t>> due;
    for (auto &[steamId, session] : m_clients)
    {
        session.backoff.Refill(now);
        // A Sockets session cannot be handshaken before its connection exists;
        // the dial itself is admitted one per tick by the probe.
        if (UseSockets(session) && !session.socket) continue;
        // Update runs at the tail of RunCallbacks. A request raised during that
        // pass must cross the boundary, not just return from its own callback.
        const bool defer = std::exchange(session.deferProbe, false);
        if ((!session.cacheReady || session.transportRecoveryPending || session.repeatConnect)
            && now >= session.nextConnect)
        {
            if (!defer) due.emplace_back(session.nextConnect, steamId);
        }
        else if (session.cacheReady && session.protocol == Protocol::Versioned && now >= session.nextStatus)
            SendStatus(steamId, session, StatusKind::Scheduled, now);
    }
    std::sort(due.begin(), due.end());
    // Keep one opportunity for a new login even when old retries fill a pass.
    // The other slot stays deadline ordered, and unused capacity is available to all.
    if (due.size() > MaxProbesPerUpdate)
    {
        const auto login = std::find_if(due.begin(), due.end(), [this](const auto &entry)
            { return m_clients.at(entry.second).lane == NetRetry::TidalBudget::Lane::FirstConnect; });
        if (login != due.end()) std::rotate(due.begin(), login, login + 1);
    }
    unsigned sent = 0;
    for (auto [deadline, steamId] : due)
    {
        auto &session = m_clients.at(steamId);
        if (!m_budget.TryTake(session.lane, now)) continue;
        SendConnectMessage(steamId, session, now);
        if (++sent == MaxProbesPerUpdate) break;
    }
    for (auto &[steamId, session] : m_clients)
        FlushOrdinary(steamId, session, now);
}

void NetworkingServer::ClientConnected(uint64_t steamId, const void *ticket, uint32_t ticketSize,
    std::chrono::steady_clock::time_point now)
{
    auto [it, inserted] = m_clients.try_emplace(steamId);
    auto &session = it->second;
    // Standard Steam pairs successful BeginAuthSession/EndAuthSession. This branch
    // is defensive for direct callers, not an expected duplicate Steam auth flow.
    if (!inserted) Platform::Print("Refreshing GC session for %llu\n", steamId);
    session.ticket.clear();
    if (ticket && ticketSize)
    {
        const auto *bytes = static_cast<const uint8_t *>(ticket);
        session.ticket.assign(bytes, bytes + ticketSize);
    }
    session.protocol = Protocol::Unknown;
    session.transportGeneration = ++m_nextTransportGeneration;
    session.backoff = {};
    session.sentProbe = false;
    session.expeditedProbe = false;
    session.deferProbe = true;
    session.nextConnect = now;
    session.nextStatus = {};
    session.nextResync = {};
    session.lane = NetRetry::TidalBudget::Lane::FirstConnect;
    InvalidateCache(steamId, session, "auth session started");
    session.authEpoch = session.transportGeneration;
    session.socket = 0;
    session.transport = Transport::Messages;
    session.socketsRequested = false;
    session.dialAttempt = 0;
    session.injectedDeltaFaults = 0;
    // The first handshake is driven by Update, not by this callback: Steam
    // invokes it from the auth hook, and nothing may send from there. Upgrade
    // mode waits for the peer's Ready offer; forced/diagnostic probes retain
    // their original dial-on-auth behavior.
    if (!m_socketsProbe.UpgradeEnabled()) m_socketsProbe.ConnectToClient(steamId, session.authEpoch);
}

void NetworkingServer::ClientDisconnected(uint64_t steamId)
{
    if (!m_clients.erase(steamId)) return;
    m_socketsProbe.DisconnectClient(steamId);
    if (m_socketsProbe.ForcedSync()) return;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    m_steamTrace.Measure(Op::CloseChannel, steamId, [&]
        { return m_networkingMessages->CloseChannelWithUser(identity, NetMessageChannel); });
}

void NetworkingServer::ResetSOCache(uint64_t steamId)
{
    for (auto &[peer, session] : m_clients)
    {
        if (steamId && peer != steamId) continue;
        InvalidateCache(peer, session, "game requested cache reset");
        if (session.sentProbe) session.lane = NetRetry::TidalBudget::Lane::Resync;
        session.nextConnect = std::chrono::steady_clock::now();
    }
}

void NetworkingServer::RejectSync(const EventData &event)
{
    auto it = m_clients.find(event.id);
    if (it != m_clients.end() && event.generation == it->second.cacheSyncId.generation)
    {
        // Do not spin on a peer whose projected cache is persistently invalid.
        auto &session = it->second;
        InvalidateCache(event.id, session, "cache batch failed validation");
        session.lane = NetRetry::TidalBudget::Lane::Resync;
        const auto now = std::chrono::steady_clock::now();
        session.nextConnect = now + session.backoff.Delay(event.id);
        session.nextResync = session.nextConnect;
    }
}

bool NetworkingServer::DeliverValidatedEvent(const EventData &event,
    const std::function<void(uint32_t, std::vector<uint8_t> &&)> &deliver)
{
    auto it = m_clients.find(event.id);
    if (it == m_clients.end() || !event.generation || event.generation != it->second.cacheSyncId.generation)
        return false;
    auto &session = it->second;
    GCMessageRead message{ 0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()) };
    if (!message.IsValid()) return false;
    if (!message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkInventoryBatch)
    {
        InventorySync::Batch batch;
        if (!InventorySync::ReadBatch(message, batch) || batch.id != session.cacheSyncId
            || session.protocol == Protocol::Legacy) return false;
        if (session.cacheReady && batch.revision <= session.cacheRevision)
        {
            SendStatus(event.id, session, StatusKind::BatchAck);
            return false;
        }
        if (batch.full ? session.cacheReady : (!session.cacheReady || batch.baseRevision != session.cacheRevision))
            return false;
        // Called on the host thread: no callbacks consume half a batch before this
        // loop finishes. ACK means queued, not that server.dll applied the objects.
        for (auto &payload : batch.messages)
        {
            GCMessageRead inner{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
            deliver(inner.TypeMasked(), std::move(payload));
        }
        session.protocol = Protocol::Versioned;
        session.cacheReady = true;
        session.cacheRevision = batch.revision;
        InventorySync::Trace("commit", batch.revision, event.buffer.size(), 0, batch.messages.size());
        if (batch.full)
            Platform::Print("NetworkingServer: queued versioned SOCache from %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
                event.id, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
        else if (InjectDeltaFault(event.id, session, batch.revision, false)) return true;
        SendStatus(event.id, session, StatusKind::BatchAck);
        return true;
    }
    if (!message.IsProtobuf() && message.TypeUnmasked() != k_EMsgNetworkMusicKitMVPState) return false;
    if (message.IsProtobuf() && InventorySync::IsSOCacheMessage(message.TypeUnmasked()))
    {
        if (session.protocol == Protocol::Versioned) return false;
        if (message.TypeUnmasked() == k_ESOMsg_CacheSubscribed)
        {
            session.protocol = Protocol::Legacy;
            session.cacheReady = true;
            MarkHealthy(session, std::chrono::steady_clock::now());
        }
        else if (!session.cacheReady) return false;
    }
    auto payload = event.buffer;
    deliver(message.TypeMasked(), std::move(payload));
    return true;
}

void NetworkingServer::FlushOrdinary(uint64_t steamId, ClientSession &session,
    std::chrono::steady_clock::time_point now)
{
    // A reliable notification can implicitly open a Steam session too.
    if (!session.allowOrdinary) return;
    if (session.ordinary.Flush(steamId, now, [&](const void *data, uint32_t size)
    {
        return SendToUser(Op::Ordinary, steamId, data, size, NetMessageSendFlags) == k_EResultOK;
    })) return;
    CloseSession(steamId);
    HandleSessionFailed(steamId, now);
}

void NetworkingServer::SendMessage(uint64_t steamId, const void *data, uint32_t size)
{
    auto it = m_clients.find(steamId);
    if (it == m_clients.end()) return;
    auto &session = it->second;
    if (UseSockets(session))
    {
        m_socketsProbe.QueueSend(steamId, session.socket, data, size);
        return;
    }
    session.ordinary.Push(data, size);
    FlushOrdinary(steamId, session, std::chrono::steady_clock::now());
}

void NetworkingServer::SendHostEvent(const EventData &event)
{
    assert(event.type == static_cast<int>(HostEvent::NetMessage));
    if (event.generation && event.generation != CacheGeneration(event.id)) return;
    SendMessage(event.id, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()));
}

void NetworkingServer::OnSessionRequest(SteamNetworkingMessagesSessionRequest_t *param)
{
    HandleSessionRequest(param->m_identityRemote.GetSteamID64());
}

void NetworkingServer::OnSessionFailed(SteamNetworkingMessagesSessionFailed_t *param)
{
    const auto steamId = param->m_info.m_identityRemote.GetSteamID64();
    Platform::Print("OnSessionFailed: peer=%llu reason=%d %s\n", static_cast<unsigned long long>(steamId),
        param->m_info.m_eEndReason, param->m_info.m_szEndDebug);
    HandleSessionFailed(steamId);
}

void NetworkingServer::HandleSessionRequest(uint64_t steamId)
{
    if (m_socketsProbe.ForcedSync()) return;
    auto it = m_clients.find(steamId);
    if (it == m_clients.end()) return;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    if (!m_steamTrace.Measure(Op::Accept, steamId, [&] { return m_networkingMessages->AcceptSessionWithUser(identity); }))
        return;
    auto &session = it->second;
    if (session.cacheReady) return;
    const auto now = std::chrono::steady_clock::now();
    // Give a newly reachable peer one early handshake. Alternating requests
    // and failures must not repeatedly bypass the peer's own backoff.
    if (session.sentProbe && !session.expeditedProbe && now < session.nextConnect)
    {
        session.expeditedProbe = true;
        session.nextConnect = now;
        session.deferProbe = true;
    }
}

void NetworkingServer::HandleSessionFailed(uint64_t steamId, std::chrono::steady_clock::time_point now)
{
    if (m_socketsProbe.ForcedSync()) return;
    auto it = m_clients.find(steamId);
    if (it == m_clients.end()) return;
    auto &session = it->second;
    session.transportGeneration = ++m_nextTransportGeneration;
    session.backoff.Interrupted();
    session.allowOrdinary = false;
    session.nextStatus = NetRetry::Time::max();
    // Raw snapshots cannot be replayed by revision. Retire legacy work even
    // when the snapshot is still awaiting its first worker commit.
    if (session.protocol != Protocol::Versioned && (session.cacheReady || session.legacySnapshotReceived))
    {
        const bool lostCache = session.cacheReady;
        InvalidateCache(steamId, session, "transport failed with legacy cache");
        if (lostCache)
        {
            session.lane = NetRetry::TidalBudget::Lane::Recovery;
            session.nextConnect = now + session.backoff.Delay(steamId);
        }
        return;
    }
    if (session.transportRecoveryPending) return;

    // Before the first commit, a full batch with this ID may still be in
    // transit or awaiting validation. Keep its ID, lane and existing deadline.
    if (session.cacheReady)
    {
        session.transportRecoveryPending = true;
        session.lane = NetRetry::TidalBudget::Lane::Recovery;
        session.nextConnect = now + session.backoff.Delay(steamId);
    }
    Platform::Print("NetworkingServer: transport failed for %llu (transport generation %llu, keeping cache generation %llu, revision %llu)\n",
        steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
}
