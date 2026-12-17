#include "stdafx.h"
#include "networking_server.h"
#include "gc_shared.h"
#include <utility>

constexpr std::chrono::seconds StatusIdleDelay{ 60 };
// Bound bursts when several lanes have accumulated credit during an idle period.
constexpr unsigned MaxProbesPerUpdate = 2;

static uint64_t NewInstanceId()
{
    std::random_device random;
    uint64_t value = (uint64_t{ random() } << 32) | random();
    return value ? value : 1;
}

NetworkingServer::NetworkingServer(ISteamNetworkingMessages *networkingMessages)
    : m_networkingMessages{ networkingMessages }
    , m_instance{ NewInstanceId() }
    , m_sessionRequest{ this, &NetworkingServer::OnSessionRequest }
    , m_sessionFailed{ this, &NetworkingServer::OnSessionFailed }
{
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
    if (m_clients.empty()) return;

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

bool NetworkingServer::HandleIncomingMessage(uint64_t steamId, const void *data, uint32_t size)
{
    auto it = m_clients.find(steamId);
    if (it == m_clients.end() || !it->second.sentProbe || size > InventorySync::MaxPacketBytes) return false;
    auto &session = it->second;
    GCMessageRead message{ 0, data, size };
    if (!message.IsValid()) return false;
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
        // A batch for the current baseline shows that the peer can send again.
        // Do not probe while the worker validates it; SendStatus restores the
        // recovery state if the committed ACK cannot be queued.
        session.transportRecoveryPending = false;
        return true;
    }
    if (message.IsProtobuf() && InventorySync::IsSOCacheMessage(message.TypeUnmasked()))
    {
        if (session.protocol == Protocol::Versioned) return false;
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

void NetworkingServer::SendConnectMessage(uint64_t steamId, ClientSession &session,
    std::chrono::steady_clock::time_point now)
{
    GCMessageWrite message{ k_EMsgNetworkConnect };
    message.WriteUint32(static_cast<uint32_t>(session.ticket.size()));
    if (!session.ticket.empty())
        message.WriteData(session.ticket.data(), static_cast<uint32_t>(session.ticket.size()));
    InventorySync::WriteConnectExtension(message, session.cacheSyncId);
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
    const auto result = SendToUser(Op::Status, steamId, message.Data(), message.Size(), NetMessageSendFlags);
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
}

void NetworkingServer::ClientDisconnected(uint64_t steamId)
{
    if (!m_clients.erase(steamId)) return;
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
        if (batch.full)
            Platform::Print("NetworkingServer: queued versioned SOCache from %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
                event.id, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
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
