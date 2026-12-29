#pragma once

#include "inventory_sync_trace.h"

// Included by gc_message_tests.cpp to reuse its fake Steam transport and GC barriers.
namespace SyncTests
{
// Isolated fake interface: implement every virtual so no Steam symbol is called.
// Only the calls used by the state machine tests do anything.
struct TestSteamNetworkingSockets final : ISteamNetworkingSockets
{
    std::vector<std::pair<HSteamNetConnection, int>> closed;
    std::vector<HSteamNetConnection> accepted;
    EResult acceptResult{ k_EResultOK };
    std::unordered_map<HSteamNetConnection, EResult> perHandleAccept;
    std::vector<std::vector<uint8_t>> sent;
    EResult sendResult{ k_EResultOK };
    std::deque<SteamNetworkingMessage_t *> incoming;
    unsigned polls{};
    HSteamNetConnection lastHandle{};
    HSteamNetPollGroup group{};
    std::unordered_set<HSteamNetConnection> members;
    bool failAssignment{};
    bool dialFails{};

    int Receive(HSteamNetConnection handle, SteamNetworkingMessage_t **out, int capacity)
    {
        ++polls;
        int n = 0;
        for (auto it = incoming.begin(); it != incoming.end() && n < capacity;)
        {
            if (handle ? (*it)->m_conn == handle : members.contains((*it)->m_conn))
            {
                out[n++] = *it;
                it = incoming.erase(it);
            }
            else ++it;
        }
        return n;
    }
    HSteamListenSocket CreateListenSocketIP(const SteamNetworkingIPAddr &, int, const SteamNetworkingConfigValue_t *) override { return 0; }
    HSteamNetConnection ConnectByIPAddress(const SteamNetworkingIPAddr &, int, const SteamNetworkingConfigValue_t *) override { return 0; }
    HSteamListenSocket CreateListenSocketP2P(int, int, const SteamNetworkingConfigValue_t *) override { return 0; }
    HSteamNetConnection ConnectP2P(const SteamNetworkingIdentity &, int, int, const SteamNetworkingConfigValue_t *) override { return dialFails ? k_HSteamNetConnection_Invalid : ++lastHandle; }
    EResult AcceptConnection(HSteamNetConnection h) override
    {
        accepted.push_back(h);
        const auto it = perHandleAccept.find(h);
        return it == perHandleAccept.end() ? acceptResult : it->second;
    }
    bool CloseConnection(HSteamNetConnection h, int r, const char *, bool) override { closed.push_back({h,r}); return true; }
    bool CloseListenSocket(HSteamListenSocket) override { return true; }
    bool SetConnectionUserData(HSteamNetConnection, int64) override { return true; }
    int64 GetConnectionUserData(HSteamNetConnection) override { return 0; }
    void SetConnectionName(HSteamNetConnection, const char *) override {}
    bool GetConnectionName(HSteamNetConnection, char *, int) override { return false; }
    EResult SendMessageToConnection(HSteamNetConnection, const void *data, uint32 size, int, int64 *) override
    {
        auto bytes = static_cast<const uint8_t *>(data);
        std::lock_guard lock{ sendMutex };
        sent.emplace_back(bytes, bytes + size);
        return sendResult;
    }
    std::mutex sendMutex;
    void SendMessages(int, SteamNetworkingMessage_t *const *, int64 *) override {}
    EResult FlushMessagesOnConnection(HSteamNetConnection) override { return k_EResultNoConnection; }
    int ReceiveMessagesOnConnection(HSteamNetConnection h, SteamNetworkingMessage_t **out, int n) override { return Receive(h, out, n); }
    bool GetConnectionInfo(HSteamNetConnection, SteamNetConnectionInfo_t *) override { return false; }
    bool GetQuickConnectionStatus(HSteamNetConnection, SteamNetworkingQuickConnectionStatus *) override { return false; }
    int GetDetailedConnectionStatus(HSteamNetConnection, char *, int) override { return 0; }
    bool GetListenSocketAddress(HSteamListenSocket, SteamNetworkingIPAddr *) override { return false; }
    bool CreateSocketPair(HSteamNetConnection *, HSteamNetConnection *, bool, const SteamNetworkingIdentity *, const SteamNetworkingIdentity *) override { return false; }
    bool GetIdentity(SteamNetworkingIdentity *) override { return false; }
    ESteamNetworkingAvailability InitAuthentication() override { return k_ESteamNetworkingAvailability_CannotTry; }
    ESteamNetworkingAvailability GetAuthenticationStatus(SteamNetAuthenticationStatus_t *) override { return k_ESteamNetworkingAvailability_CannotTry; }
    HSteamNetPollGroup CreatePollGroup() override { return group = 17; }
    bool DestroyPollGroup(HSteamNetPollGroup g) override
    {
        if (!g || g != group) return false;
        group = 0;
        members.clear();
        return true;
    }
    bool SetConnectionPollGroup(HSteamNetConnection h, HSteamNetPollGroup g) override
    {
        return !failAssignment && g && g == group && members.insert(h).second;
    }
    int ReceiveMessagesOnPollGroup(HSteamNetPollGroup g, SteamNetworkingMessage_t **out, int n) override
    {
        return g && g == group ? Receive(0, out, n) : -1;
    }
    bool ReceivedRelayAuthTicket(const void *, int, SteamDatagramRelayAuthTicket *) override { return false; }
    int FindRelayAuthTicketForServer(const SteamNetworkingIdentity &, int, SteamDatagramRelayAuthTicket *) override { return 0; }
    HSteamNetConnection ConnectToHostedDedicatedServer(const SteamNetworkingIdentity &, int, int, const SteamNetworkingConfigValue_t *) override { return 0; }
    uint16 GetHostedDedicatedServerPort() override { return 0; }
    SteamNetworkingPOPID GetHostedDedicatedServerPOPID() override { return 0; }
    EResult GetHostedDedicatedServerAddress(SteamDatagramHostedAddress *) override { return k_EResultFail; }
    HSteamNetConnection CreateHostedDedicatedServerListenSocket(int, int, const SteamNetworkingConfigValue_t *) override { return 0; }
    EResult GetGameCoordinatorServerLogin(SteamDatagramGameCoordinatorServerLogin *, int *, void *) override { return k_EResultFail; }
    HSteamNetConnection ConnectP2PCustomSignaling(ISteamNetworkingConnectionSignaling *, const SteamNetworkingIdentity *, int, int, const SteamNetworkingConfigValue_t *) override { return 0; }
    bool ReceivedP2PCustomSignal(const void *, int, ISteamNetworkingSignalingRecvContext *) override { return false; }
    bool GetCertificateRequest(int *, void *, SteamNetworkingErrMsg &) override { return false; }
    bool SetCertificate(const void *, int, SteamNetworkingErrMsg &) override { return false; }
    void RunCallbacks() override {}
};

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
    InventorySync::ConnectExtension extension;
    if (InventorySync::ReadConnectExtension(message, extension) != InventorySync::ExtensionResult::Supported) return {};
    return extension.id;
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

static std::vector<uint8_t> PaintedCache(uint64_t owner, float kit = 180.f)
{
    CSOEconItem sentinel;
    sentinel.set_id(1000);
    sentinel.set_def_index(7);
    auto *slot = sentinel.add_equipped_state();
    slot->set_new_class(2);
    slot->set_new_slot(15);
    auto *paint = sentinel.add_attribute();
    paint->set_def_index(ItemSchema::AttributeTexturePrefab);
    paint->set_value_bytes(&kit, sizeof(kit));
    CMsgSOCacheSubscribed cache;
    cache.set_version(1);
    cache.mutable_owner_soid()->set_type(SoIdTypeSteamId);
    cache.mutable_owner_soid()->set_id(owner);
    auto *items = cache.add_objects();
    items->set_type_id(SOTypeItem);
    items->add_object_data(sentinel.SerializeAsString());
    return Bytes(GCMessageWrite{ k_ESOMsg_CacheSubscribed, cache });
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
        AdvanceServerPasses(server);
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
    static bool AdmissionTrace()
    {
        using Probe = NetworkingSocketsProbe;
        TestSteamNetworkingSockets wire;
        Probe client{ Probe::Role::Client };
        client.m_sockets = &wire;
        client.m_sync = true;
        if (client.IncomingSlot() != Probe::Admission::NoTicket || client.TraceNumber(0)) return false;
        client.AllowIncoming(true);
        if (client.IncomingSlot() != Probe::Admission::Available) return false;
        client.m_clientConnection = 700;
        client.m_clientPeer = ServerId;
        if (client.IncomingSlot() != Probe::Admission::Provisional || client.TraceNumber(700) != 1
            || client.TraceNumber(900) != 2 || client.TraceNumber(700) != 1) return false;
        if (client.TryAcceptReplacement(800, ServerId + 1, std::chrono::steady_clock::now())
            || client.m_clientConnection != 700 || !client.m_clientPeer) return false;
        if (!client.TryAcceptReplacement(800, ServerId, std::chrono::steady_clock::now())
            || client.m_clientConnection != 800 || !client.m_clientPeer || client.m_bound || client.IsActive()) return false;
        client.m_clientConnection = 800;
        client.m_clientPeer = ServerId;
        client.m_bound = true;
        client.m_active.store(true, std::memory_order_release);
        if (client.TraceNumber(800) != 3) return false;
        for (unsigned i = 1; i <= 32; ++i) client.TraceNumber(i);
        if (client.IncomingSlot() != Probe::Admission::Bound
            || client.TryAcceptReplacement(810, ServerId, std::chrono::steady_clock::now())
            || client.m_clientConnection != 800 || !client.m_bound || !client.IsActive()) return false;
        client.AllowIncoming(false);
        if (client.IncomingSlot() != Probe::Admission::NoTicket || client.m_clientConnection
            || client.m_bound || client.IsActive()) return false;
        const auto number = client.TraceNumber(800);
        return number == 36;
    }

    static bool PaintedSnapshot()
    {
        CMsgSOCacheSubscribed cache;
        cache.set_version(1);
        cache.mutable_owner_soid()->set_type(SoIdTypeSteamId);
        cache.mutable_owner_soid()->set_id(ClientId);
        auto *section = cache.add_objects();
        section->set_type_id(SOTypeItem);
        CSOEconItem item;
        item.set_id(100);
        item.set_def_index(9);
        for (unsigned team : { 2u, 3u })
        {
            auto *slot = item.add_equipped_state();
            slot->set_new_class(team);
            slot->set_new_slot(18);
        }
        auto *paint = item.add_attribute();
        paint->set_def_index(ItemSchema::AttributeTexturePrefab);
        float kit = 344.f;
        paint->set_value_bytes(&kit, sizeof(kit));
        section->add_object_data(item.SerializeAsString());
        auto summarize = [&]()
        {
            section->set_object_data(0, item.SerializeAsString());
            GCMessageWrite write{ k_ESOMsg_CacheSubscribed, cache };
            return InventorySync::SummarizeLoadout(write.Data(), write.Size());
        };
        const auto original = summarize();
        if (!original || original->items != 1 || original->equipped != 1 || original->slots != 2
            || original->painted != 1) return false;
        item.mutable_equipped_state()->SwapElements(0, 1);
        item.set_id(200);
        if (summarize() != original) return false;
        item.mutable_equipped_state(0)->set_new_slot(17);
        if (summarize() == original) return false;
        item.mutable_equipped_state(0)->set_new_slot(18);
        kit = 345.f;
        paint->set_value_bytes(&kit, sizeof(kit));
        if (summarize() == original) return false;
        paint->set_value_bytes("x");
        if (summarize()) return false;
        item.clear_attribute();
        const auto plain = summarize();
        const auto empty = BuildServerSocacheMessage(ClientId);
        const auto none = InventorySync::SummarizeLoadout(empty.data(), static_cast<uint32_t>(empty.size()));
        return plain && !plain->painted && plain->slots == 2 && none && !none->slots && none != plain;
    }

    static bool FreshRedialRetiresProvisional()
    {
        using Probe = NetworkingSocketsProbe;
        TestSteamNetworkingSockets wire;
        Probe client{ Probe::Role::Client };
        client.m_sockets = &wire;
        client.m_listenSocket = 47;
        SteamNetConnectionStatusChangedCallback_t info{};
        SteamNetConnectionInfo_t &live = info.m_info;
        live.m_hListenSocket = 47;
        live.m_eState = k_ESteamNetworkingConnectionState_Connecting;
        live.m_identityRemote.SetSteamID64(ServerId);
        client.m_sync = true;
        client.m_allowIncoming = true;
        auto deliver = [&](HSteamNetConnection handle, auto transition)
        {
            info.m_hConn = handle;
            info.m_eOldState = live.m_eState;
            transition();
            client.m_statusChanges.push_back({ info, std::chrono::steady_clock::now(),
                std::chrono::steady_clock::now(), -1, false });
            client.ProcessStatusChanges();
        };
        deliver(700, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connecting; });
        if (client.m_clientConnection != 700 || client.m_bound || !client.m_allowIncoming) return false;
        // A stale replacement may fail AcceptConnection with 11. The failed
        // handle is closed, but the existing provisional handle stays available.
        wire.perHandleAccept[800] = k_EResultInvalidState;
        deliver(800, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connecting; });
        if (client.m_clientConnection != 700 || client.m_clientPeer != ServerId || client.m_bound
            || std::find(wire.accepted.begin(), wire.accepted.end(), 800) == wire.accepted.end()
            || std::find(wire.closed.begin(), wire.closed.end(), std::pair{ 800u, 0 }) == wire.closed.end()
            || std::find(wire.closed.begin(), wire.closed.end(), std::pair{ 700u, 0 }) != wire.closed.end()) return false;
        // Only a successful fresh accept retires the old provisional connection.
        deliver(850, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connecting; });
        if (client.m_clientConnection != 850 || client.m_clientPeer != ServerId || client.m_bound
            || client.IsActive()
            || std::find(wire.closed.begin(), wire.closed.end(), std::pair{ 700u, 0 }) == wire.closed.end()) return false;
        // A fresh route can still complete the replaced handle. It must never
        // overwrite the replacement or receive inventory as a bound session.
        deliver(700, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connected; });
        if (client.m_clientConnection != 850 || client.IsActive()) return false;
        // Once bound, even a fresh dial from the same authenticated server is
        // refused; only loss of that session releases the slot.
        deliver(850, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connected; });
        if (client.m_clientConnection != 850 || !client.IsActive()) return false;
        const auto closedBefore = wire.closed.size();
        // Connected but not yet bound is still not replaceable. A fresh dial
        // must be rejected rather than overwriting the authenticated-ready route.
        deliver(950, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connecting; });
        if (client.m_clientConnection != 850 || !client.IsActive() || client.m_bound
            || wire.closed.size() != closedBefore + 1
            || std::find(wire.closed.begin(), wire.closed.end(), std::pair{ 950u, 0 }) == wire.closed.end()) return false;
        deliver(850, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connected; });
        if (client.m_clientConnection != 850 || !client.IsActive()) return false;
        client.BindClient(ServerId);
        if (!client.Bound()) return false;
        const auto closedBound = wire.closed.size();
        deliver(900, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connecting; });
        if (client.m_clientConnection != 850 || !client.Bound() || !client.IsActive()
            || wire.closed.size() != closedBound + 1
            || std::find(wire.closed.begin(), wire.closed.end(), std::pair{ 900u, 0 }) == wire.closed.end()) return false;
        deliver(850, [&] { live.m_eState = k_ESteamNetworkingConnectionState_ProblemDetectedLocally; });
        if (client.m_clientConnection || client.m_bound || client.IsActive()) return false;
        deliver(900, [&] { live.m_eState = k_ESteamNetworkingConnectionState_Connecting; });
        return client.m_clientConnection == 900 && !client.m_bound && client.IsActive() == false;
    }

    static bool RedialControls()
    {
        using Probe = NetworkingSocketsProbe;
        Probe server{ Probe::Role::Server };
        server.Configure(nullptr, nullptr, true, 0, false, 2000, true);
        SteamNetworkingConfigValue_t options[2]{};
        if (server.DialOptions(1, options) != 1) return false;
        server.m_redialTimeoutMs = 20000;
        if (server.DialOptions(0, options) != 1 || server.DialOptions(2, options) != 1
            || server.DialOptions(1, options) != 2
            || options[0].m_eValue != k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged
            || !options[0].m_val.m_ptr || options[1].m_eValue != k_ESteamNetworkingConfig_TimeoutInitial
            || options[1].m_val.m_int32 != 20000) return false;
        server.Configure(nullptr, nullptr, true, 0, false, 2000, false);
        if (server.DialOptions(1, options) != 1) return false;

        Probe client{ Probe::Role::Client };
        client.Configure(nullptr, nullptr, true, 5000, false, 2000, true);
        client.m_pauseOnClose = true;
        client.MaybePauseCallbacks(false);
        const bool initial = client.m_pauseStarted;
        client.MaybePauseCallbacks(true);
        const auto deadline = Probe::s_pauseUntilTicks.exchange(0);
        client.MaybePauseCallbacks(true);
        const auto rearmed = Probe::s_pauseUntilTicks.exchange(0);
        return !initial && deadline != 0 && !rearmed;
    }

    static bool PackQueuedDeltas()
    {
        TestSteamNetworkingMessages unused;
        NetworkingClient client{ &unused, nullptr, nullptr, true, 0, false, 2000, true };
        client.m_serverSteamId = ServerId;
        client.m_cacheSyncId = { 42, 1 };
        client.m_waitingSnapshot = true;
        // Queue on an unbound socket; take each envelope exactly as Pump would.
        auto queue = [&](const std::vector<uint8_t> &payload)
        {
            client.SendHostEvent({ static_cast<int>(HostEvent::NetMessage), ServerId, payload });
        };
        auto check = [&](bool full, const std::vector<std::vector<uint8_t>> &expected)
        {
            const auto before = client.m_pendingBytes;
            auto packet = InventorySync::BuildBatch(client.TakePendingBatch(full));
            GCMessageRead read{ 0, packet.Data(), packet.Size() };
            InventorySync::Batch batch;
            size_t bytes = 0;
            for (const auto &message : expected) bytes += message.size();
            if (packet.Size() > InventorySync::MaxPacketBytes || !InventorySync::ReadBatch(read, batch)
                || batch.id != client.m_cacheSyncId || batch.baseRevision != client.m_cacheRevision
                || batch.full != full || batch.messages != expected || before != client.m_pendingBytes + bytes)
                return false;
            client.m_cacheRevision = batch.revision;
            return true;
        };
        const auto full = BuildServerSocacheMessage(ClientId);
        queue(full);
        for (unsigned i = 1; i <= 11; ++i) queue(Delta(i));
        if (client.m_batchDeltas || !check(true, { full }) || !check(false, { Delta(1) })) return false;
        client.m_batchDeltas = true;
        const auto music = Bytes(GCMessageWrite{ k_EMsgNetworkMusicKitMVPState });
        queue(music);
        queue(Delta(12));
        if (!check(false, { Delta(2), Delta(3), Delta(4), Delta(5), Delta(6), Delta(7), Delta(8), Delta(9) })
            || !check(false, { Delta(10), Delta(11) }) || client.m_pending.size() != 2
            || client.m_pending.front() != music) return false;
        client.m_pendingBytes -= music.size();
        client.m_pending.pop();
        // Exercise the combined byte budget and forward progress on an oversized single SO.
        CSOEconItem item;
        item.set_id(13);
        item.set_custom_name(std::string(16 * 1024, 'x'));
        CMsgSOSingleObject update;
        update.mutable_owner_soid()->set_type(SoIdTypeSteamId);
        update.mutable_owner_soid()->set_id(ClientId);
        update.set_type_id(SOTypeItem);
        update.set_version(17);
        update.set_object_data(item.SerializeAsString());
        const auto large = Bytes(GCMessageWrite{ k_ESOMsg_Update, update });
        queue(large);
        queue(Delta(14));
        if (!check(false, { Delta(12) }) || !check(false, { large }) || !check(false, { Delta(14) })) return false;
        client.ClearPending();
        client.m_waitingSnapshot = true;
        queue(full);
        queue(Delta(15));
        queue(Delta(16));
        return check(true, { full }) && check(false, { Delta(15), Delta(16) })
            && client.m_pending.empty() && !client.m_pendingBytes && unused.sentPayloads.empty();
    }

    static bool DeltaFaults()
    {
        using Fault = NetworkingServer::DeltaFault;
        for (auto fault : { Fault::BeforeValidation, Fault::DropAck, Fault::BeforeAck })
            if (!ExerciseDeltas(fault, 1) || !ExerciseDeltas(fault, 2)) return false;
        return true;
    }

    static bool ExerciseDeltas(NetworkingServer::DeltaFault fault, size_t width)
    {
        using Fault = NetworkingServer::DeltaFault;
        using Probe = NetworkingSocketsProbe;
        using Type = Probe::EventType;
        using namespace std::chrono_literals;
        TestSteamNetworkingMessages unused;
        NetworkingServer server{ &unused, nullptr, nullptr, true, 0, false, 2000, true };
        ServerGC gc;
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
        server.m_deltaFault = fault;
        server.m_deltaFaultCount = 24;
        auto &probe = server.m_socketsProbe;
        const auto id = server.CacheSyncId(ClientId);
        const auto epoch = server.m_clients.at(ClientId).authEpoch;
        HSteamNetConnection handle = 1;
        auto clear = [&] { probe.m_commands.clear(); probe.m_commandBytes = 0; };
        auto connect = [&]
        {
            clear();
            probe.m_events.push_back({ Type::Connected, ClientId, epoch, handle });
            server.DrainSockets(gc);
            return !probe.m_commands.empty() && ConnectId(probe.m_commands.front().payload) == id;
        };
        auto status = [&](uint64_t revision)
        {
            if (probe.m_commands.empty()) return false;
            const auto &cmd = probe.m_commands.back();
            GCMessageRead read{ 0, cmd.payload.data(), static_cast<uint32_t>(cmd.payload.size()) };
            InventorySync::Status ack;
            return cmd.type == Probe::CommandType::Send && cmd.handle == handle
                && InventorySync::ReadStatus(read, ack) && ack.id == id && ack.revision == revision;
        };
        std::vector<std::vector<uint8_t>> delivered;
        auto receive = [&](const std::vector<uint8_t> &payload, HSteamNetConnection socket)
        {
            clear();
            const auto events = CollectServerEvents(gc, [&]
            {
                probe.m_events.push_back({ Type::Payload, ClientId, epoch, socket, payload });
                server.DrainSockets(gc);
            });
            if (!events) return false;
            for (const auto &event : *events)
            {
                if (event.type == static_cast<int>(HostEvent::InventorySyncRejected)) return false;
                if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
                    server.DeliverValidatedEvent(event, [&](uint32_t, std::vector<uint8_t> &&bytes)
                        { delivered.push_back(std::move(bytes)); });
            }
            return server.CacheSyncId(ClientId) == id;
        };
        if (!connect()) return false;
        const auto snapshot = PaintedCache(ClientId);
        InventorySync::Batch batch{ id, 0, 1, true, { snapshot } };
        if (!receive(Bytes(InventorySync::BuildBatch(batch)), handle) || !status(1) || delivered != batch.messages)
            return false;
        // The last delta is a healthy follow-up: even a long fault run must stop.
        for (uint64_t rev = 2; rev <= server.m_deltaFaultCount + 2; ++rev)
        {
            batch = { id, rev - 1, rev, false, { Delta(2 * rev) } };
            if (width == 2) batch.messages.push_back(Delta(2 * rev + 1));
            const auto raw = Bytes(InventorySync::BuildBatch(batch));
            if (!receive(raw, handle)) return false;
            if (rev < server.m_deltaFaultCount + 2)
            {
                const auto retained = fault == Fault::BeforeValidation ? rev - 1 : rev;
                const auto retainedCount = 1 + width * (retained - 1);
                if (server.CacheRevision(ClientId) != retained || delivered.size() != retainedCount) return false;
                if (fault == Fault::DropAck)
                {
                    server.Update(std::chrono::steady_clock::now() + 1s);
                    if (!probe.m_commands.empty()) return false;
                }
                else
                {
                    if (probe.m_commands.size() != 1 || probe.m_commands.front().type != Probe::CommandType::Interrupt
                        || probe.m_commands.front().handle != handle) return false;
                    ++handle;
                    if (!connect() || probe.m_commands.size() != 2 || !status(retained)) return false;
                    if (!receive(raw, handle - 1) || !probe.m_commands.empty() || delivered.size() != retainedCount)
                        return false; // late payload from the interrupted handle
                }
                if (!receive(raw, handle)) return false;
            }
            if (probe.m_commands.size() != 1 || !status(rev) || delivered.size() != 1 + width * (rev - 1)
                || !std::equal(batch.messages.begin(), batch.messages.end(), delivered.end() - width)
                || server.CacheRevision(ClientId) != rev
                || server.m_clients.at(ClientId).transportRecoveryPending) return false;
        }
        return delivered.front() == snapshot && !unused.receiveCalls && unused.sentPayloads.empty();
    }

    // Drop only the first application ACK for each new delta on a healthy
    // connection. Drive the actual client timer, not an immediate test replay.
    static bool LostAckTiming()
    {
        using namespace std::chrono_literals;
        using Probe = NetworkingSocketsProbe;
        TestSteamNetworkingMessages unused;
        TestSteamNetworkingSockets wire;
        NetworkingClient client{ &unused, &wire, nullptr, true, 0, false, 2000, true };
        NetworkingServer server{ &unused, nullptr, nullptr, true, 0, false, 2000, true };
        ServerGC gc;
        auto now = std::chrono::steady_clock::now();
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket), now);
        auto &probe = server.m_socketsProbe;
        auto &session = server.m_clients.at(ClientId);
        probe.m_commands.clear();
        probe.m_events.push_back({ Probe::EventType::Connected, ClientId, session.authEpoch, 1 });
        server.DrainSockets(gc);
        client.SetAuthTicket(1, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        client.m_socketsProbe.m_clientConnection = 1;
        client.m_socketsProbe.m_clientPeer = ServerId;
        client.m_socketsProbe.m_active = true;
        auto takeControl = [&]
        {
            if (probe.m_commands.size() != 1 || probe.m_commands.front().type != Probe::CommandType::Send) return false;
            auto raw = std::move(probe.m_commands.front().payload);
            probe.m_commands.clear();
            probe.m_commandBytes = 0;
            GCMessageRead read{ 0, raw.data(), static_cast<uint32_t>(raw.size()) };
            return client.HandleMessage(nullptr, ServerId, read, now);
        };
        if (!takeControl() || !client.m_socketsProbe.Bound()) return false;
        server.m_deltaFault = NetworkingServer::DeltaFault::DropAck;
        server.m_deltaFaultCount = 8;
        std::vector<std::vector<uint8_t>> expected{ PaintedCache(ClientId) }, delivered;
        for (unsigned i = 0; i < 9; ++i) expected.push_back(Delta(i + 1));
        for (const auto &payload : expected)
            client.SendHostEvent({ static_cast<int>(HostEvent::NetMessage), ServerId, payload, client.m_gcEventGeneration }, now);
        std::chrono::milliseconds worst{};
        for (size_t i = 0; i < expected.size(); ++i)
        {
            if (wire.sent.size() != 1) return false;
            auto raw = std::move(wire.sent.back());
            wire.sent.clear();
            const auto size = static_cast<uint32_t>(raw.size());
            if (!server.HandleIncomingMessage(ClientId, raw.data(), size)) return false;
            auto events = ValidateServerPayload(gc, ClientId, session.cacheSyncId.generation, raw.data(), size);
            if (!events) return false;
            for (const auto &event : *events)
                if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
                    server.DeliverValidatedEvent(event, [&](uint32_t, std::vector<uint8_t> &&payload)
                        { delivered.push_back(std::move(payload)); });
            if (session.cacheRevision != i + 1 || delivered.size() != i + 1) return false;
            if (i && i <= server.m_deltaFaultCount)
            {
                if (!probe.m_commands.empty()) return false;
                const auto deadline = client.m_nextSend;
                worst = std::max(worst, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
                client.Pump(deadline - 1ms);
                if (!wire.sent.empty()) return false;
                now = deadline;
                client.m_backoff.Refill(now);
                client.Pump(now);
                if (wire.sent.size() != 1 || wire.sent.front() != raw
                    || server.HandleIncomingMessage(ClientId, raw.data(), size)) return false;
                wire.sent.clear();
            }
            now += 50ms;
            if (!takeControl() || client.m_cacheRevision != i + 1) return false;
        }
        std::printf("Sockets: 8 first ACKs omitted, max client retry deadline = %lld ms, deliveries = %zu\n",
            static_cast<long long>(worst.count()), delivered.size());
        if (worst > 1s || delivered != expected || !wire.sent.empty() || !wire.closed.empty()
            || !unused.sentPayloads.empty() || !client.m_inFlight.empty() || client.m_pendingBytes) return false;

        // An SDK refusal and then sustained silence are NOT progress. A stale
        // status cannot grant another fast send or release a later revision.
        wire.sendResult = k_EResultLimitExceeded;
        client.SendHostEvent({ static_cast<int>(HostEvent::NetMessage), ServerId, Delta(11), client.m_gcEventGeneration }, now);
        if (wire.sent.size() != 1 || client.m_nextSend < now + 1500ms) return false;
        wire.sendResult = k_EResultOK;
        for (unsigned retry = 1; retry <= 5; ++retry)
        {
            now = client.m_nextSend;
            client.Pump(now);
            const auto next = client.m_nextSend;
            auto stale = InventorySync::BuildStatus({ session.cacheSyncId, session.cacheRevision, true });
            GCMessageRead read{ 0, stale.Data(), stale.Size() };
            if (!client.HandleMessage(nullptr, ServerId, read, now) || client.m_nextSend != next
                || next < now + 3s || wire.sent.size() != retry + 1 || wire.sent.back() != wire.sent.front()) return false;
        }
        return client.m_nextSend >= now + 45s && client.m_cacheRevision == expected.size();
    }

    struct Incoming : SteamNetworkingMessage_t
    {
        Incoming() = default;
        std::vector<uint8_t> body;
        int releases{};

        void Queue(TestSteamNetworkingSockets &wire, HSteamNetConnection handle, std::vector<uint8_t> payload)
        {
            m_conn = handle;
            body = std::move(payload);
            m_pData = body.data();
            m_cbSize = static_cast<int>(body.size());
            m_pfnRelease = [](SteamNetworkingMessage_t *m) { ++static_cast<Incoming *>(m)->releases; };
            wire.incoming.push_back(this);
        }
    };

    static bool PollGroupBoundaries()
    {
        using Probe = NetworkingSocketsProbe;
        TestSteamNetworkingSockets wire;
        Probe probe{ Probe::Role::Server };
        probe.Configure(&wire, nullptr, true, 0, false, 2000, true);
        probe.ConnectToClient(ClientId, 1);
        probe.ProcessCommands();
        probe.ServiceSync(std::chrono::steady_clock::now());
        if (!wire.group || !wire.members.contains(1)) return false;
        Incoming packets[7]{};
        for (unsigned i = 0; i < 5; ++i)
            packets[i].Queue(wire, 1, std::vector<uint8_t>(InventorySync::MaxPacketBytes, static_cast<uint8_t>(i)));
        probe.ReceiveMessages();
        if (wire.incoming.size() != 1 || packets[4].releases || probe.m_eventBytes != InventorySync::MaxPendingBytes) return false;
        auto first = probe.Drain();
        if (first.size() != 4) return false;
        for (unsigned i = 0; i < 4; ++i)
            if (first[i].payload != packets[i].body || packets[i].releases != 1) return false;
        // Emulate a late packet still in the group after the old handle retired.
        probe.DisconnectClient(ClientId);
        probe.ConnectToClient(ClientId, 2);
        probe.ProcessCommands();
        probe.ServiceSync(std::chrono::steady_clock::now());
        packets[5].Queue(wire, 2, PaintedCache(ClientId));
        probe.ReceiveMessages();
        auto next = probe.Drain();
        if (next.size() != 1 || next[0].epoch != 2 || next[0].payload != packets[5].body
            || packets[4].releases != 1 || packets[5].releases != 1) return false;
        wire.failAssignment = true;
        probe.ConnectToClient(ClientId + 1, 3);
        probe.ProcessCommands();
        probe.ServiceSync(std::chrono::steady_clock::now());
        if (wire.group || !wire.members.empty()) return false;
        packets[5].Queue(wire, 2, PaintedCache(ClientId));
        packets[6].Queue(wire, 3, PaintedCache(ClientId + 1));
        probe.ReceiveMessages();
        next = probe.Drain();
        return next.size() == 2 && next[0].peer != next[1].peer && packets[5].releases == 2
            && packets[6].releases == 1 && wire.incoming.empty();
    }

    static bool ConcurrentJoins()
    {
        using Probe = NetworkingSocketsProbe;
        TestSteamNetworkingMessages unused;
        TestSteamNetworkingSockets wire;
        NetworkingServer server{ &unused, &wire, nullptr, true, 0, false, 2000, true };
        auto &probe = server.m_socketsProbe;
        ServerGC gc;
        constexpr unsigned peers = 32;
        Incoming packets[peers]{};
        for (unsigned i = 0; i < peers; ++i)
            server.ClientConnected(ClientId + i, Ticket, sizeof(Ticket));
        if (wire.lastHandle || wire.polls || !wire.sent.empty()) return false; // host only queued work
        probe.ProcessCommands();
        // Initial dials are admitted one peer per tick.
        for (unsigned i = 0; i < peers; ++i) probe.ServiceSync(std::chrono::steady_clock::now());
        if (wire.lastHandle != peers) return false;
        probe.ReceiveMessages();
        const auto idle = wire.polls;
        for (unsigned i = 0; i < peers; ++i)
        {
            const auto peer = ClientId + i;
            const auto handle = probe.m_serverConnections.at(peer);
            probe.Publish(Probe::EventType::Connected, peer, handle);
            packets[i].Queue(wire, handle, Bytes(InventorySync::BuildBatch({ server.CacheSyncId(peer), 0, 1, true,
                { PaintedCache(peer, 180.f + i) } })));
        }
        server.DrainSockets(gc);
        if (probe.m_commands.size() != peers || !wire.sent.empty()) return false;
        probe.ProcessCommands();
        if (wire.sent.size() != peers) return false;
        // A busy host has not drained the preceding wave. Reliable messages
        // should stay in Steam, not be released and silently lost at Publish.
        const auto filler = Delta();
        for (int i = 0; i < 256; ++i)
            probe.Publish(Probe::EventType::Payload, ClientId, 1, filler.data(), static_cast<uint32_t>(filler.size()));
        probe.ReceiveMessages();
        const auto remaining = wire.incoming.size();
        std::printf("Sockets: %u peers, idle SDK receive calls = %u, retained while full = %zu\n", peers, idle, remaining);
        if (probe.Drain().size() != 256 || remaining != peers || idle != 1) return false;
        probe.ReceiveMessages();
        if (!wire.incoming.empty()) return false;
        auto events = CollectServerEvents(gc, [&] { server.DrainSockets(gc); });
        if (!events) return false;
        std::unordered_set<uint64_t> delivered;
        for (const auto &event : *events)
        {
            if (event.type != static_cast<int>(HostEvent::ValidatedNetMessage)) continue;
            if (event.id < ClientId || event.id >= ClientId + peers) return false;
            const auto expected = PaintedCache(event.id, 180.f + static_cast<float>(event.id - ClientId));
            if (!server.DeliverValidatedEvent(event, [&](uint32_t, std::vector<uint8_t> &&payload)
                { if (payload == expected) delivered.insert(event.id); })) return false;
        }
        for (const auto &msg : packets) if (msg.releases != 1) return false;
        return delivered.size() == peers && probe.m_commands.size() == peers && wire.sent.size() == peers
            && unused.sentPayloads.empty() && !unused.receiveCalls;
    }

    static bool LateDeltaStatus()
    {
        TestSteamNetworkingMessages unused;
        NetworkingClient client{ &unused, nullptr, nullptr, true, 0, false, 2000, true };
        const InventorySync::SyncId id{ 42, 1 };
        client.SetAuthTicket(1, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        client.m_tickets.at(1).steamId = ServerId;
        client.m_serverSteamId = ServerId;
        client.m_cacheSyncId = id;
        const auto now = std::chrono::steady_clock::now();
        auto status = [&](uint64_t revision)
        {
            auto raw = InventorySync::BuildStatus({ id, revision, true });
            GCMessageRead read{ 0, raw.Data(), raw.Size() };
            return client.HandleMessage(nullptr, ServerId, read, now) && !client.m_resync;
        };
        // Hold the socket unbound: the next queued delta must wait for rebind.
        const auto snapshot = Bytes(InventorySync::BuildBatch({ id, 0, 1, true, { BuildServerSocacheMessage(ClientId) } }));
        const auto delta = Bytes(InventorySync::BuildBatch({ id, 1, 2, false, { Delta(2) } }));
        client.m_inFlight = snapshot;
        if (!status(1)) return false;
        client.m_inFlight = delta;
        client.m_retryPending = true;
        client.SendHostEvent({ static_cast<int>(HostEvent::NetMessage), ServerId, Delta(3) }, now);
        if (!status(1) || client.m_cacheRevision != 1 || client.m_inFlight != delta || !client.m_retryPending
            || client.m_lastCommittedSocketsBatch != snapshot || client.m_pending.size() != 1) return false;
        if (!status(2) || !status(1) || !status(2) || client.m_cacheRevision != 2 || !client.m_inFlight.empty()
            || client.m_retryPending || client.m_lastCommittedSocketsBatch != delta || client.m_pending.size() != 1)
            return false;
        client.ClearAuthTicket(1);
        client.ApplyTicketChanges();
        return client.m_pending.empty() && !client.m_pendingBytes && client.m_lastCommittedSocketsBatch.empty()
            && !client.m_cacheRevision && !client.m_serverSteamId && unused.sentPayloads.empty();
    }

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
        if (!probe.m_commands.empty() || !unused.sentPayloads.empty() || server.CacheSyncId(ClientId) != id
            || server.CacheRevision(ClientId) != 1) return false;

        // A Sockets redial is not a new login. Keep the acknowledged envelope
        // once so a same-cache handshake can replay it for a duplicate ACK.
        NetworkingClient client{ &unused, nullptr, nullptr, true, 0, false, 2000, true };
        client.m_serverSteamId = ServerId;
        client.m_cacheSyncId = id;
        client.m_inFlight = { 7, 8, 9 };
        client.m_retryPending = true;
        const InventorySync::Status ackStatus{ id, 1, true };
        const auto ackBytes = Bytes(InventorySync::BuildStatus(ackStatus));
        GCMessageRead ackRead{ 0, ackBytes.data(), static_cast<uint32_t>(ackBytes.size()) };
        const auto ackNow = std::chrono::steady_clock::now();
        if (!client.HandleMessage(nullptr, ServerId, ackRead, ackNow)
            || client.m_cacheRevision != 1 || !client.m_inFlight.empty()
            || client.m_lastCommittedSocketsBatch != std::vector<uint8_t>{ 7, 8, 9 }) return false;
        client.ClearPending();
        return client.m_lastCommittedSocketsBatch.empty() && client.m_cacheRevision == 0
            && unused.receiveCalls == 0 && unused.sentPayloads.empty()
            && server.CacheSyncId(ClientId) == id && server.CacheRevision(ClientId) == 1;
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
    InventorySync::ConnectExtension parsed;
    if (InventorySync::ReadConnectExtension(oldReader, parsed) != InventorySync::ExtensionResult::Supported) return false;
    const size_t extensionStart = 18 + 4 + sizeof(Ticket);
    for (size_t size = extensionStart + 1; size < payload.size(); ++size)
    {
        GCMessageRead truncated{ 0, payload.data(), static_cast<uint32_t>(size) };
        truncated.ReadData(4 + sizeof(Ticket));
        if (InventorySync::ReadConnectExtension(truncated, parsed) != InventorySync::ExtensionResult::Malformed) return false;
    }
    auto unknown = payload;
    uint32_t version = 99;
    memcpy(unknown.data() + extensionStart + 8, &version, sizeof(version));
    GCMessageRead future{ 0, unknown.data(), static_cast<uint32_t>(unknown.size()) };
    future.ReadData(4 + sizeof(Ticket));
    return InventorySync::ReadConnectExtension(future, parsed) == InventorySync::ExtensionResult::Unsupported;
}

// Upgrade mode must never dial a peer that has not offered Sockets, and must
// dial as soon as a peer names the current cache generation. This is the whole
// compatibility contract: an older client simply never sends the offer.
struct UpgradeNegotiation
{
    // Upgrade sessions run Update on the host thread and Tick on the GC worker.
    // Both touch m_pending / m_pendingBytes / m_inFlight and ticket changes.
    // Hammer them concurrently and verify the byte accounting never drifts.
    static bool ConcurrentHostAndWorkerStayConsistent()
    {
        TestSteamNetworkingMessages wire;
        TestSteamNetworkingSockets sockets;
        NetworkingClient client{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
        client.m_serverSteamId = ServerId;
        client.m_cacheSyncId = { 77, 1 };
        client.m_socketsProbe.m_clientConnection = 1;
        client.m_socketsProbe.m_clientPeer = ServerId;
        client.m_socketsProbe.m_bound.store(true, std::memory_order_release);
        client.SetAuthTicket(7, Ticket, sizeof(Ticket));

        // A real SOCache delta, so SendHostEvent takes its normal path into
        // m_pending and charges m_pendingBytes like production inventory.
        std::vector<uint8_t> delta = Delta(1);
        EventData hostEvent{ static_cast<int>(HostEvent::NetMessage), ServerId, delta };
        hostEvent.generation = client.m_gcEventGeneration;

        std::atomic<bool> stop{ false };
        std::atomic<int> failures{ 0 };
        ServerGC gc;
        std::thread worker{ [&] {
            while (!stop.load(std::memory_order_acquire))
            {
                client.Tick(gc);
                std::this_thread::yield();
            }
        } };
        const auto start = std::chrono::steady_clock::now();
        uint32_t handle = 100;
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds{ 250 })
        {
            hostEvent.generation = client.m_gcEventGeneration;
            // Also feed valid music-kit state frames (non-protobuf private path)
            // and ticket churn through their public entry points.
            if ((handle & 3) == 0)
            {
                uint8_t frame[] = { 0, 0, 0, 0, 0 };
                // k_EMsgNetworkMusicKitMVPState with a minimal header.
                client.SendMessage(frame, sizeof(frame), std::chrono::steady_clock::now());
            }
            else
            {
                // Exercise the host-event enqueue path (m_pending/m_pendingBytes)
                // while the worker is inside Tick.
                client.SendHostEvent(hostEvent, std::chrono::steady_clock::now());
            }
            client.SetAuthTicket(handle, Ticket, sizeof(Ticket));
            if (handle % 5 == 0) client.ClearAuthTicket(handle);
            if (handle % 16 == 0) client.HandleSessionFailed(ServerId);
            ++handle;
        }
        stop.store(true, std::memory_order_release);
        worker.join();

        std::lock_guard<std::recursive_mutex> lock{ client.m_stateMutex };
        size_t pendingBytes = 0;
        auto copy = client.m_pending;
        while (!copy.empty()) { pendingBytes += copy.front().size(); copy.pop(); }
        if (pendingBytes != client.m_pendingBytes) failures.store(1);
        client.m_socketsProbe.Stop();
        return failures.load() == 0;
    }
    // After a Sockets session closes, the session falls back to Messages and
    // must be able to upgrade again on a fresh client offer (not stay latched
    // on socketsRequested, nor redial behind the offer gate).
    static bool ReupgradesAfterSocketClose()
    {
        TestSteamNetworkingMessages wire;
        TestSteamNetworkingSockets sockets;
        NetworkingServer server{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
        ServerGC gc;
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
        AdvanceServerPasses(server);
        auto &probe = server.m_socketsProbe;
        const auto id = server.CacheSyncId(ClientId);
        auto ready = InventorySync::BuildSocketsReady(id, InventorySync::TransportSockets);
        // SocketsReady is handled internally by NetworkingServer and returns
        // false ("do not forward to GC"), so assert the dial side effects.
        server.HandleIncomingMessage(ClientId, ready.Data(), ready.Size());
        probe.ProcessCommands();
        probe.ServiceSync(std::chrono::steady_clock::now());
        if (sockets.lastHandle != 1) return false;
        auto &session = server.m_clients.at(ClientId);
        const auto epoch = session.authEpoch;
        probe.m_events.push_back({ NetworkingSocketsProbe::EventType::Connected, ClientId, epoch, 1 });
        server.DrainSockets(gc);
        if (session.transport != NetworkingServer::Transport::Sockets || !session.socket) return false;

        // Connection drops: back to Messages, no unrequested background redial,
        // and a fresh Ready offer starts a new dial.
        probe.m_events.push_back({ NetworkingSocketsProbe::EventType::Closed, ClientId, epoch, 1 });
        server.DrainSockets(gc);
        AdvanceServerPasses(server);
        probe.ProcessCommands();
        if (session.transport != NetworkingServer::Transport::Messages || session.socket
            || session.socketsRequested || sockets.lastHandle != 1)
        {
            return false;
        }

        server.HandleIncomingMessage(ClientId, ready.Data(), ready.Size());
        probe.ProcessCommands();
        probe.ServiceSync(std::chrono::steady_clock::now());
        return sockets.lastHandle == 2 && probe.m_dials.at(ClientId).epoch == epoch;
    }

    static bool FailedUpgradeDialReleasesOfferSlot()
    {
        TestSteamNetworkingMessages wire;
        TestSteamNetworkingSockets sockets;
        sockets.dialFails = true;
        NetworkingServer server{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
        ServerGC gc;
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
        auto &probe = server.m_socketsProbe;
        const auto id = server.CacheSyncId(ClientId);
        auto ready = InventorySync::BuildSocketsReady(id, InventorySync::TransportSockets);
        server.HandleIncomingMessage(ClientId, ready.Data(), ready.Size());
        if (!server.m_clients.at(ClientId).socketsRequested) return false;
        probe.ProcessCommands();
        probe.ServiceSync(std::chrono::steady_clock::now());
        // The real failed-dial path must stamp the closure with this attempt.
        if (probe.m_events.empty()
            || probe.m_events.back().attempt != server.m_clients.at(ClientId).dialAttempt) return false;
        server.DrainSockets(gc);
        return !server.m_clients.at(ClientId).socketsRequested
            && server.m_clients.at(ClientId).transport == NetworkingServer::Transport::Messages;
    }

    // A locally injected socket interruption must switch status replies to
    // Messages immediately, even before the SDK posts the Closed event.
    static bool InterruptSwitchesStatusToMessages()
    {
        TestSteamNetworkingMessages wire;
        TestSteamNetworkingSockets sockets;
        NetworkingServer server{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
        ServerGC gc;
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
        auto &probe = server.m_socketsProbe;
        const auto epoch = server.m_clients.at(ClientId).authEpoch;
        probe.m_events.push_back({ NetworkingSocketsProbe::EventType::Connected, ClientId, epoch, 1 });
        server.DrainSockets(gc);
        auto &session = server.m_clients.at(ClientId);
        if (session.transport != NetworkingServer::Transport::Sockets || !session.socket) return false;
        wire.sentPayloads.clear();
        server.InterruptSocket(ClientId, session);
        server.SendStatus(ClientId, session, NetworkingServer::StatusKind::BatchAck);
        if (session.transport != NetworkingServer::Transport::Messages || session.socket
            || wire.sentPayloads.size() != 1 || session.socketsRequested) return false;
        // While socketless, a Messages replayed ACK path must not send to a stale handle.
        return wire.closedSteamIds.empty();
    }

    // An upgrade-mode client still receives and answers the initial Messages
    // handshake. Rejecting SteamNetworkingMessagesSessionRequest because the
    // Sockets worker is enabled made that bootstrap impossible.
    static bool AcceptsMessagesSessionInUpgrade()
    {
        TestSteamNetworkingMessages wire;
        NetworkingClient client{ &wire, nullptr, nullptr, true, 0, false, 2000, false, false };
        SteamNetworkingIdentity serverIdentity;
        CSteamID gsSteamId{ 90100000000000001ull };
        serverIdentity.SetSteamID(gsSteamId);
        SteamNetworkingMessagesSessionRequest_t request{};
        request.m_identityRemote = serverIdentity;
        client.OnSessionRequest(&request);
        return wire.acceptedSteamIds == std::vector<uint64_t>{ 90100000000000001ull };
    }

    // The player-facing configuration is just networking_sockets_probe=1.
    // Receiving a server offer must announce readiness over Messages and leave
    // the client ready to accept the subsequent Sockets dial, without making
    // the client forced-Sockets (which would disable its Messages fallback).
    static bool ClientAnswersWithProbeOnly()
    {
        TestSteamNetworkingMessages wire;
        NetworkingClient client{ &wire, nullptr, nullptr, true, 0, false, 2000, false, false };
        client.SetAuthTicket(1, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        const InventorySync::SyncId id{ 42, 1 };
        GCMessageWrite connect{ k_EMsgNetworkConnect };
        connect.WriteUint32(sizeof(Ticket));
        connect.WriteData(Ticket, sizeof(Ticket));
        InventorySync::WriteConnectExtension(connect, id,
            InventorySync::TransportMessages | InventorySync::TransportSockets);
        GCMessageRead read{ 0, connect.Data(), connect.Size() };
        const auto now = std::chrono::steady_clock::now();
        if (!client.HandleMessage(nullptr, ServerId, read, now)) return false;
        if (wire.sentPayloads.size() != 1) return false;
        GCMessageRead sent{ 0, wire.sentPayloads[0].data(), static_cast<uint32_t>(wire.sentPayloads[0].size()) };
        InventorySync::SyncId announced;
        uint32_t transports{};
        return InventorySync::ReadSocketsReady(sent, announced, transports)
            && announced == id && transports == (InventorySync::TransportMessages | InventorySync::TransportSockets)
            && client.m_socketsProbe.SyncEnabled() && !client.m_socketsProbe.ForcedSync()
            && client.m_socketsProbe.UpgradeEnabled() && client.m_socketsProbe.m_allowIncoming
            && !client.UseSockets();
    }

    static bool Run()
    {
    using namespace std::chrono_literals;
    TestSteamNetworkingMessages wire;
    TestSteamNetworkingSockets sockets;
    NetworkingServer server{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
    server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
    AdvanceServerPasses(server);
    auto &probe = server.m_socketsProbe;
    if (!probe.UpgradeEnabled() || probe.ForcedSync()) return false;
    // Execute queued work as the worker would. Authentication alone must not
    // dial, create a connection, or spend dial state in upgrade mode.
    probe.ProcessCommands();
    if (sockets.lastHandle || sockets.polls || !probe.m_serverConnections.empty() || !probe.m_dials.empty()) return false;

    // A legacy peer only ever answers the content of the handshake. It must
    // keep its inventory over Messages and must not be dialled.
    server.Update(std::chrono::steady_clock::now() + 10s);
    if (!probe.m_commands.empty()) return false;

    const auto id = server.CacheSyncId(ClientId);
    auto ready = InventorySync::BuildSocketsReady(id,
        InventorySync::TransportMessages | InventorySync::TransportSockets);
    if (server.HandleIncomingMessage(ClientId, ready.Data(), ready.Size())) return false;
    if (probe.m_commands.size() != 1
        || probe.m_commands.front().type != NetworkingSocketsProbe::CommandType::Connect
        || probe.m_commands.front().steamId != ClientId) return false;

    // A stale generation must not trigger a second dial.
        probe.ProcessCommands();
        probe.ServiceSync(std::chrono::steady_clock::now());
        if (sockets.lastHandle != 1 || probe.m_commands.size() || sockets.polls) return false;
        InventorySync::SyncId stale{ id.instance, id.generation - 1 };
        auto late = InventorySync::BuildSocketsReady(stale, InventorySync::TransportSockets);
        if (server.HandleIncomingMessage(ClientId, late.Data(), late.Size())) return false;
        return probe.m_commands.empty();
    }

    // A closure from an earlier dial attempt must not release the slot of a
    // newer pending attempt; only the matching attempt may.
    static bool StaleDialClosureIgnored()
    {
        TestSteamNetworkingMessages wire;
        TestSteamNetworkingSockets sockets;
        NetworkingServer server{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
        ServerGC gc;
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
        auto &probe = server.m_socketsProbe;
        const auto id = server.CacheSyncId(ClientId);
        auto ready = InventorySync::BuildSocketsReady(id, InventorySync::TransportSockets);
        server.HandleIncomingMessage(ClientId, ready.Data(), ready.Size());
        auto &session = server.m_clients.at(ClientId);
        if (!session.socketsRequested || !session.dialAttempt) return false;
        probe.m_events.push_back({ NetworkingSocketsProbe::EventType::Closed, ClientId,
            session.authEpoch, 42 });
        server.DrainSockets(gc);
        if (!session.socketsRequested) return false;
        // A stale handle-0 closure must not match either: the attempt stamp is
        // what decides an unbound closure, not just the missing handle.
        probe.m_events.push_back({ NetworkingSocketsProbe::EventType::Closed, ClientId,
            session.authEpoch, 0 });
        server.DrainSockets(gc);
        if (!session.socketsRequested) return false;
        probe.m_events.push_back({ NetworkingSocketsProbe::EventType::Closed, ClientId,
            session.authEpoch, 0, {}, session.dialAttempt });
        server.DrainSockets(gc);
        return !session.socketsRequested && session.transport == NetworkingServer::Transport::Messages;
    }

    // A cancellation on the game thread must stop outbound inventory at once,
    // not only when the worker gets around to applying the ticket change.
    static bool CancelAuthBlocksSendsUntilApplied()
    {
        TestSteamNetworkingMessages wire;
        NetworkingClient client{ &wire, nullptr, nullptr, true, 0, false, 2000, false, true };
        client.SetAuthTicket(1, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        client.m_tickets[1].steamId = ServerId;
        {
            std::lock_guard lock{ client.m_ticketMutex };
            client.m_ticketPeers[1] = ServerId;
        }
        client.m_serverSteamId = ServerId;
        if (client.SendRaw(Ticket, sizeof(Ticket)) != k_EResultOK) return false;
        client.ClearAuthTicket(1);
        if (!client.m_ticketRevocationPending.load()) return false;
        if (client.SendRaw(Ticket, sizeof(Ticket)) != k_EResultNoConnection) return false;
        client.ApplyTicketChanges();
        if (client.m_ticketRevocationPending.load() || client.m_serverSteamId) return false;

        // Interleaving window: ticket peer is associated before m_serverSteamId
        // is published, and cancellation lands inside that window.
        client.SetAuthTicket(4, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        client.m_tickets[4].steamId = ServerId;
        {
            std::lock_guard lock{ client.m_ticketMutex };
            client.m_ticketPeers[4] = ServerId;
        }
        client.m_serverSteamId = 0;
        client.ClearAuthTicket(4);
        if (!client.m_ticketRevocationPending.load()) return false;
        client.PublishServer(ServerId);
        if (!client.m_ticketRevocationPending.load()) return false;
        if (client.SendRaw(Ticket, sizeof(Ticket)) != k_EResultNoConnection) return false;
        client.ApplyTicketChanges();
        return !client.m_ticketRevocationPending.load() && !client.m_serverSteamId;
    }

    // Cancellation during the first-handshake window, both before ticket-peer
    // association and after association before server publication, must still
    // block sends once the server is published until removal is applied.
    static bool CancelDuringHandshakeBlocksAfterPublish()
    {
        // (a) Cancellation lands before ticket-peer association.
        {
            TestSteamNetworkingMessages wire;
            TestSteamNetworkingSockets sockets;
            NetworkingClient client{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
            client.SetAuthTicket(1, Ticket, sizeof(Ticket));
            client.ApplyTicketChanges();
            client.ClearAuthTicket(1);
            if (client.m_ticketRevocationPending.load()) return false; // peer unknown, nothing published

            GCMessageWrite connect{ k_EMsgNetworkConnect };
            connect.WriteUint32(sizeof(Ticket));
            connect.WriteData(Ticket, sizeof(Ticket));
            InventorySync::WriteConnectExtension(connect, { 77, 1 },
                InventorySync::TransportMessages | InventorySync::TransportSockets);
            GCMessageRead read{ 0, connect.Data(), connect.Size() };
            client.HandleMessage(nullptr, ServerId, read, std::chrono::steady_clock::now());
            if (client.m_serverSteamId.load() != ServerId || !client.m_ticketRevocationPending.load()) return false;
            if (client.SendRaw(Ticket, sizeof(Ticket)) != k_EResultNoConnection) return false;
            // AnnounceSockets inside the handshake must also be gated.
            if (!wire.sentPayloads.empty()) return false;
            client.ApplyTicketChanges();
            if (client.m_ticketRevocationPending.load() || client.m_serverSteamId) return false;
        }
        // (b) Cancellation lands after peer association, before server publication.
        {
            TestSteamNetworkingMessages wire;
            TestSteamNetworkingSockets sockets;
            NetworkingClient client{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
            client.SetAuthTicket(1, Ticket, sizeof(Ticket));
            client.ApplyTicketChanges();
            client.m_tickets[1].steamId = ServerId;
            {
                std::lock_guard lock{ client.m_ticketMutex };
                client.m_ticketPeers[1] = ServerId;
            }
            client.m_serverSteamId = 0;
            client.ClearAuthTicket(1);
            client.PublishServer(ServerId);
            if (!client.m_ticketRevocationPending.load()) return false;
            if (client.SendRaw(Ticket, sizeof(Ticket)) != k_EResultNoConnection) return false;
            client.ApplyTicketChanges();
            if (client.m_ticketRevocationPending.load() || client.m_serverSteamId) return false;
        }
        return true;
    }

    // A batch detached before a newer cancellation must not acknowledge that
    // cancellation or reopen sends to the revoked server.
    static bool CancelGateSurvivesOlderBatch()
    {
        TestSteamNetworkingMessages wire;
        TestSteamNetworkingSockets sockets;
        NetworkingClient client{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
        client.SetAuthTicket(1, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        client.m_tickets[1].steamId = ServerId;
        {
            std::lock_guard lock{ client.m_ticketMutex };
            client.m_ticketPeers[1] = ServerId;
        }
        client.m_serverSteamId = ServerId;
        if (client.SendRaw(Ticket, sizeof(Ticket)) != k_EResultOK) return false;

        // Detach an older batch (ticket 2 only), then post the cancellation of
        // active ticket 1 before applying that detached batch.
        client.SetAuthTicket(2, Ticket, sizeof(Ticket));
        auto [batch, batchSeq] = client.DetachTicketChanges();
        client.ClearAuthTicket(1);
        client.ApplyDetachedTicketChanges(batchSeq, std::move(batch));
        if (!client.m_ticketRevocationPending.load()) return false;
        if (client.SendRaw(Ticket, sizeof(Ticket)) != k_EResultNoConnection) return false;
        client.ApplyTicketChanges();
        return !client.m_ticketRevocationPending.load() && !client.m_serverSteamId;
    }

    // Cancelling a ticket for a different server must neither close the
    // outbound gate nor drop queued/incoming traffic for the active server.
    static bool UnrelatedTicketCancelPreservesActiveTraffic()
    {
        TestSteamNetworkingMessages wire;
        TestSteamNetworkingSockets sockets;
        NetworkingClient client{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
        client.SetAuthTicket(1, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        client.m_tickets[1].steamId = ServerId;
        {
            std::lock_guard lock{ client.m_ticketMutex };
            client.m_ticketPeers[1] = ServerId;
        }
        client.m_serverSteamId = ServerId;
        client.m_cacheSyncId = { 42, 1 };
        client.m_cacheRevision = 1;
        const uint64_t generation = client.m_gcEventGeneration;

        const auto d1 = Delta(501);
        EventData event{ static_cast<int>(HostEvent::NetMessage), ServerId, d1, generation };
        client.SendHostEvent(event);
        // SendHostEvent pumps immediately, so the delta may now sit in m_inFlight.
        const auto envelopeCount = [&] {
            return (client.m_inFlight.empty() ? size_t{ 0 } : size_t{ 1 }) + client.m_pending.size();
        };
        const size_t queuedBefore = envelopeCount();
        if (!queuedBefore) return false;

        client.SetAuthTicket(2, Ticket, sizeof(Ticket));
        {
            std::lock_guard lock{ client.m_ticketMutex };
            client.m_ticketPeers[2] = ServerId + 1;
        }
        client.ClearAuthTicket(2);
        if (client.m_ticketRevocationPending.load()) return false;
        if (client.SendRaw(d1.data(), static_cast<uint32_t>(d1.size())) != k_EResultOK) return false;

        const auto d2 = Delta(502);
        EventData next{ static_cast<int>(HostEvent::NetMessage), ServerId, d2, generation };
        client.SendHostEvent(next);
        if (envelopeCount() != queuedBefore + 1 || client.m_gcEventGeneration != generation
            || client.m_serverSteamId.load() != ServerId) return false;

        client.ApplyTicketChanges();
        return client.m_serverSteamId.load() == ServerId
            && client.m_gcEventGeneration == generation
            && client.m_cacheSyncId == InventorySync::SyncId{ 42, 1 }
            && !client.m_ticketRevocationPending.load();
    }

    // An event queued on the host before cancellation still consumes its
    // backlog slot when discarded, and direct routing resumes after reauth.
    static bool CancelledEventReleasesBacklogSlot()
    {
        TestSteamNetworkingMessages wire;
        TestSteamNetworkingSockets sockets;
        NetworkingClient client{ &wire, &sockets, nullptr, true, 0, false, 2000, false, true };
        client.SetAuthTicket(1, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        client.m_tickets[1].steamId = ServerId;
        {
            std::lock_guard lock{ client.m_ticketMutex };
            client.m_ticketPeers[1] = ServerId;
        }
        client.m_serverSteamId = ServerId;
        client.m_cacheSyncId = { 43, 1 };
        const uint64_t oldGeneration = client.m_gcEventGeneration;
        EventData oldEvent{ static_cast<int>(HostEvent::NetMessage), ServerId, Delta(601), oldGeneration };
        if (client.RouteNetMessage(oldEvent)) return false;
        if (client.m_hostQueuedNetMessages.load() != 1) return false;

        // Cancel before draining the old event: the backlog slot must still be
        // released when the host later delivers it.
        client.ClearAuthTicket(1);
        if (!client.m_ticketRevocationPending.load()) return false;
        client.ApplyTicketChanges();
        client.SendHostEvent(oldEvent);
        if (client.m_hostQueuedNetMessages.load() != 0) return false;

        // Reauthorize and queue a new snapshot on the host, plus an old
        // still-undelivered event from before the session reset.
        client.SetAuthTicket(3, Ticket, sizeof(Ticket));
        client.ApplyTicketChanges();
        client.m_tickets[3].steamId = ServerId;
        {
            std::lock_guard lock{ client.m_ticketMutex };
            client.m_ticketPeers[3] = ServerId;
        }
        client.m_serverSteamId = ServerId;
        client.m_cacheSyncId = { 44, 1 };
        client.m_waitingSnapshot = true;
        client.m_gcEventGeneration++;
        CMsgSOCacheSubscribed snapshot;
        snapshot.set_version(1);
        EventData newSnapshot{ static_cast<int>(HostEvent::NetMessage), ServerId,
            Bytes(GCMessageWrite{ k_ESOMsg_CacheSubscribed, snapshot }), client.m_gcEventGeneration };
        client.m_hostQueuedNetMessages.fetch_add(1, std::memory_order_release); // old queued event
        if (client.RouteNetMessage(newSnapshot)) return false; // queues behind old slot (count = 2)
        if (client.m_hostQueuedNetMessages.load() != 2) return false;

        // Old event arrives first and fails its generation check after releasing
        // its own slot; the new snapshot's slot must still be counted.
        client.SendHostEvent(oldEvent);
        if (client.m_hostQueuedNetMessages.load() != 1 || client.m_waitingSnapshot != true) return false;

        // With Sockets now bound, a later delta must NOT bypass the queued snapshot.
        client.m_socketsProbe.m_bound.store(true, std::memory_order_release);
        EventData next{ static_cast<int>(HostEvent::NetMessage), ServerId, Delta(602), client.m_gcEventGeneration };
        if (client.RouteNetMessage(next)) return false; // must queue on host behind snapshot
        if (client.m_hostQueuedNetMessages.load() != 2 || !client.m_pending.empty() || !client.m_inFlight.empty())
            return false;

        // Once the snapshot drains, the backlog empties and deltas flow cleanly.
        client.SendHostEvent(newSnapshot);
        client.SendHostEvent(next);
        return client.m_hostQueuedNetMessages.load() == 0 && !client.m_waitingSnapshot;
    }

    // An SDK refusal for a full queue must not drop the frame: it stays first
    // in line and everything queued behind it on that connection waits too.
    static bool RefusedSendRetained()
    {
        using Probe = NetworkingSocketsProbe;
        TestSteamNetworkingSockets wire;
        Probe probe{ Probe::Role::Server };
        probe.Configure(&wire, nullptr, true, 0, false, 2000, true);
        probe.m_serverConnections[ClientId] = 1;
        probe.m_serverPeers[1] = ClientId;
        probe.m_dials[ClientId] = { 1 };
        const uint8_t payload[]{ 1, 2, 3 };
        if (probe.QueueSend(ClientId, 1, payload, sizeof(payload)) != k_EResultOK
            || probe.QueueSend(ClientId, 1, payload, sizeof(payload)) != k_EResultOK) return false;
        wire.sendResult = k_EResultLimitExceeded;
        probe.ProcessCommands();
        // The refused frame and the one behind it are both still pending.
        if (probe.m_commands.size() != 2 || wire.sent.size() != 1) return false;
        wire.sendResult = k_EResultOK;
        probe.ProcessCommands();
        return probe.m_commands.empty() && wire.sent.size() == 3;
    }

    // Small control frames must jump the inventory payload queue: with one
    // ordered connection, a queued batch would otherwise delay the reply that
    // lets the next revision go out.
    static bool ControlFramesOutrankPayloads()
    {
        TestSteamNetworkingMessages wire;
        NetworkingServer server{ &wire, nullptr, nullptr, true, 0, false, 2000, true };
        server.ClientConnected(ClientId, Ticket, sizeof(Ticket));
        auto &session = server.m_clients.at(ClientId);
        session.socket = 7;
        session.deferProbe = false;
        session.nextConnect = std::chrono::steady_clock::now() - std::chrono::seconds{ 1 };
        auto &probe = server.m_socketsProbe;
        probe.m_commands.clear();
        server.Update(std::chrono::steady_clock::now());
        if (probe.m_commands.empty() || !probe.m_commands.back().priority) return false;
        probe.m_commands.clear();
        server.SendMessage(ClientId, Ticket, sizeof(Ticket));
        return !probe.m_commands.empty() && !probe.m_commands.back().priority;
    }
};

// The connect extension stays readable in both directions: a v1 peer reports
// Supported with no capabilities, and a v2 peer reports the Sockets bit.
static bool ConnectExtensionNegotiatesTransports()
{
    GCMessageWrite v2{ k_EMsgNetworkConnect };
    v2.WriteUint32(0);
    InventorySync::WriteConnectExtension(v2, { 7, 9 },
        InventorySync::TransportMessages | InventorySync::TransportSockets);
    GCMessageRead reader{ 0, v2.Data(), v2.Size() };
    reader.ReadUint32();
    InventorySync::ConnectExtension parsed;
    if (InventorySync::ReadConnectExtension(reader, parsed) != InventorySync::ExtensionResult::Supported) return false;
    if (parsed.id != InventorySync::SyncId{ 7, 9 }
        || parsed.transports != (InventorySync::TransportMessages | InventorySync::TransportSockets)) return false;

    GCMessageWrite v1{ k_EMsgNetworkConnect };
    v1.WriteUint32(0);
    v1.WriteUint32(InventorySync::Magic);
    v1.WriteUint32(InventorySync::ExtensionBytes);
    v1.WriteUint32(InventorySync::VersionLegacy);
    InventorySync::WriteId(v1, { 7, 9 });
    GCMessageRead legacy{ 0, v1.Data(), v1.Size() };
    legacy.ReadUint32();
    if (InventorySync::ReadConnectExtension(legacy, parsed) != InventorySync::ExtensionResult::Supported) return false;
    return parsed.id == InventorySync::SyncId{ 7, 9 } && parsed.transports == 0;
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
    if (fixture.clientWire.sentPayloads.size() != 3) return false;
    const auto retry = now + std::chrono::milliseconds{ 2480 };
    fixture.client.Update(&fixture.clientGC, retry);
    if (fixture.clientWire.sentPayloads.size() != 4 || fixture.clientWire.sentPayloads.back() != inFlight
        || !fixture.Deliver(inFlight) || fixture.delivered.back() != first) return false;

    fixture.Status(fixture.serverWire.sentPayloads.back(), retry);
    if (fixture.clientWire.sentPayloads.size() != 5 || !fixture.Deliver(fixture.clientWire.sentPayloads.back())
        || fixture.delivered.back() != second) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back(), retry);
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
    AdvanceServerPasses(fixture.server);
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
    const auto before = fixture.serverWire.sentPayloads.size();
    fixture.server.HandleIncomingMessage(ClientId, request.data(), static_cast<uint32_t>(request.size()));
    fixture.server.Update();
    if (fixture.serverWire.sentPayloads.size() != before) return false;
    fixture.server.HandleIncomingMessage(ClientId, request.data(), static_cast<uint32_t>(request.size()));
    fixture.server.Update();
    if (fixture.serverWire.sentPayloads.size() != before + 1) return false;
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

static bool LateFirstBatchSurvivesTransportFailure()
{
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty()) return false;
    const auto &full = fixture.clientWire.sentPayloads.front();
    const auto id = fixture.server.CacheSyncId(ClientId);
    const auto transport = fixture.server.TransportGeneration(ClientId);
    fixture.server.HandleSessionFailed(ClientId);
    fixture.server.HandleSessionFailed(ClientId);
    if (!fixture.Deliver(full) || !fixture.Rejects(full)) return false;
    return fixture.server.TransportGeneration(ClientId) != transport && fixture.server.CacheSyncId(ClientId) == id
        && fixture.server.CacheRevision(ClientId) == 1 && fixture.delivered.size() == 1;
}

static bool FirstBatchCommitSurvivesTransportFailure()
{
    // RunCallbacks can report a failure before draining the worker's results.
    for (bool legacy : { false, true })
    {
        Fixture fixture;
        auto payload = BuildServerSocacheMessage(ClientId);
        const auto id = fixture.server.CacheSyncId(ClientId);
        if (!legacy)
        {
            InventorySync::Batch batch;
            batch.id = id;
            batch.full = true;
            batch.revision = 1;
            batch.messages = { payload };
            payload = Bytes(InventorySync::BuildBatch(batch));
        }
        const auto size = static_cast<uint32_t>(payload.size());
        if (!fixture.server.HandleIncomingMessage(ClientId, payload.data(), size)) return false;
        auto events = ValidateServerPayload(fixture.serverGC, ClientId, id.generation, payload.data(), size);
        if (!events) return false;
        fixture.server.HandleSessionFailed(ClientId);
        unsigned validated = 0;
        for (const auto &event : *events)
            if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
            {
                ++validated;
                const bool committed = fixture.server.DeliverValidatedEvent(event,
                    [&](uint32_t, std::vector<uint8_t> &&body) { fixture.delivered.push_back(std::move(body)); });
                if (committed == legacy) return false; // Raw snapshots cannot identify a lost transport.
            }
        if (validated != 1 || fixture.delivered.size() != (legacy ? 0u : 1u)
            || fixture.server.CacheReady(ClientId) == legacy) return false;
    }
    return true;
}

static bool FailedAckUsesScheduledRecovery()
{
    using namespace std::chrono_literals;
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty()) return false;
    const auto &full = fixture.clientWire.sentPayloads.front();
    const auto id = fixture.server.CacheSyncId(ClientId);
    auto &wire = fixture.serverWire;
    wire.queuedSendResults = { k_EResultNoConnection, k_EResultConnectFailed, k_EResultLimitExceeded };
    if (!fixture.Deliver(full) || !fixture.Rejects(full)) return false;
    // Queue pressure on a replay is neither another disconnect nor a successful ACK.
    const auto transport = fixture.server.TransportGeneration(ClientId);
    if (!fixture.Rejects(full) || fixture.server.TransportGeneration(ClientId) != transport
        || fixture.delivered.size() != 1 || wire.sentFlags != std::vector<int>(4, NetMessageSendFlags)) return false;

    // No failure callback follows the broken ACKs. Only a paced CONNECT can
    // restart the transport, followed by one status for the retained baseline.
    const auto now = std::chrono::steady_clock::now();
    fixture.server.Update(now + 1s);
    if (wire.sentPayloads.size() != 4) return false;
    fixture.server.Update(now + 3s);
    if (wire.sentPayloads.size() != 5 || wire.sentFlags.back() != NetMessageHandshakeSendFlags
        || ConnectId(wire.sentPayloads.back()) != id) return false;
    AdvanceServerPasses(fixture.server, now + 3s);
    return wire.sentPayloads.size() == 6 && wire.sentFlags.back() == NetMessageSendFlags
        && wire.sentPayloads.back() == wire.sentPayloads[1] && fixture.server.CacheRevision(ClientId) == 1;
}

static bool BusyAckKeepsBlockedTrafficRecoverable()
{
    using namespace std::chrono_literals;
    for (bool firstBatch : { true, false })
    {
        Fixture fixture;
        auto &wire = fixture.serverWire;
        fixture.Connect(wire.sentPayloads.front());
        fixture.DrainClient();
        if (fixture.clientWire.sentPayloads.empty()) return false;
        if (!firstBatch)
        {
            if (!fixture.Deliver(fixture.clientWire.sentPayloads.front())) return false;
            fixture.Status(wire.sentPayloads.back());
            fixture.Queue(Delta());
        }
        const auto now = std::chrono::steady_clock::now();
        fixture.server.HandleSessionFailed(ClientId, now);
        const auto transport = fixture.server.TransportGeneration(ClientId);
        const auto id = fixture.server.CacheSyncId(ClientId);
        const auto before = wire.sentPayloads.size();
        fixture.server.SendMessage(ClientId, Ticket, sizeof(Ticket));
        wire.queuedSendResults = { k_EResultLimitExceeded };
        if (!fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
        fixture.server.Update(now + 1s);
        if (wire.sentPayloads.size() != before + 1 || fixture.server.TransportGeneration(ClientId) != transport)
            return false;
        fixture.server.Update(now + 3s);
        if (wire.sentPayloads.size() != before + 3 || ConnectId(wire.sentPayloads[before + 1]) != id
            || wire.sentPayloads.back() != std::vector<uint8_t>(Ticket, Ticket + sizeof(Ticket))) return false;
    }
    return true;
}

static bool TransportReconnectPreservesCacheBaseline()
{
    using namespace std::chrono_literals;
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
    const auto now = std::chrono::steady_clock::now();
    fixture.server.HandleSessionFailed(ClientId, now);
    fixture.serverWire.queuedSendResults = { k_EResultNoConnection };
    const auto serverSends = fixture.serverWire.sentPayloads.size();
    fixture.server.Update(now + 2379ms);
    if (fixture.serverWire.sentPayloads.size() != serverSends) return false;
    fixture.server.Update(now + 2380ms);
    if (fixture.serverWire.sentPayloads.size() != serverSends + 1) return false;
    const auto retry = now + 2380ms + 4280ms;
    fixture.server.Update(retry);
    if (fixture.serverWire.sentPayloads.size() != serverSends + 2) return false;
    const auto reconnect = fixture.serverWire.sentPayloads.back();
    if (ConnectId(reconnect) != cacheId || fixture.server.CacheSyncId(ClientId) != cacheId
        || !fixture.server.CacheReady(ClientId) || fixture.server.CacheRevision(ClientId) != 2
        || fixture.server.TransportGeneration(ClientId) == transportGeneration
        || fixture.serverWire.closedSteamIds != std::vector<uint64_t>{ ClientId }) return false;

    fixture.Connect(reconnect, retry);
    fixture.DrainClient(retry);
    if (fixture.clientWire.sentPayloads.size() != sentBeforeFailure + 1
        || fixture.clientWire.sentPayloads.back() != unacknowledged
        || !fixture.Rejects(unacknowledged) || fixture.delivered.size() != deliveredBeforeFailure) return false;

    fixture.Status(fixture.serverWire.sentPayloads.back(), retry);
    if (fixture.clientWire.sentPayloads.size() != sentBeforeFailure + 2) return false;
    const auto &continued = fixture.clientWire.sentPayloads.back();
    GCMessageRead reader{ 0, continued.data(), static_cast<uint32_t>(continued.size()) };
    InventorySync::Batch batch;
    return InventorySync::ReadBatch(reader, batch) && batch.id == cacheId && !batch.full
        && batch.baseRevision == 2 && batch.revision == 3 && fixture.Deliver(continued)
        && fixture.delivered.back() == nextDelta && fixture.server.CacheRevision(ClientId) == 3;
}

static bool ServerReconnectPreservesClientBackoff()
{
    using namespace std::chrono_literals;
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
    // Drop every fast retry, then interrupt the first idle interval.
    auto burstEnd = now;
    for (auto delay : { 2480ms, 3440ms, 6080ms, 12160ms, 31800ms })
    {
        burstEnd += delay;
        fixture.client.Update(&fixture.clientGC, burstEnd);
    }
    const auto beforeRecovery = fixture.clientWire.sentPayloads.size();
    if (beforeRecovery != initialSends + 5 || fixture.server.CacheRevision(ClientId) != 1) return false;

    fixture.server.HandleSessionFailed(ClientId, burstEnd);
    const auto serverSends = fixture.serverWire.sentPayloads.size();
    fixture.server.Update(burstEnd + 2380ms);
    if (fixture.serverWire.sentPayloads.size() != serverSends + 1
        || ConnectId(fixture.serverWire.sentPayloads.back()) != cacheId) return false;
    // Drop the first recovery handshake even though Steam accepted the send.
    const auto receivedAt = burstEnd + 2380ms + 4280ms;
    fixture.server.Update(receivedAt);
    const auto reconnect = fixture.serverWire.sentPayloads.back();
    if (fixture.serverWire.sentPayloads.size() != serverSends + 2 || ConnectId(reconnect) != cacheId) return false;

    const auto retryAt = burstEnd + 69000ms;
    fixture.Connect(reconnect, receivedAt);
    fixture.Connect(reconnect, receivedAt + 1s);
    fixture.server.Update(receivedAt + 1s);
    fixture.Status(fixture.serverWire.sentPayloads.back(), receivedAt + 1s);
    fixture.DrainClient(receivedAt + 1s);
    fixture.client.Update(&fixture.clientGC, retryAt - 1ms);
    if (fixture.clientWire.sentPayloads.size() != beforeRecovery) return false;

    fixture.client.Update(&fixture.clientGC, retryAt);
    if (fixture.clientWire.sentPayloads.size() != beforeRecovery + 1
        || fixture.clientWire.sentPayloads.back() != uncommitted
        || !fixture.Deliver(uncommitted) || fixture.delivered.back() != delta
        || fixture.server.CacheSyncId(ClientId) != cacheId || fixture.server.CacheRevision(ClientId) != 2) return false;

    const auto afterRecovery = fixture.serverWire.sentPayloads.size();
    fixture.server.Update(retryAt); // Periodic status is allowed; further handshakes are not.
    for (size_t i = afterRecovery; i < fixture.serverWire.sentPayloads.size(); ++i)
        if (ConnectId(fixture.serverWire.sentPayloads[i]).IsValid()) return false;
    return true;
}

static bool ClientRetriesSpreadAcrossSameServer()
{
    using namespace std::chrono_literals;
    Fixture fixture;
    fixture.server.ClientConnected(ClientId + 1, Ticket, sizeof(Ticket));
    AdvanceServerPasses(fixture.server);
    if (fixture.serverWire.sentPayloads.size() != 2) return false;
    const auto now = std::chrono::steady_clock::now();
    // Two independent clients see the same server ID but different generations.
    TestSteamNetworkingMessages secondWire;
    NetworkingClient second{ &secondWire };
    second.SetAuthTicket(11, Ticket, sizeof(Ticket));
    const auto &connect = fixture.serverWire.sentPayloads.back();
    second.HandleIncomingMessage(nullptr, ServerId, connect.data(), static_cast<uint32_t>(connect.size()), now);
    fixture.Connect(fixture.serverWire.sentPayloads.front(), now);
    fixture.DrainClient(now);
    auto snapshot = fixture.route;
    snapshot.buffer = BuildServerSocacheMessage(ClientId + 1);
    second.SendHostEvent(snapshot, now);
    if (secondWire.sentPayloads.size() != 1 || fixture.clientWire.sentPayloads.size() != 1) return false;
    second.Update(nullptr, now + 2s);
    fixture.client.Update(nullptr, now + 2s);
    if (secondWire.sentPayloads.size() != 2 || fixture.clientWire.sentPayloads.size() != 1) return false;
    fixture.client.Update(nullptr, now + 2480ms);
    return fixture.clientWire.sentPayloads.size() == 2;
}

static bool TenClientsRecoverAndCommitOnce()
{
    using namespace std::chrono_literals;
    struct Peer
    {
        TestSteamNetworkingMessages wire;
        NetworkingClient client{ &wire };
        unsigned commits{};
    };
    Peer peers[10];
    ServerGC gc;
    TestSteamNetworkingMessages wire;
    NetworkingServer server{ &wire };
    const auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < std::size(peers); ++i)
    {
        peers[i].client.SetAuthTicket(11, Ticket, sizeof(Ticket));
        server.ClientConnected(ClientId + i, Ticket, sizeof(Ticket), start);
    }
    AdvanceServerPasses(server, start, 3);
    AdvanceServerPasses(server, start + 1250ms, 3);
    if (wire.sentPayloads.size() != std::size(peers)) return false;
    // Lose the whole first wave and notify all ten failures at once.
    for (auto id : wire.sentSteamIds) server.HandleSessionFailed(id, start + 1250ms);
    AdvanceServerPasses(server, start + 4s, 3);
    const auto recovered = start + 5s;
    AdvanceServerPasses(server, recovered);
    const auto end = wire.sentPayloads.size();
    if (end != 2 * std::size(peers)) return false;

    for (size_t index = std::size(peers); index < end; ++index)
    {
        const auto id = wire.sentSteamIds[index];
        if (id < ClientId || id >= ClientId + std::size(peers)) return false;
        auto &peer = peers[id - ClientId];
        const auto &connect = wire.sentPayloads[index];
        peer.client.HandleIncomingMessage(nullptr, ServerId, connect.data(), static_cast<uint32_t>(connect.size()), recovered);
        EventData snapshot;
        snapshot.id = ServerId;
        snapshot.generation = 1;
        snapshot.buffer = BuildServerSocacheMessage(id);
        peer.client.SendHostEvent(snapshot, recovered);
        if (peer.wire.sentPayloads.size() != 1) return false;
        const auto &packet = peer.wire.sentPayloads.front();
        const auto size = static_cast<uint32_t>(packet.size());
        if (!server.HandleIncomingMessage(id, packet.data(), size)) return false;
        auto events = ValidateServerPayload(gc, id, server.CacheGeneration(id), packet.data(), size);
        if (!events) return false;
        for (const auto &event : *events)
            if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
                server.DeliverValidatedEvent(event, [&](uint32_t, std::vector<uint8_t> &&payload)
                    { if (payload == snapshot.buffer) ++peer.commits; });
        if (peer.commits != 1 || server.CacheRevision(id) != 1) return false;
    }

    // Drop every initial ACK. A replay must return a fresh ACK without a
    // second worker submission, and that ACK must stop this client's retries.
    for (size_t i = 0; i < std::size(peers); ++i)
    {
        auto &peer = peers[i];
        peer.client.Update(nullptr, recovered + 3s);
        if (peer.wire.sentPayloads.size() != 2 || peer.wire.sentPayloads[0] != peer.wire.sentPayloads[1]) return false;
        const auto &replay = peer.wire.sentPayloads.back();
        const auto before = wire.sentPayloads.size();
        if (server.HandleIncomingMessage(ClientId + i, replay.data(), static_cast<uint32_t>(replay.size()))
            || wire.sentPayloads.size() != before + 1 || wire.sentSteamIds.back() != ClientId + i) return false;
        const auto &ack = wire.sentPayloads.back();
        peer.client.HandleIncomingMessage(nullptr, ServerId, ack.data(), static_cast<uint32_t>(ack.size()), recovered + 3s);
        peer.client.Update(nullptr, recovered + 60s);
        if (peer.wire.sentPayloads.size() != 2) return false;
    }
    return true;
}

static bool ClientOrdinaryRetries()
{
    using namespace std::chrono_literals;
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (!fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back());
    const auto now = std::chrono::steady_clock::now();
    auto &wire = fixture.clientWire;
    const auto before = wire.sentPayloads.size();
    const auto payload = Bytes(GCMessageWrite{ k_EMsgGCClientHello, CMsgClientHello{} });
    wire.sendResult = k_EResultNoConnection;
    fixture.Queue(payload, now);
    fixture.Queue(payload, now);
    fixture.client.Update(nullptr, now + 959ms);
    if (wire.sentPayloads.size() != before + 1 || !wire.closedSteamIds.empty()) return false;
    fixture.client.Update(nullptr, now + 960ms);
    if (wire.sentPayloads.size() != before + 2 || !wire.closedSteamIds.empty()) return false;
    fixture.client.Update(nullptr, now + 2880ms);
    wire.sendResult = k_EResultOK;
    fixture.client.Update(nullptr, now + 30s);
    return wire.sentPayloads.size() == before + 3 && wire.sentPayloads.back() == payload
        && wire.sentFlags.back() == NetMessageSendFlags && wire.closedSteamIds == std::vector<uint64_t>{ ServerId };
}

static bool ClientBoundsRepeatedSessionFailures()
{
    using namespace std::chrono_literals;
    Fixture fixture;
    const auto now = std::chrono::steady_clock::now();
    fixture.Connect(fixture.serverWire.sentPayloads.front(), now);
    fixture.DrainClient(now);
    if (fixture.clientWire.sentPayloads.size() != 1) return false;
    const auto snapshot = fixture.clientWire.sentPayloads.front();
    auto retry = now;
    size_t sends = 1;
    for (auto delay : { 2480ms, 3440ms, 6080ms, 12160ms, 31800ms, 69000ms, 121200ms })
    {
        retry += delay;
        fixture.client.HandleSessionFailed(ServerId);
        fixture.client.Update(&fixture.clientGC, retry - 1ms);
        if (fixture.clientWire.sentPayloads.size() != sends) return false;
        fixture.client.HandleSessionFailed(ServerId);
        fixture.client.Update(&fixture.clientGC, retry);
        if (fixture.clientWire.sentPayloads.size() != ++sends || fixture.clientWire.sentPayloads.back() != snapshot)
            return false;
    }
    if (!fixture.Deliver(snapshot)) return false;
    fixture.Status(fixture.serverWire.sentPayloads.back(), retry);
    fixture.Queue(Delta(), retry);
    auto delta = fixture.clientWire.sentPayloads.back();
    fixture.client.HandleSessionFailed(ServerId);
    fixture.client.Update(&fixture.clientGC, retry + 68999ms);
    if (fixture.clientWire.sentPayloads.size() != sends + 1) return false;
    fixture.client.Update(&fixture.clientGC, retry + 69000ms);
    return fixture.clientWire.sentPayloads.size() == sends + 2 && fixture.clientWire.sentPayloads.back() == delta;
}

static bool TransportRecoveryProbesAreBounded()
{
    using namespace std::chrono_literals;
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty() || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    const auto cacheId = fixture.server.CacheSyncId(ClientId);

    auto now = std::chrono::steady_clock::now();
    fixture.server.HandleSessionFailed(ClientId, now);
    for (auto delay : { 2380ms, 4280ms, 6320ms, 15360ms, 34800ms, 46800ms, 118800ms })
    {
        now += delay;
        const auto sends = fixture.serverWire.sentPayloads.size();
        fixture.server.Update(now);
        if (fixture.serverWire.sentPayloads.size() != sends + 1
            || ConnectId(fixture.serverWire.sentPayloads.back()) != cacheId) return false;
        // Each probe fails before its follow-up status can be sent. That status
        // must not implicitly restart the failed session on the next callback.
        fixture.server.HandleSessionFailed(ClientId, now);
        fixture.server.Update(now + 1ms);
        if (fixture.serverWire.sentPayloads.size() != sends + 1) return false;
    }

    // Periodic status must not bypass the backoff.
    const auto afterFailure = fixture.serverWire.sentPayloads.size();
    now += 61s;
    fixture.server.Update(now);
    if (fixture.serverWire.sentPayloads.size() != afterFailure) return false;
    // A replay proves the peer is back but cannot restore spent fast credits.
    if (!fixture.Rejects(fixture.clientWire.sentPayloads.back())) return false;
    const auto sends = fixture.serverWire.sentPayloads.size();
    fixture.server.HandleSessionFailed(ClientId, now + 2ms);
    fixture.server.Update(now + 46801ms);
    if (fixture.serverWire.sentPayloads.size() != sends) return false;
    fixture.server.Update(now + 46802ms);
    if (fixture.serverWire.sentPayloads.size() != sends + 1
        || ConnectId(fixture.serverWire.sentPayloads.back()) != cacheId) return false;
    // A probe that did not fail still gets exactly one status for the retained revision.
    AdvanceServerPasses(fixture.server, now + 46803ms);
    if (fixture.serverWire.sentPayloads.size() != sends + 2) return false;
    const auto &payload = fixture.serverWire.sentPayloads.back();
    GCMessageRead reader{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
    InventorySync::Status status;
    return InventorySync::ReadStatus(reader, status) && status.id == cacheId && status.ready
        && status.revision == 1 && fixture.server.CacheSyncId(ClientId) == cacheId;
}

static bool MissedStatusDoesNotSurviveFailedProbe()
{
    using namespace std::chrono_literals;
    Fixture fixture;
    fixture.Connect(fixture.serverWire.sentPayloads.front());
    fixture.DrainClient();
    if (fixture.clientWire.sentPayloads.empty() || !fixture.Deliver(fixture.clientWire.sentPayloads.back())) return false;
    const auto now = std::chrono::steady_clock::now();
    const auto id = fixture.server.CacheSyncId(ClientId);
    auto &wire = fixture.serverWire;
    const auto before = wire.sentPayloads.size();
    fixture.server.HandleSessionFailed(ClientId, now);
    fixture.server.Update(now + 2380ms);
    // Skip the status pass: a stalled host wakes up at the next retry deadline.
    wire.sendResult = k_EResultNoConnection;
    const auto retry = now + 2380ms + 4280ms;
    fixture.server.Update(retry);
    if (wire.sentPayloads.size() != before + 2 || ConnectId(wire.sentPayloads.back()) != id
        || wire.closedSteamIds != std::vector<uint64_t>{ ClientId }) return false;
    wire.sendResult = k_EResultOK;
    fixture.server.Update(retry + 1ms);
    if (wire.sentPayloads.size() != before + 2) return false;
    fixture.server.Update(retry + 6320ms);
    return wire.sentPayloads.size() == before + 3 && ConnectId(wire.sentPayloads.back()) == id;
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
