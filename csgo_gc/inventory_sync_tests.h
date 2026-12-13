#pragma once

// Included by gc_message_tests.cpp to reuse its fake Steam transport and GC barriers.
namespace SyncTests
{
constexpr uint64_t ClientId = 76561197960265729ull;
constexpr uint64_t ServerId = 90100000000000001ull;
constexpr uint8_t Ticket[]{ 9, 2, 7, 4 };

static std::vector<uint8_t> Bytes(const GCMessageWrite &message)
{
    const auto *bytes = static_cast<const uint8_t *>(message.Data());
    return { bytes, bytes + message.Size() };
}

static InventorySync::SyncId ConnectId(const std::vector<uint8_t> &payload)
{
    GCMessageRead message{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
    uint32_t size = message.ReadUint32();
    message.ReadData(size);
    InventorySync::SyncId id;
    if (InventorySync::ReadConnectExtension(message, id) != InventorySync::ExtensionResult::Supported) return {};
    return id;
}

static std::vector<uint8_t> Delta(uint64_t itemId = 1)
{
    CSOEconItem item;
    item.set_id(itemId);
    item.add_equipped_state()->set_new_class(2);
    CMsgSOSingleObject object;
    object.mutable_owner_soid()->set_type(SoIdTypeSteamId);
    object.mutable_owner_soid()->set_id(ClientId);
    object.set_type_id(SOTypeItem);
    object.set_version(17);
    object.set_object_data(item.SerializeAsString());
    return Bytes(GCMessageWrite{ k_ESOMsg_Update, object });
}

struct Fixture
{
    TestSteamNetworkingMessages clientWire;
    TestSteamNetworkingMessages serverWire;
    NetworkingClient client{ &clientWire };
    NetworkingServer server{ &serverWire };
    ClientGC clientGC{ ClientId };
    ServerGC serverGC;
    EventData route;
    std::vector<std::vector<uint8_t>> delivered;

    Fixture()
    {
        client.SetAuthTicket(11, Ticket, sizeof(Ticket));
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
    }

    void Connect(const std::vector<uint8_t> &payload,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        client.HandleIncomingMessage(&clientGC, ServerId, payload.data(), static_cast<uint32_t>(payload.size()), now);
    }

    void DrainClient(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        clientGC.RunRconCommand("ping");
        std::vector<EventData> events;
        clientGC.GetHostEvents(events);
        for (const auto &event : events)
            if (event.type == static_cast<int>(HostEvent::NetMessage))
            {
                route = event;
                client.SendHostEvent(event, now);
            }
    }

    bool Deliver(const std::vector<uint8_t> &payload) { return TryDeliver(payload) == true; }
    bool Rejects(const std::vector<uint8_t> &payload) { return TryDeliver(payload) == false; }

    std::optional<bool> TryDeliver(const std::vector<uint8_t> &payload)
    {
        const auto size = static_cast<uint32_t>(payload.size());
        if (!server.HandleIncomingMessage(ClientId, payload.data(), size)) return false;
        auto events = ValidateServerPayload(serverGC, ClientId, server.CacheGeneration(ClientId), payload.data(), size);
        if (!events) return std::nullopt;
        bool accepted = false;
        for (const auto &event : *events)
        {
            if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
                accepted |= server.DeliverValidatedEvent(event, [this](uint32_t, std::vector<uint8_t> &&message)
                    { delivered.push_back(std::move(message)); });
            if (event.type == static_cast<int>(HostEvent::InventorySyncRejected)) server.RejectSync(event);
        }
        return accepted;
    }

    void Status(const std::vector<uint8_t> &payload,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        client.HandleIncomingMessage(&clientGC, ServerId, payload.data(), static_cast<uint32_t>(payload.size()), now);
    }

    void Queue(const std::vector<uint8_t> &payload,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        auto event = route;
        event.buffer = payload;
        client.SendHostEvent(event, now);
    }
};

static bool SocketsModeNeverFallsBackToMessages()
{
    TestSteamNetworkingMessages wire;
    NetworkingServer server{ &wire, nullptr, nullptr, true, 0, false, 2000, true };
    NetworkingClient client{ &wire, nullptr, nullptr, true, 0, false, 2000, true };
    server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
    const auto id = server.CacheSyncId(ClientId);
    const auto transport = server.TransportGeneration(ClientId);
    server.HandleSessionRequest(ClientId);
    server.HandleSessionFailed(ClientId);
    server.Update(std::chrono::steady_clock::now() + std::chrono::minutes{ 5 });
    SteamNetworkingMessage_t *message{};
    if (server.ReceiveMessage(message) || server.CacheSyncId(ClientId) != id
        || server.TransportGeneration(ClientId) != transport) return false;
    const auto raw = BuildServerSocacheMessage(ClientId);
    if (server.HandleIncomingMessage(ClientId, raw.data(), static_cast<uint32_t>(raw.size()))) return false;
    server.SendMessage(ClientId, raw.data(), static_cast<uint32_t>(raw.size()));
    server.ClientDisconnected(ClientId);
    client.SetAuthTicket(1, Ticket, sizeof(Ticket));
    client.Update(nullptr);
    client.ClearAuthTicket(1);
    return !wire.receiveCalls && wire.sentPayloads.empty() && wire.acceptedSteamIds.empty()
        && wire.closedSteamIds.empty() && wire.closedChannelSteamIds.empty();
}

// No socket worker is running here: supply its lifecycle events and inspect the
// actual host -> worker command queue without opening a Steam connection.
struct SocketRecovery
{
    static bool Run()
    {
        using Probe = NetworkingSocketsProbe;
        using namespace std::chrono_literals;
        TestSteamNetworkingMessages unused;
        NetworkingServer server{ &unused, nullptr, nullptr, true, 0, false, 2000, true };
        ServerGC gc;
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
        auto &probe = server.m_socketsProbe;
        if (probe.m_commands.size() != 1 || probe.m_commands.front().type != Probe::CommandType::Connect) return false;
        const auto epoch = probe.m_commands.front().epoch;
        const auto id = server.CacheSyncId(ClientId);
        auto clear = [&] { probe.m_commands.clear(); probe.m_commandBytes = 0; };
        auto connect = [&](HSteamNetConnection handle)
        {
            clear();
            probe.m_events.push_back({ Probe::EventType::Closed, ClientId, epoch, handle - 1 });
            probe.m_events.push_back({ Probe::EventType::Connected, ClientId, epoch, handle });
            server.DrainSockets(gc);
        };
        auto pair = [&](HSteamNetConnection handle)
        {
            if (probe.m_commands.size() != 2) return false;
            for (const auto &command : probe.m_commands)
                if (command.type != Probe::CommandType::Send || command.handle != handle || command.steamId != ClientId)
                    return false;
            const auto &raw = probe.m_commands.back().payload;
            GCMessageRead reader{ 0, raw.data(), static_cast<uint32_t>(raw.size()) };
            InventorySync::Status status;
            return ConnectId(probe.m_commands.front().payload) == id
                && InventorySync::ReadStatus(reader, status) && status.ready && status.id == id && status.revision == 1;
        };

        clear();
        probe.m_events.push_back({ Probe::EventType::Connected, ClientId, epoch, 1 });
        server.DrainSockets(gc);
        if (probe.m_commands.size() != 1 || ConnectId(probe.m_commands.front().payload) != id) return false;
        InventorySync::Batch batch;
        batch.id = id;
        batch.full = true;
        batch.revision = 1;
        batch.messages = { BuildServerSocacheMessage(ClientId) };
        const auto full = Bytes(InventorySync::BuildBatch(batch));
        const auto size = static_cast<uint32_t>(full.size());
        if (!server.HandleIncomingMessage(ClientId, full.data(), size)) return false;
        const auto events = ValidateServerPayload(gc, ClientId, id.generation, full.data(), size);
        if (!events) return false;
        int deliveries = 0;
        for (const auto &event : *events)
            if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
                server.DeliverValidatedEvent(event, [&](uint32_t, std::vector<uint8_t> &&) { ++deliveries; });
        if (deliveries != 1 || server.CacheRevision(ClientId) != 1) return false;

        connect(2);
        if (!pair(2)) return false;
        clear(); // lose the entire first pair
        const auto now = std::chrono::steady_clock::now();
        server.Update(now + 1s);
        if (!probe.m_commands.empty()) return false;
        server.Update(now + 3s);
        if (!pair(2)) return false;
        clear();
        server.Update(now + 7s);
        if (!pair(2)) return false;
        clear();
        server.Update(now + 30s);
        if (!probe.m_commands.empty()) return false; // no unbounded retry loop on an idle client

        connect(3);
        if (!pair(3)) return false;
        // A replay proves the transport recovered. ACK it, but do not deliver it again.
        clear();
        if (server.HandleIncomingMessage(ClientId, full.data(), size) || probe.m_commands.size() != 1) return false;
        clear();
        server.Update(std::chrono::steady_clock::now() + 3s);
        return probe.m_commands.empty() && unused.sentPayloads.empty() && server.CacheSyncId(ClientId) == id
            && server.CacheRevision(ClientId) == 1;
    }
};

static bool WorkerRoutesSnapshotWithoutHostPump()
{
    struct Worker final : GCWorkerService
    {
        bool NeedsTicks() const override { return false; }
        void Tick(SharedGC &) override {}
        void Stop() override {}
        bool RouteNetMessage(const EventData &event) override
        {
            routed.push_back(event);
            return true;
        }
        std::vector<EventData> routed;
    } worker;
    ClientGC gc{ ClientId, &worker };
    gc.PostToGC(GCEvent::SOCacheRequest, ServerId, nullptr, 0, 37);
    gc.RunRconCommand("ping"); // worker barrier, no host callback pass
    if (worker.routed.empty()) return false;
    const auto &event = worker.routed.front();
    GCMessageRead message{ 0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()) };
    if (event.id != ServerId || event.generation != 37 || !message.IsValid()
        || message.TypeMasked() != (k_ESOMsg_CacheSubscribed | ProtobufMask)) return false;
    std::vector<EventData> events;
    gc.GetHostEvents(events);
    return std::none_of(events.begin(), events.end(), [](const auto &e)
        { return e.type == static_cast<int>(HostEvent::NetMessage); });
}

static bool CodecRejectsMalformedFrames()
{
    InventorySync::Batch batch;
    batch.id = { 123, 1 };
    batch.full = true;
    batch.revision = 1;
    batch.messages.push_back(BuildServerSocacheMessage(ClientId));
    auto packet = Bytes(InventorySync::BuildBatch(batch));
    auto validBatch = [](const std::vector<uint8_t> &payload)
    {
        GCMessageRead reader{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
        InventorySync::Batch parsed;
        return InventorySync::ReadBatch(reader, parsed);
    };
    if (!validBatch(packet)) return false;
    for (size_t size = 0; size < packet.size(); ++size)
    {
        std::vector<uint8_t> truncated(packet.begin(), packet.begin() + size);
        if (validBatch(truncated)) return false;
    }
    auto tail = packet;
    tail.push_back(0);
    if (validBatch(tail)) return false;
    batch.id.instance = 0;
    if (validBatch(Bytes(InventorySync::BuildBatch(batch)))) return false;
    batch.id = { 123, 1 };
    batch.full = false;
    batch.baseRevision = UINT64_MAX;
    batch.revision = 0;
    batch.messages = { Delta() };
    if (validBatch(Bytes(InventorySync::BuildBatch(batch)))) return false;
    batch.baseRevision = 1;
    batch.revision = 3;
    if (validBatch(Bytes(InventorySync::BuildBatch(batch)))) return false;
    batch.revision = 2;
    batch.messages = { Delta(1), Delta(2) };
    if (!validBatch(Bytes(InventorySync::BuildBatch(batch)))) return false;
    batch.messages = { BuildServerSocacheMessage(ClientId) };
    if (validBatch(Bytes(InventorySync::BuildBatch(batch)))) return false;
    batch.messages = { Bytes(GCMessageWrite{ k_EMsgGCClientHello, CMsgClientHello{} }) };
    if (validBatch(Bytes(InventorySync::BuildBatch(batch)))) return false;
    batch.messages.assign(InventorySync::MaxMessages + 1, Delta());
    if (validBatch(Bytes(InventorySync::BuildBatch(batch)))) return false;
    std::vector<uint8_t> oversized(InventorySync::MaxPacketBytes + 1);
    std::copy(packet.begin(), packet.end(), oversized.begin());
    if (validBatch(oversized)) return false;
    auto status = Bytes(InventorySync::BuildStatus({ { 5, 6 }, 2, true }));
    for (size_t size = 0; size < status.size(); ++size)
    {
        GCMessageRead reader{ 0, status.data(), static_cast<uint32_t>(size) };
        InventorySync::Status parsed;
        if (InventorySync::ReadStatus(reader, parsed)) return false;
    }
    auto invalid = InventorySync::BuildStatus({ { 5, 6 }, 0, true });
    GCMessageRead reader{ 0, invalid.Data(), invalid.Size() };
    InventorySync::Status parsed;
    if (InventorySync::ReadStatus(reader, parsed)) return false;
    auto request = InventorySync::BuildResyncRequest({ 5, 6 });
    GCMessageRead requestReader{ 0, request.Data(), request.Size() };
    InventorySync::SyncId id;
    return InventorySync::ReadResyncRequest(requestReader, id) && id == InventorySync::SyncId{ 5, 6 };
}

static bool ConnectExtensionPreservesLegacyPrefix()
{
    Fixture fixture;
    const auto &payload = fixture.serverWire.sentPayloads.front();
    GCMessageRead oldReader{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
    uint32_t ticketSize = oldReader.ReadUint32();
    const void *ticket = oldReader.ReadData(ticketSize);
    if (!oldReader.IsValid() || ticketSize != sizeof(Ticket) || memcmp(ticket, Ticket, ticketSize)) return false;
    InventorySync::SyncId id;
    if (InventorySync::ReadConnectExtension(oldReader, id) != InventorySync::ExtensionResult::Supported) return false;
    const size_t extensionStart = 18 + 4 + sizeof(Ticket);
    for (size_t size = extensionStart + 1; size < payload.size(); ++size)
    {
        GCMessageRead truncated{ 0, payload.data(), static_cast<uint32_t>(size) };
        truncated.ReadData(4 + sizeof(Ticket));
        if (InventorySync::ReadConnectExtension(truncated, id) != InventorySync::ExtensionResult::Malformed) return false;
    }
    auto unknown = payload;
    uint32_t version = 99;
    memcpy(unknown.data() + extensionStart + 8, &version, sizeof(version));
    GCMessageRead future{ 0, unknown.data(), static_cast<uint32_t>(unknown.size()) };
    future.ReadData(4 + sizeof(Ticket));
    return InventorySync::ReadConnectExtension(future, id) == InventorySync::ExtensionResult::Unsupported;
}

static bool InvalidSnapshotsDoNotStopHandshake()
{
    Fixture fixture;
    const auto connected = std::chrono::steady_clock::now();
    auto invalid = BuildServerSocacheMessage(ClientId + 1);
    if (!fixture.Rejects(invalid) || !fixture.delivered.empty()) return false;
    fixture.server.Update(connected + std::chrono::seconds{ 3 });
    if (fixture.serverWire.sentPayloads.size() != 2) return false;
    auto broken = BuildServerSocacheMessage(ClientId);
    broken.push_back(0xff);
    if (!fixture.Rejects(broken) || !fixture.delivered.empty()) return false;
    fixture.server.Update(connected + std::chrono::seconds{ 8 });
    if (fixture.serverWire.sentPayloads.size() != 3) return false;
    return fixture.Deliver(BuildServerSocacheMessage(ClientId)) && fixture.delivered.size() == 1;
}

static bool VersionedSyncPreservesOrderingAndDeduplicates()
{
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.size() != 1) return false;
    auto full = fixture.clientWire.sentPayloads.front();
    auto first = Delta(1);
    auto second = Delta(2);
    fixture.Queue(first);
    fixture.Queue(second);
    if (fixture.clientWire.sentPayloads.size() != 1 || !fixture.Deliver(full)) return false;
    auto fullAck = fixture.serverWire.sentPayloads.back();
    // Drop the first ACK and force a retry. It must be byte-for-byte identical.
    fixture.client.Update(&fixture.clientGC, std::chrono::steady_clock::now() + std::chrono::seconds{ 3 });
    if (fixture.clientWire.sentPayloads.back() != full) return false;
    if (!fixture.Rejects(full) || fixture.delivered.size() != 1) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    if (fixture.clientWire.sentPayloads.size() != 3 || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    auto deltaAck = fixture.serverWire.sentPayloads.back();
    fixture.Status(deltaAck);
    if (!fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    if (fixture.delivered.size() != 3 || fixture.delivered[1] != first || fixture.delivered[2] != second) return false;
    // A late status cannot roll back the acknowledged baseline or start a resync.
    const auto sends = fixture.clientWire.sentPayloads.size();
    fixture.Status(fullAck);
    fixture.Status(deltaAck);
    fixture.client.Update(&fixture.clientGC);
    if (fixture.clientWire.sentPayloads.size() != sends) return false;
    fixture.server.Update(std::chrono::steady_clock::now() + std::chrono::seconds{ 61 });
    InventorySync::Status status;
    const auto &payload = fixture.serverWire.sentPayloads.back();
    GCMessageRead reader{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
    return InventorySync::ReadStatus(reader, status) && status.ready && status.revision == 3;
}

static bool MixedVersionsKeepLegacyWireFormat()
{
    // New server, old client: raw snapshots and SO updates remain raw to the game.
    Fixture fixture;
    auto full = BuildServerSocacheMessage(ClientId);
    if (!fixture.Deliver(full) || !fixture.Deliver(Delta()) || fixture.delivered.size() != 2) return false;
    if (fixture.serverWire.sentPayloads.size() != 1) return false; // no private ACK to old client
    fixture.server.Update(std::chrono::steady_clock::now() + std::chrono::seconds{ 120 });
    if (fixture.serverWire.sentPayloads.size() != 1) return false;
    // New client, old server: no extension means no private envelope.
    GCMessageWrite connect{ k_EMsgNetworkConnect };
    connect.WriteUint32(sizeof(Ticket));
    connect.WriteData(Ticket, sizeof(Ticket));
    fixture.Connect(Bytes(connect));
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty()) return false;
    const auto &raw = fixture.clientWire.sentPayloads.back();
    GCMessageRead reader{ 0, raw.data(), static_cast<uint32_t>(raw.size()) };
    return reader.IsValid() && reader.IsProtobuf() && reader.TypeUnmasked() == k_ESOMsg_CacheSubscribed;
}

static bool LegacyDeltasWaitForSnapshotCommit()
{
    Fixture fixture;
    const auto first = Delta(1);
    const auto second = Delta(2);
    const auto full = BuildServerSocacheMessage(ClientId);
    const auto invalid = BuildServerSocacheMessage(ClientId + 1);
    auto enqueue = [&](const auto &payload)
    {
        const auto size = static_cast<uint32_t>(payload.size());
        if (!fixture.server.HandleIncomingMessage(ClientId, payload.data(), size)) return false;
        fixture.serverGC.PostToGC(GCEvent::NetMessage, ClientId, payload.data(), size, fixture.server.CacheGeneration(ClientId));
        return true;
    };
    if (enqueue(first)) return false; // no snapshot has even arrived yet
    bool queued = false;
    const auto events = CollectServerEvents(fixture.serverGC, [&]
    {
        // Drain the whole receive burst before committing any worker result.
        queued = enqueue(invalid) && enqueue(first) && enqueue(full) && enqueue(second) && enqueue(first);
    });
    if (!events || !queued) return false;
    for (const auto &event : *events)
        if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
            fixture.server.DeliverValidatedEvent(event, [&](uint32_t, std::vector<uint8_t> &&payload)
                { fixture.delivered.push_back(std::move(payload)); });
    return fixture.delivered == std::vector{ full, second, first } && fixture.serverWire.sentPayloads.size() == 1;
}

static bool MusicKitStateUsesTheBoundSessionAndCommitOrder()
{
    Fixture fixture;
    const uint32_t userId = 20;
    fixture.clientGC.PostToGC(GCEvent::SyncLocalPlayerMusicKitState, 0, &userId, sizeof(userId));
    fixture.DrainClient();
    if (!fixture.clientWire.sentPayloads.empty()) return false;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    const auto generation = fixture.server.CacheGeneration(ClientId);
    if (fixture.clientWire.sentPayloads.size() != 1 || !fixture.Deliver(fixture.clientWire.sentPayloads.front())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    if (fixture.clientWire.sentPayloads.size() != 2) return false;
    const auto replay = fixture.clientWire.sentPayloads.back();
    GCMessageRead read{ 0, replay.data(), static_cast<uint32_t>(replay.size()) };
    if (!read.IsValid() || read.TypeUnmasked() != k_EMsgNetworkMusicKitMVPState || read.ReadUint32() != userId)
        return false;

    const auto delta = Delta(1);
    const auto laterDelta = Delta(2);
    auto state = [&](bool equipped, uint32_t count)
    {
        GCMessageWrite message{ k_EMsgNetworkMusicKitMVPState };
        message.WriteUint32(userId);
        message.WriteUint32(equipped);
        message.WriteUint32(count);
        return Bytes(message);
    };
    const auto direct = state(true, 6);
    const auto clear = state(false, 0);
    const auto afterMvp = Delta(3);
    fixture.Queue(delta);
    fixture.Queue(laterDelta);
    fixture.Queue(direct);
    fixture.Queue(afterMvp);
    if (fixture.clientWire.sentPayloads.size() != 3 || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    if (fixture.clientWire.sentPayloads.size() != 4 || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;

    fixture.clientWire.queuedSendResults = { k_EResultNoConnection, k_EResultOK };
    const auto beforeFailure = std::chrono::steady_clock::now();
    fixture.Status(fixture.serverWire.sentPayloads.back());
    if (fixture.clientWire.sentPayloads.size() != 5 || fixture.clientWire.sentPayloads.back() != direct) return false;
    fixture.client.Update(&fixture.clientGC, beforeFailure + std::chrono::seconds{ 1 });
    if (fixture.clientWire.sentPayloads.size() != 5) return false;
    fixture.client.Update(&fixture.clientGC, std::chrono::steady_clock::now() + std::chrono::seconds{ 3 });
    if (fixture.clientWire.sentPayloads.size() != 7 || fixture.clientWire.sentPayloads[5] != direct
        || !fixture.Deliver(fixture.clientWire.sentPayloads.back()) || fixture.delivered.back() != afterMvp) return false;

    // Legacy clients can send an inventory update and the direct state in one burst.
    Fixture legacy;
    if (!legacy.Deliver(BuildServerSocacheMessage(ClientId))) return false;
    bool admitted = true;
    const auto events = CollectServerEvents(legacy.serverGC, [&]
    {
        for (const auto *payload : { &delta, &direct, &clear })
        {
            const auto size = static_cast<uint32_t>(payload->size());
            if (!legacy.server.HandleIncomingMessage(ClientId, payload->data(), size))
            {
                admitted = false;
                return;
            }
            legacy.serverGC.PostToGC(GCEvent::NetMessage, ClientId, payload->data(), size,
                legacy.server.CacheGeneration(ClientId));
        }
    });
    if (!events || !admitted) return false;
    std::vector<std::vector<uint8_t>> commits;
    for (const auto &event : *events)
        if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
            legacy.server.DeliverValidatedEvent(event, [&](uint32_t, std::vector<uint8_t> &&payload)
                { commits.push_back(std::move(payload)); });
    return fixture.server.CacheGeneration(ClientId) == generation && commits == std::vector{ delta, direct, clear };
}

static bool MusicKitStateIsRepublishedAfterTransportFailure()
{
    Fixture fixture;
    const uint32_t userId = 20;
    fixture.clientGC.PostToGC(GCEvent::SyncLocalPlayerMusicKitState, 0, &userId, sizeof(userId));
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.size() != 1 || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    if (fixture.clientWire.sentPayloads.size() != 2) return false;
    // Steam accepted this state, but drop it before it reaches the server.
    const auto lostState = fixture.clientWire.sentPayloads.back();
    GCMessageRead state{ 0, lostState.data(), static_cast<uint32_t>(lostState.size()) };
    if (!state.IsValid() || state.TypeUnmasked() != k_EMsgNetworkMusicKitMVPState || state.ReadUint32() != userId)
        return false;

    const auto cacheId = fixture.server.CacheSyncId(ClientId);
    const auto first = Delta(1);
    const auto second = Delta(2);
    const auto now = std::chrono::steady_clock::now();
    fixture.Queue(first, now);
    fixture.Queue(second, now);
    const auto inFlight = fixture.clientWire.sentPayloads.back();
    fixture.client.HandleSessionFailed(ServerId);
    fixture.client.Update(&fixture.clientGC, now);
    fixture.DrainClient(now);
    if (fixture.clientWire.sentPayloads.size() != 4 || fixture.clientWire.sentPayloads.back() != inFlight
        || !fixture.Deliver(inFlight) || fixture.delivered.back() != first) return false;

    fixture.Status(fixture.serverWire.sentPayloads.back(), now);
    if (fixture.clientWire.sentPayloads.size() != 5 || !fixture.Deliver(fixture.clientWire.sentPayloads.back())
        || fixture.delivered.back() != second) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back(), now);
    return fixture.clientWire.sentPayloads.size() == 6 && fixture.clientWire.sentPayloads.back() == lostState
        && fixture.Deliver(lostState) && fixture.server.CacheSyncId(ClientId) == cacheId
        && fixture.server.CacheRevision(ClientId) == 3;
}

static bool SessionGenerationsRejectStaleWork()
{
    Fixture fixture;
    auto oldConnect = fixture.serverWire.sentPayloads.front();
    fixture.Connect(oldConnect);
    fixture.DrainClient();
    auto oldRoute = fixture.route;
    auto full = fixture.clientWire.sentPayloads.front();
    const auto oldGeneration = fixture.server.CacheGeneration(ClientId);
    auto validated = ValidateServerPayload(fixture.serverGC, ClientId, oldGeneration,
        full.data(), static_cast<uint32_t>(full.size()));
    if (!validated) return false;
    const auto oldEvent = std::find_if(validated->begin(), validated->end(), [oldGeneration](const auto &event)
    {
        return event.type == static_cast<int>(HostEvent::ValidatedNetMessage)
            && event.id == ClientId && event.generation == oldGeneration;
    });
    if (oldEvent == validated->end()) return false;
    fixture.server.ClientDisconnected(ClientId);
    fixture.server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
    auto newConnect = fixture.serverWire.sentPayloads.back();
    if (ConnectId(oldConnect) == ConnectId(newConnect)) return false;
    bool deliveredOld = false;
    if (fixture.server.DeliverValidatedEvent(*oldEvent, [&](uint32_t, std::vector<uint8_t> &&)
        { deliveredOld = true; }) || deliveredOld) return false;
    fixture.Connect(newConnect);
    fixture.DrainClient();
    const auto sends = fixture.clientWire.sentPayloads.size();
    oldRoute.buffer = Delta(2);
    fixture.client.SendHostEvent(oldRoute);
    fixture.Connect(oldConnect);
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.size() != sends) return false;
    if (!fixture.Rejects(full) || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    fixture.client.Update(&fixture.clientGC, std::chrono::steady_clock::now() + std::chrono::seconds{ 3 });
    return fixture.clientWire.sentPayloads.size() == sends;
}

static bool ResyncRebuildsSnapshotAndBoundsPendingWork()
{
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    auto oldId = ConnectId(fixture.serverWire.sentPayloads.front());
    if (!fixture.Deliver(fixture.clientWire.sentPayloads.front())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    fixture.Status(Bytes(InventorySync::BuildStatus({ oldId, 0, false })));
    fixture.client.Update(&fixture.clientGC);
    auto request = fixture.clientWire.sentPayloads.back();
    GCMessageRead reader{ 0, request.data(), static_cast<uint32_t>(request.size()) };
    InventorySync::SyncId id;
    if (!InventorySync::ReadResyncRequest(reader, id) || id != oldId) return false;
    fixture.server.HandleIncomingMessage(ClientId, request.data(), static_cast<uint32_t>(request.size()));
    auto newConnect = fixture.serverWire.sentPayloads.back();
    if (ConnectId(newConnect) == oldId) return false;
    fixture.Connect(newConnect);
    fixture.DrainClient();
    if (!fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    // Hold an in-flight delta; saturating its FIFO asks for one new snapshot rather
    // than silently forgetting intermediate changes or sending an unbased delta.
    fixture.Queue(Delta());
    CMsgSOSingleObject large;
    large.mutable_owner_soid()->set_type(SoIdTypeSteamId);
    large.mutable_owner_soid()->set_id(ClientId);
    large.set_type_id(SOTypeItem);
    large.set_object_data(std::string(200000, 'x'));
    auto payload = Bytes(GCMessageWrite{ k_ESOMsg_Update, large });
    for (int i = 0; i < 7; ++i) fixture.Queue(payload);
    fixture.client.Update(&fixture.clientGC);
    const auto &last = fixture.clientWire.sentPayloads.back();
    GCMessageRead lastReader{ 0, last.data(), static_cast<uint32_t>(last.size()) };
    return InventorySync::ReadResyncRequest(lastReader, id) && id == ConnectId(newConnect);
}

static bool AuthAndStatusesStayBoundToTheCurrentPeer()
{
    Fixture fixture;
    auto connect = fixture.serverWire.sentPayloads.front();
    auto invalid = connect;
    invalid[22] ^= 0xff; // first ticket byte, after the basic header and length
    fixture.Connect(invalid);
    fixture.DrainClient();
    if (!fixture.clientWire.sentPayloads.empty()) return false;
    fixture.Connect(connect);
    fixture.DrainClient();
    auto oldId = ConnectId(connect);
    auto firstFull = fixture.clientWire.sentPayloads.back();
    if (!fixture.Deliver(firstFull)) return false;
    auto ack = fixture.serverWire.sentPayloads.back();
    // A different peer cannot acknowledge this client's in-flight snapshot.
    fixture.Queue(Delta());
    const auto before = fixture.clientWire.sentPayloads.size();
    fixture.client.HandleIncomingMessage(&fixture.clientGC, ServerId + 1,
        ack.data(), static_cast<uint32_t>(ack.size()));
    if (fixture.clientWire.sentPayloads.size() != before) return false;
    fixture.server.ResetSOCache(ClientId);
    fixture.server.Update();
    const auto newId = ConnectId(fixture.serverWire.sentPayloads.back());
    fixture.Connect(fixture.serverWire.sentPayloads.back());
    fixture.DrainClient();
    fixture.Queue(Delta(2));
    const auto newSends = fixture.clientWire.sentPayloads.size();
    fixture.Status(ack);
    fixture.client.Update(&fixture.clientGC);
    if (fixture.clientWire.sentPayloads.size() != newSends) return false;
    if (!fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    // After negotiating the new protocol, raw inventory traffic is no longer an ACK.
    return fixture.Rejects(BuildServerSocacheMessage(ClientId))
        && oldId != newId;
}

static bool TransportReconnectPreservesCacheBaseline()
{
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty() || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());

    const auto cacheId = fixture.server.CacheSyncId(ClientId);
    const auto transportGeneration = fixture.server.TransportGeneration(ClientId);
    fixture.Queue(Delta());
    const auto unacknowledged = fixture.clientWire.sentPayloads.back();
    if (!fixture.Deliver(unacknowledged)) return false; // drop the ACK for revision 2
    const auto nextDelta = Delta(2);
    fixture.Queue(nextDelta);
    const auto sentBeforeFailure = fixture.clientWire.sentPayloads.size();
    const auto deliveredBeforeFailure = fixture.delivered.size();

    fixture.client.HandleSessionFailed(ServerId);
    fixture.server.HandleSessionFailed(ClientId);
    const auto now = std::chrono::steady_clock::now();
    fixture.serverWire.queuedSendResults = { k_EResultNoConnection };
    const auto serverSends = fixture.serverWire.sentPayloads.size();
    fixture.server.Update(now);
    if (fixture.serverWire.sentPayloads.size() != serverSends + 1) return false;
    fixture.server.Update(now + std::chrono::seconds{ 3 });
    if (fixture.serverWire.sentPayloads.size() != serverSends + 2) return false;
    const auto reconnect = fixture.serverWire.sentPayloads.back();
    if (ConnectId(reconnect) != cacheId || fixture.server.CacheSyncId(ClientId) != cacheId
        || !fixture.server.CacheReady(ClientId) || fixture.server.CacheRevision(ClientId) != 2
        || fixture.server.TransportGeneration(ClientId) == transportGeneration
        || fixture.serverWire.closedSteamIds != std::vector<uint64_t>{ ClientId }) return false;

    fixture.Connect(reconnect);
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.size() != sentBeforeFailure + 1
        || fixture.clientWire.sentPayloads.back() != unacknowledged
        || !fixture.Rejects(unacknowledged) || fixture.delivered.size() != deliveredBeforeFailure) return false;

    fixture.Status(fixture.serverWire.sentPayloads.back());
    if (fixture.clientWire.sentPayloads.size() != sentBeforeFailure + 2) return false;
    const auto &continued = fixture.clientWire.sentPayloads.back();
    GCMessageRead reader{ 0, continued.data(), static_cast<uint32_t>(continued.size()) };
    InventorySync::Batch batch;
    return InventorySync::ReadBatch(reader, batch) && batch.id == cacheId && !batch.full
        && batch.baseRevision == 2 && batch.revision == 3 && fixture.Deliver(continued)
        && fixture.delivered.back() == nextDelta && fixture.server.CacheRevision(ClientId) == 3;
}

static bool ServerReconnectShortensClientBackoff()
{
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (!fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());

    const auto cacheId = fixture.server.CacheSyncId(ClientId);
    const auto delta = Delta();
    const auto now = std::chrono::steady_clock::now();
    fixture.Queue(delta, now);
    const auto uncommitted = fixture.clientWire.sentPayloads.back();
    const auto initialSends = fixture.clientWire.sentPayloads.size();
    // Drop the delta and five fast retries so the client waits another minute.
    for (int retry = 1; retry <= 5; ++retry)
        fixture.client.Update(&fixture.clientGC, now + std::chrono::seconds{ 2 * retry });
    const auto beforeRecovery = fixture.clientWire.sentPayloads.size();
    if (beforeRecovery != initialSends + 5 || fixture.server.CacheRevision(ClientId) != 1) return false;

    fixture.server.HandleSessionFailed(ClientId);
    const auto serverNow = std::chrono::steady_clock::now();
    const auto serverSends = fixture.serverWire.sentPayloads.size();
    fixture.server.Update(serverNow);
    if (fixture.serverWire.sentPayloads.size() != serverSends + 1
        || ConnectId(fixture.serverWire.sentPayloads.back()) != cacheId) return false;
    // Drop the first recovery handshake even though Steam accepted the send.
    fixture.server.Update(serverNow + std::chrono::seconds{ 2 });
    const auto reconnect = fixture.serverWire.sentPayloads.back();
    if (fixture.serverWire.sentPayloads.size() != serverSends + 2 || ConnectId(reconnect) != cacheId) return false;

    const auto receivedAt = now + std::chrono::seconds{ 12 };
    const auto retryAt = receivedAt + std::chrono::seconds{ 2 };
    fixture.Connect(reconnect, receivedAt);
    fixture.Connect(reconnect, receivedAt + std::chrono::seconds{ 1 });
    fixture.server.Update(serverNow + std::chrono::seconds{ 3 });
    fixture.Status(fixture.serverWire.sentPayloads.back(), receivedAt + std::chrono::seconds{ 1 });
    fixture.DrainClient(receivedAt + std::chrono::seconds{ 1 });
    if (fixture.clientWire.sentPayloads.size() != beforeRecovery) return false;

    fixture.client.Update(&fixture.clientGC, retryAt);
    if (fixture.clientWire.sentPayloads.size() != beforeRecovery + 1
        || fixture.clientWire.sentPayloads.back() != uncommitted
        || !fixture.Deliver(uncommitted) || fixture.delivered.back() != delta
        || fixture.server.CacheSyncId(ClientId) != cacheId || fixture.server.CacheRevision(ClientId) != 2) return false;

    const auto afterRecovery = fixture.serverWire.sentPayloads.size();
    fixture.server.Update(serverNow + std::chrono::seconds{ 6 });
    return fixture.serverWire.sentPayloads.size() == afterRecovery;
}

static bool TransportRecoveryProbesAreBounded()
{
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty() || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    const auto cacheId = fixture.server.CacheSyncId(ClientId);

    fixture.server.HandleSessionFailed(ClientId);
    const auto now = std::chrono::steady_clock::now();
    for (int attempt = 0; attempt < 6; ++attempt)
    {
        const auto sends = fixture.serverWire.sentPayloads.size();
        fixture.server.Update(now + std::chrono::seconds{ 30 * attempt });
        if (fixture.serverWire.sentPayloads.size() != sends + 1
            || ConnectId(fixture.serverWire.sentPayloads.back()) != cacheId) return false;
    }

    fixture.server.Update(now + std::chrono::seconds{ 240 });
    const auto &payload = fixture.serverWire.sentPayloads.back();
    GCMessageRead reader{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
    InventorySync::Status status;
    return InventorySync::ReadStatus(reader, status) && status.id == cacheId
        && status.ready && status.revision == 1 && fixture.server.CacheSyncId(ClientId) == cacheId;
}

static bool CacheResetRequiresNewFullBaseline()
{
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty() || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());

    const auto oldId = fixture.server.CacheSyncId(ClientId);
    const auto transportGeneration = fixture.server.TransportGeneration(ClientId);
    const auto oldSnapshot = fixture.clientWire.sentPayloads.back();
    fixture.server.ResetSOCache(ClientId);
    if (fixture.server.CacheReady(ClientId) || fixture.server.CacheRevision(ClientId) != 0
        || fixture.server.CacheSyncId(ClientId) == oldId || !fixture.Rejects(oldSnapshot)
        || fixture.server.TransportGeneration(ClientId) != transportGeneration) return false;

    fixture.server.Update(std::chrono::steady_clock::now());
    const auto reconnect = fixture.serverWire.sentPayloads.back();
    if (ConnectId(reconnect) == oldId) return false;
    fixture.Connect(reconnect);
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty()) return false;

    const auto &full = fixture.clientWire.sentPayloads.back();
    GCMessageRead fullReader{ 0, full.data(), static_cast<uint32_t>(full.size()) };
    InventorySync::Batch batch;
    if (!InventorySync::ReadBatch(fullReader, batch) || !batch.full || batch.id != fixture.server.CacheSyncId(ClientId)) return false;
    if (!fixture.Deliver(full)) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    return fixture.server.CacheReady(ClientId) && fixture.server.CacheRevision(ClientId) == 1;
}

static bool NativeRefreshTargetsOnlyItsOwner()
{
    Fixture fixture;
    const uint64_t other = ClientId + 1;
    fixture.server.ClientConnected(other, Ticket, sizeof(Ticket));
    auto original = fixture.server.CacheGeneration(ClientId);
    auto otherGeneration = fixture.server.CacheGeneration(other);
    CMsgSOCacheSubscriptionRefresh refresh;
    refresh.mutable_owner_soid()->set_type(SoIdTypeSteamId);
    refresh.mutable_owner_soid()->set_id(ClientId);
    GCMessageWrite message{ k_ESOMsg_CacheSubscriptionRefresh, refresh };
    fixture.serverGC.PostToGC(GCEvent::Message, message.TypeMasked(), message.Data(), message.Size());
    // The first ServerHello emits a welcome without a reset. It is the barrier
    // after the refresh, so all refresh-produced events are observed.
    GCMessageWrite hello{ k_EMsgGCServerHello, CMsgServerHello{} };
    fixture.serverGC.PostToGC(GCEvent::Message, hello.TypeMasked(), hello.Data(), hello.Size());
    bool sawWelcome = false;
    std::vector<uint64_t> resetOwners;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 1 };
    while (!sawWelcome && std::chrono::steady_clock::now() < deadline)
    {
        std::vector<EventData> events;
        fixture.serverGC.GetHostEvents(events);
        for (const auto &event : events)
        {
            if (event.type == static_cast<int>(HostEvent::ResetSOCaches))
            {
                resetOwners.push_back(event.id);
                fixture.server.ResetSOCache(event.id);
            }
            if (event.type == static_cast<int>(HostEvent::Message)
                && (event.id & ~ProtobufMask) == k_EMsgGCServerWelcome) sawWelcome = true;
        }
        std::this_thread::yield();
    }
    if (!sawWelcome || resetOwners != std::vector<uint64_t>{ ClientId }
        || fixture.server.CacheGeneration(ClientId) == original
        || fixture.server.CacheGeneration(other) != otherGeneration) return false;
    original = fixture.server.CacheGeneration(ClientId);
    fixture.server.ResetSOCache(); // same path used by server_spawn
    return fixture.server.CacheGeneration(ClientId) != original && fixture.server.CacheGeneration(other) != otherGeneration;
}

static bool SyncSnapshotChecksEmptySectionTypes()
{
    auto checkEmptySection = [](int type, bool supported)
    {
        Fixture fixture;
        CMsgSOCacheSubscribed snapshot;
        snapshot.mutable_owner_soid()->set_type(SoIdTypeSteamId);
        snapshot.mutable_owner_soid()->set_id(ClientId);
        snapshot.set_version(1);
        snapshot.add_objects()->set_type_id(type);
        InventorySync::Batch batch;
        batch.id = ConnectId(fixture.serverWire.sentPayloads.front());
        batch.full = true;
        batch.revision = 1;
        batch.messages = { Bytes(GCMessageWrite{ k_ESOMsg_CacheSubscribed, snapshot }) };
        const auto packet = Bytes(InventorySync::BuildBatch(batch));
        if (supported) return fixture.Deliver(packet) && fixture.delivered.size() == 1;
        return fixture.Rejects(packet) && fixture.delivered.empty();
    };
    return checkEmptySection(SOTypeItem, true) && checkEmptySection(-1, false);
}

static bool VersionedSnapshotsRejectSanitizationAndPartialBatches()
{
    Fixture fixture;
    auto id = ConnectId(fixture.serverWire.sentPayloads.front());
    CMsgSOCacheSubscribed snapshot;
    snapshot.mutable_owner_soid()->set_type(SoIdTypeSteamId);
    snapshot.mutable_owner_soid()->set_id(ClientId);
    snapshot.set_version(1);
    CSOEconItem hidden;
    hidden.set_id(1); // unequipped: the legacy validator would sanitize it
    auto *object = snapshot.add_objects();
    object->set_type_id(SOTypeItem);
    object->add_object_data(hidden.SerializeAsString());
    InventorySync::Batch batch;
    batch.id = id;
    batch.full = true;
    batch.revision = 1;
    batch.messages = { Bytes(GCMessageWrite{ k_ESOMsg_CacheSubscribed, snapshot }) };
    if (!fixture.Rejects(Bytes(InventorySync::BuildBatch(batch))) || !fixture.delivered.empty()) return false;
    // The rejection changed the generation, and old versioned work stays invalid.
    if (fixture.server.CacheSyncId(ClientId).generation == id.generation) return false;
    fixture.server.Update(std::chrono::steady_clock::now() + std::chrono::seconds{ 61 });
    id = ConnectId(fixture.serverWire.sentPayloads.back());
    batch.id = id;
    batch.messages = { BuildServerSocacheMessage(ClientId) };
    if (!fixture.Deliver(Bytes(InventorySync::BuildBatch(batch)))) return false;
    batch.full = false;
    batch.baseRevision = 1;
    batch.revision = 2;
    auto bad = Delta(2);
    GCMessageRead badReader{ 0, bad.data(), static_cast<uint32_t>(bad.size()) };
    CMsgSOSingleObject badOwner;
    if (!badReader.ReadProtobuf(badOwner)) return false;
    badOwner.mutable_owner_soid()->set_id(ClientId + 1);
    batch.messages = { Delta(1), Bytes(GCMessageWrite{ k_ESOMsg_Update, badOwner }) };
    if (!fixture.Rejects(Bytes(InventorySync::BuildBatch(batch)))) return false;
    return fixture.delivered.size() == 1;
}
}
