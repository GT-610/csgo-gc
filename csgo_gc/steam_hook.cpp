// steam_hook.cpp - Bridge between the game and ClientGC/ServerGC
//
// This file contains:
// - Steam interface proxy classes that handle game calls
// - Game event listener classes for handling game events
// - Callback handling infrastructure for Steam API callbacks
// - Function interception logic using funchook
//
// Architecture flow:
//   Game -> SteamClientProxy -> Steam*Proxy classes -> ClientGC/ServerGC
//   Game -> CallbackHandlers -> Game events -> ClientGC/ServerGC
#include "stdafx.h"
#include "steam_hook.h"
#include "appid.h"
#include "gc_client.h"
#include "gc_server.h"
#include "inventory_sync_trace.h"
#include "local_user_stats.h"
#include "mm_probe.h"
#include "watch_passthrough.h"
#include "gcmm_native.h"
#include "panorama.h"
#include "platform.h"
#include "rcon_server.h"
#include "saved_item_shuffles.h"
#include <funchook.h>
#include <ctime>
#include <limits>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef SendMessage
#undef SendMessage
#endif
#endif

struct SteamNetworkingIdentity;

// defines STEAM_PRIVATE_API
#include <steam/steam_api_common.h>

#undef STEAM_PRIVATE_API // we need these public so we can proxy them
#define STEAM_PRIVATE_API(...) __VA_ARGS__

#include <steam/steam_api.h>
#include <steam/steam_gameserver.h>
#include <steam/isteamgamecoordinator.h>

// these should come after steam includes
#include "networking_client.h"
#include "networking_server.h"
#include "networking_sockets_probe.h"

// glue for the old interfaces below...
#define STEAM_METHOD_DESC(DESC) STEAM_DESC(DESC)
#define CALL_RESULT(RESULT_TYPE) STEAM_CALL_RESULT(RESULT_TYPE)
class ISteamMasterServerUpdater;
class ISteamUnifiedMessages;
typedef void (*SteamAPI_PostAPIResultInProcess_t)(SteamAPICall_t, void *, uint32, int);

static ISteamClient *s_actualSteamClient;

// The dedicated server pipe is shared by the version-specific interface proxies.
static HSteamPipe s_serverSteamPipe;

// UserStatsReceived_t fails with the new csgo appid, which causes gc callbacks to not run
// to work around this, handle user stats requests when running under this appid specifically
// we also need to update serverbrowser to allow for appids over 900...
static void CheckServerBrowserPatch()
{
    static bool attempted = false;

    if (attempted)
    {
        return;
    }

    attempted = true;

    if (AppId::IsOriginal())
    {
        // no need for this patch
        return;
    }

    if (!Platform::UpdateServerBrowserAppId(AppId::GetOverride()))
    {
        Platform::Print("serverbrowser update failed\n");
    }
    else
    {
        Platform::Print("serverbrowser update succeeded\n");
    }
}

// ============================================================================
// GC Message Queue - Thread-safe queue for GC messages
// ============================================================================

class GCMessageQueue
{
public:
    bool IsMessageAvailable(uint32_t &size)
    {
        if (m_messages.empty())
        {
            return false;
        }

        Message &message = m_messages.front();
        size = static_cast<uint32_t>(message.buffer.size());

        return true;
    }

    bool RetrieveMessage(uint32_t &type, void *buffer, uint32_t bufferSize, uint32_t &size)
    {
        if (m_messages.empty())
        {
            size = 0;
            return false;
        }

        Message &message = m_messages.front();
        type = message.type;
        size = static_cast<uint32_t>(message.buffer.size());

        if (bufferSize < message.buffer.size())
        {
            return false;
        }

        memcpy(buffer, message.buffer.data(), message.buffer.size());
        m_messages.pop();
        return true;
    }

    void AddMessage(uint32_t type, std::vector<uint8_t> &&buffer, uint64_t peer = 0, uint64_t generation = 0)
    {
        Message &dest = m_messages.emplace();
        dest.type = type;
        dest.buffer = std::move(buffer);
        dest.peer = peer;
        dest.generation = generation;
    }

    void DiscardStale(const std::function<bool(uint64_t, uint64_t)> &current)
    {
        while (!m_messages.empty() && m_messages.front().generation
            && !current(m_messages.front().peer, m_messages.front().generation)) m_messages.pop();
    }

private:
    struct Message
    {
        uint32_t type{};
        std::vector<uint8_t> buffer;
        uint64_t peer{};
        uint64_t generation{};
    };

    std::queue<Message> m_messages;
};

// ============================================================================
// GC Wrapper - Manages ClientGC/ServerGC instances and networking
// ============================================================================

template<typename GC, typename Networking>
class GCWrapper final
{
public:
    template<typename... Args>
    GCWrapper(ISteamNetworkingMessages *networkingMessages,
        ISteamNetworkingSockets *networkingSockets, ISteamNetworkingUtils *networkingUtils,
        bool socketsProbeEnabled, uint32_t pauseCallbacksMs, bool singleClose, uint32_t redialDelayMs,
        HSteamPipe steamPipe, HSteamUser steamUser, Args &&...args)
        : m_networking{ networkingMessages, networkingSockets, networkingUtils,
            socketsProbeEnabled, pauseCallbacksMs, singleClose, redialDelayMs,
            GetConfig().m_networkingSocketsProbeSync,
            GetConfig().m_networkingSocketsProbeUpgrade }
        , m_gc{ std::forward<Args>(args)..., &m_networking }
        , m_steamPipe{ steamPipe }
        , m_steamUser{ steamUser }
    {
    }

    Networking m_networking;
    GC m_gc;
    GCMessageQueue m_messageQueue;
    HSteamPipe m_steamPipe;
    HSteamUser m_steamUser;
};

// these are in file scope for networking, callbacks and gc server
// client connect/disconnect notifications
static GCWrapper<ClientGC, NetworkingClient> *s_clientGC;
static GCWrapper<ServerGC, NetworkingServer> *s_serverGC;
static std::atomic<bool> s_serverSOCacheResetPending{};
static RconServer s_rconServer;

struct PendingMicroTransactionAuthorization
{
    uint64_t transactionId;
    std::chrono::steady_clock::time_point notBefore;
};

static std::optional<PendingMicroTransactionAuthorization> s_pendingMicroTransactionAuthorization;
constexpr auto MicroTransactionAuthorizationDelay = std::chrono::milliseconds{ 150 };

// The game hides/grabs the mouse while it waits for the overlay checkout. Restoring
// right as the purchase finalizes can be undone by the game's own post-purchase UI
// handling, so wait a moment first.
static std::optional<std::chrono::steady_clock::time_point> s_pendingCursorRestore;
constexpr auto CursorRestoreDelay = std::chrono::milliseconds{ 500 };

struct PlayerInfo
{
    uint64_t version;
    uint64_t xuid;
    char name[128];
    int userId;
    char guid[33];
    uint32_t friendsId;
    char friendsName[128];
    bool fakePlayer;
    bool isHltv;
    uint32_t customFiles[4];
    unsigned char filesDownloaded;
};

class IGameEvent
{
public:
    virtual ~IGameEvent() = default;
    virtual const char *GetName() const = 0;
    virtual bool IsReliable() const = 0;
    virtual bool IsLocal() const = 0;
    virtual bool IsEmpty(const char *keyName = nullptr) const = 0;
    virtual bool GetBool(const char *keyName = nullptr, bool defaultValue = false) const = 0;
    virtual int GetInt(const char *keyName = nullptr, int defaultValue = 0) const = 0;
    virtual uint64_t GetUint64(const char *keyName = nullptr, uint64_t defaultValue = 0) const = 0;
    virtual float GetFloat(const char *keyName = nullptr, float defaultValue = 0.0f) const = 0;
    virtual const char *GetString(const char *keyName = nullptr, const char *defaultValue = "") const = 0;
    virtual const wchar_t *GetWString(const char *keyName = nullptr, const wchar_t *defaultValue = L"") const = 0;
    virtual const void *GetPtr(const char *keyName = nullptr) const = 0;
    virtual void SetBool(const char *keyName, bool value) = 0;
    virtual void SetInt(const char *keyName, int value) = 0;
};

class IGameEventListener2
{
public:
    virtual ~IGameEventListener2() = default;
    virtual void FireGameEvent(IGameEvent *event) = 0;
    virtual int GetEventDebugID() = 0;
};

class IGameEventManager2
{
public:
    virtual ~IGameEventManager2() = default;
    virtual int LoadEventsFromFile(const char *filename) = 0;
    virtual void Reset() = 0;
    virtual bool AddListener(IGameEventListener2 *listener, const char *name, bool serverSide) = 0;
    virtual bool FindListener(IGameEventListener2 *listener, const char *name) = 0;
    virtual void RemoveListener(IGameEventListener2 *listener) = 0;
};

class IVEngineClient
{
public:
    virtual void Unused0() = 0;
    virtual void Unused1() = 0;
    virtual void Unused2() = 0;
    virtual void Unused3() = 0;
    virtual void Unused4() = 0;
    virtual void Unused5() = 0;
    virtual void Unused6() = 0;
    virtual void Unused7() = 0;
    virtual bool GetPlayerInfo(int entNum, PlayerInfo *info) = 0;
    virtual int GetPlayerForUserID(int userId) = 0;
    virtual void *TextMessageGet(const char *name) = 0;
    virtual bool Con_IsVisible() = 0;
    virtual int GetLocalPlayer() = 0;
};

using CreateInterfaceFn = void *(*)(const char *name, int *returnCode);

constexpr const char *GameEventManagerVersion = "GAMEEVENTSMANAGER002";
constexpr const char *VEngineClientVersion = "VEngineClient014";
constexpr int EventDebugIdInit = 42;

static CreateInterfaceFn s_engineFactory;
static IGameEventManager2 *s_gameEventManager;
static IVEngineClient *s_engineClient;

// ============================================================================
// Game Event Listeners - Handle game events and forward to GC
// ============================================================================

class ClientGameEventListener final : public IGameEventListener2
{
public:
    void FireGameEvent(IGameEvent *event) override
    {
        if (!event || !s_clientGC || !s_engineClient)
        {
            return;
        }

        const char *eventName = event->GetName();
        if (!strcmp(eventName, "round_start"))
        {
            int localPlayer = s_engineClient->GetLocalPlayer();
            if (localPlayer <= 0)
            {
                return;
            }

            PlayerInfo playerInfo{};
            if (!s_engineClient->GetPlayerInfo(localPlayer, &playerInfo) || playerInfo.userId <= 0)
            {
                return;
            }

            Platform::Print("Listener syncing local music kit state on round_start: userid=%d\n", playerInfo.userId);
            s_clientGC->m_gc.PostToGC(GCEvent::SyncLocalPlayerMusicKitState,
                0,
                &playerInfo.userId,
                sizeof(playerInfo.userId));
            return;
        }

        if (strcmp(eventName, "round_mvp"))
        {
            return;
        }

        int localPlayer = s_engineClient->GetLocalPlayer();
        if (localPlayer <= 0)
        {
            return;
        }

        PlayerInfo playerInfo{};
        if (!s_engineClient->GetPlayerInfo(localPlayer, &playerInfo))
        {
            return;
        }

        if (event->GetInt("userid") != playerInfo.userId)
        {
            return;
        }

        int musickitmvps = event->GetInt("musickitmvps");
        if (musickitmvps <= 0)
        {
            musickitmvps = static_cast<int>(s_clientGC->m_gc.LocalPlayerMusicKitMVPsForRoundMVPEvent());
            if (musickitmvps > 0)
            {
                event->SetInt("musickitmvps", musickitmvps);
                Platform::Print("Listener added local musickitmvps to round_mvp: %d\n", musickitmvps);
            }
        }

        Platform::Print("Listener saw local round_mvp: userid=%d reason=%d musickitmvps=%d\n",
            playerInfo.userId,
            event->GetInt("reason"),
            musickitmvps);

        s_clientGC->m_gc.PostToGC(GCEvent::SyncLocalPlayerMusicKitState,
            0,
            &playerInfo.userId,
            sizeof(playerInfo.userId));
        s_clientGC->m_gc.PostToGC(GCEvent::LocalPlayerRoundMVP, 0, nullptr, 0);
    }

    int GetEventDebugID() override
    {
        return EventDebugIdInit;
    }
};

static std::mutex s_serverGCLifecycleMutex;

class ServerRoundMVPEventListener final : public IGameEventListener2
{
public:
    void FireGameEvent(IGameEvent *event) override
    {
        if (event && !strcmp(event->GetName(), "server_spawn"))
        {
            s_serverSOCacheResetPending.store(true);
            return;
        }
        if (!event || strcmp(event->GetName(), "round_mvp"))
        {
            return;
        }

        std::lock_guard lifecycleLock{ s_serverGCLifecycleMutex };
        if (!s_serverGC)
        {
            return;
        }

        int userId = event->GetInt("userid");
        if (userId <= 0)
        {
            return;
        }

        int musickitmvps = 0;
        if (!s_serverGC->m_gc.RoundMVPMusicKitCountForUserId(userId, musickitmvps))
        {
            return;
        }

        event->SetInt("musickitmvps", musickitmvps);
        Platform::Print("Server listener added musickitmvps to round_mvp: userid=%d musickitmvps=%d\n",
            userId,
            musickitmvps);
    }

    int GetEventDebugID() override
    {
        return EventDebugIdInit;
    }
};

static ClientGameEventListener s_clientGameEventListener;
static ServerRoundMVPEventListener s_serverRoundMVPEventListener;
static std::mutex s_gameEventListenerMutex;
static bool s_clientRoundMVPListenerRegistered = false;
static bool s_clientRoundStartListenerRegistered = false;
static bool s_serverRoundMVPListenerRegistered = false;
static bool s_serverSpawnListenerRegistered = false;

static void InitializeClientGameInterfaces()
{
    if (s_engineFactory)
    {
        return;
    }

    s_engineFactory = reinterpret_cast<CreateInterfaceFn>(Platform::ModuleFactory("engine"));
    if (!s_engineFactory)
    {
        Platform::Print("engine CreateInterface not found\n");
        return;
    }

    s_gameEventManager = reinterpret_cast<IGameEventManager2 *>(s_engineFactory(GameEventManagerVersion, nullptr));
    s_engineClient = reinterpret_cast<IVEngineClient *>(s_engineFactory(VEngineClientVersion, nullptr));
}

static void UpdateClientGameEventListeners()
{
    std::lock_guard lock{ s_gameEventListenerMutex };
    InitializeClientGameInterfaces();

    if (!s_gameEventManager)
    {
        return;
    }

    // Keep client listener lifecycle tied to the local ClientGC so reconnects do not
    // leave stale listeners behind in engine.dll's event manager.
    if (s_clientGC)
    {
        if (!s_clientRoundMVPListenerRegistered)
        {
            if (s_gameEventManager->AddListener(&s_clientGameEventListener, "round_mvp", false))
            {
                s_clientRoundMVPListenerRegistered = true;
                Platform::Print("Registered round_mvp listener\n");
            }
            else
            {
                Platform::Print("Failed to register round_mvp listener\n");
            }
        }

        if (!s_clientRoundStartListenerRegistered)
        {
            if (s_gameEventManager->AddListener(&s_clientGameEventListener, "round_start", false))
            {
                s_clientRoundStartListenerRegistered = true;
                Platform::Print("Registered round_start listener\n");
            }
            else
            {
                Platform::Print("Failed to register round_start listener\n");
            }
        }
    }
    else if (s_clientRoundMVPListenerRegistered || s_clientRoundStartListenerRegistered)
    {
        s_gameEventManager->RemoveListener(&s_clientGameEventListener);
        if (s_clientRoundMVPListenerRegistered)
        {
            Platform::Print("Unregistered round_mvp listener\n");
        }
        if (s_clientRoundStartListenerRegistered)
        {
            Platform::Print("Unregistered round_start listener\n");
        }
        s_clientRoundMVPListenerRegistered = false;
        s_clientRoundStartListenerRegistered = false;
    }
}

static void UnregisterServerGameEventListener()
{
    std::lock_guard lock{ s_gameEventListenerMutex };
    if (!s_gameEventManager || (!s_serverRoundMVPListenerRegistered && !s_serverSpawnListenerRegistered))
    {
        return;
    }

    s_gameEventManager->RemoveListener(&s_serverRoundMVPEventListener);
    s_serverRoundMVPListenerRegistered = false;
    s_serverSpawnListenerRegistered = false;
    s_serverSOCacheResetPending.store(false);
    Platform::Print("Unregistered server-side round_mvp listener\n");
}

static void UpdateServerGameEventListener()
{
    std::lock_guard lock{ s_gameEventListenerMutex };
    InitializeClientGameInterfaces();

    if (!s_gameEventManager)
    {
        return;
    }

    bool serverGCLive;
    {
        std::lock_guard lifecycleLock{ s_serverGCLifecycleMutex };
        serverGCLive = s_serverGC != nullptr;
    }

    if (serverGCLive && !s_serverRoundMVPListenerRegistered)
    {
        if (s_gameEventManager->AddListener(&s_serverRoundMVPEventListener, "round_mvp", true))
        {
            s_serverRoundMVPListenerRegistered = true;
            Platform::Print("Registered server-side round_mvp listener\n");
        }
        else
        {
            Platform::Print("Failed to register server-side round_mvp listener\n");
        }
    }
    if (serverGCLive && !s_serverSpawnListenerRegistered)
    {
        s_serverSpawnListenerRegistered = s_gameEventManager->AddListener(
            &s_serverRoundMVPEventListener, "server_spawn", true);
    }
    if (!serverGCLive && (s_serverRoundMVPListenerRegistered || s_serverSpawnListenerRegistered))
    {
        s_gameEventManager->RemoveListener(&s_serverRoundMVPEventListener);
        s_serverRoundMVPListenerRegistered = false;
        s_serverSpawnListenerRegistered = false;
        s_serverSOCacheResetPending.store(false);
        Platform::Print("Unregistered server-side round_mvp listener\n");
    }
}

// Fetched when s_serverGC is initialized and cleared when it is destroyed.
static ISteamGameServer *s_steamGameServer;

// Steam refuses to hand out an interface when the running steamclient build is
// not compatible with this game build, or when the pipe logged in without the
// requested version. That is reported here instead of being fatal: the GC is
// only one part of the process, and terminating it took down a dedicated server
// that Steam otherwise drove fine. There is also no useful fallback, because the
// GC talks to the game through these interfaces, so the affected side simply
// runs without a GC for the rest of the session.
static void ReportUnavailableGCInterface(const char *name)
{
    Platform::Print("Steam did not provide %s; running without a GC for this session\n", name);
}

// The lookups below return an empty result when Steam cannot provide the
// interface. Callers decide whether they can still run and report what is
// missing, so these stay silent to keep the per-frame paths quiet.
static uint64_t GetUserSteamId(HSteamPipe pipe, HSteamUser user)
{
    if (!s_actualSteamClient)
    {
        return 0;
    }

    ISteamUser *steamUser = s_actualSteamClient->GetISteamUser(user, pipe, STEAMUSER_INTERFACE_VERSION);
    if (!steamUser)
    {
        return 0;
    }

    CSteamID steamId = steamUser->GetSteamID();
    assert(steamId.IsValid());
    return steamId.ConvertToUint64();
}

static ISteamNetworkingMessages *GetSteamNetworkingMessages(HSteamPipe pipe, HSteamUser user)
{
    if (!s_actualSteamClient)
    {
        return nullptr;
    }

    return static_cast<ISteamNetworkingMessages *>(
        s_actualSteamClient->GetISteamGenericInterface(user, pipe, STEAMNETWORKINGMESSAGES_INTERFACE_VERSION));
}

static ISteamGameServer *GetSteamGameServer(HSteamPipe pipe, HSteamUser user)
{
    if (!s_actualSteamClient)
    {
        return nullptr;
    }

    return s_actualSteamClient->GetISteamGameServer(user, pipe, STEAMGAMESERVER_INTERFACE_VERSION);
}

// ============================================================================
// Steam Interface Proxies - Intercept game calls to Steam API
// ============================================================================

class SteamGameCoordinatorProxy final
{
    const bool m_server;

    // Set once each entry point has published its trampoline. The coordinator
    // entry points are called every frame, and rebuilding the closures there would
    // allocate for no reason.
    bool m_sendInstalled{ false };
    bool m_availableInstalled{ false };
    bool m_retrieveInstalled{ false };

    // False when this side had no usable Steam interfaces at construction time.
    bool HasGC() const
    {
        return m_server ? s_serverGC != nullptr : s_clientGC != nullptr;
    }

    // Hands the original coordinator interface to the passthrough module so it can
    // both forward requests and drain the replies the real GC queues up. Each entry
    // point installs its own trampoline, because the original is only callable
    // through the trampoline matching its own signature. Repeating this is free:
    // the module keeps the trampolines until they are detached.
    template<typename Orig>
    void InstallSend(Orig original)
    {
        if (m_sendInstalled)
        {
            return;
        }

        m_sendInstalled = true;
        WatchPassthrough::AttachSend(original.self,
            [original](uint32_t type, const void *data, uint32_t size) {
                return static_cast<int>(original(type, data, size));
            });
    }

    template<typename Orig>
    void InstallAvailable(Orig original)
    {
        if (m_availableInstalled)
        {
            return;
        }

        m_availableInstalled = true;
        WatchPassthrough::AttachAvailable(original.self, [original](uint32_t *size) {
            return original(size);
        });
    }

    template<typename Orig>
    void InstallRetrieve(Orig original)
    {
        if (m_retrieveInstalled)
        {
            return;
        }

        m_retrieveInstalled = true;
        WatchPassthrough::AttachRetrieve(original.self,
            [original](uint32_t *type, void *dest, uint32_t destSize, uint32_t *size) {
                return static_cast<int>(original(type, dest, destSize, size));
            });
    }

    // Watches only. The hello is forwarded so the real GC considers this client
    // connected, but the local GC still answers it: the game's welcome, inventory
    // and everything else stays with us.
    bool ForwardHello(uint32_t type, const void *data, uint32_t size)
    {
        return WatchPassthrough::Forward(type, data, size);
    }

    // Returns true when the request now belongs to the real GC, in which case the
    // local GC must not answer it as well.
    bool ForwardRequest(uint32_t type, const void *data, uint32_t size)
    {
        return WatchPassthrough::Forwards(type) && WatchPassthrough::Forward(type, data, size);
    }

public:
    SteamGameCoordinatorProxy(HSteamPipe pipe, HSteamUser user)
        : m_server{ pipe == s_serverSteamPipe }
    {
        // The GC runs on these interfaces, so a missing one means this side has
        // to run without a GC. Everything below tolerates the wrappers staying
        // null for the rest of the session.
        ISteamNetworkingMessages *networkingMessages = GetSteamNetworkingMessages(pipe, user);
        if (!networkingMessages)
        {
            ReportUnavailableGCInterface(STEAMNETWORKINGMESSAGES_INTERFACE_VERSION);
            return;
        }

        if (m_server)
        {
            assert(!s_serverGC);

            s_steamGameServer = GetSteamGameServer(pipe, user);
            if (!s_steamGameServer)
            {
                // Without this we cannot tell whether the server is logged on,
                // which the server GC relies on before it publishes anything.
                ReportUnavailableGCInterface(STEAMGAMESERVER_INTERFACE_VERSION);
                return;
            }

            const bool socketsProbeEnabled = GetConfig().m_networkingSocketsProbe;
            auto *networkingSockets = socketsProbeEnabled
                ? static_cast<ISteamNetworkingSockets *>(s_actualSteamClient->GetISteamGenericInterface(
                    user, pipe, STEAMNETWORKINGSOCKETS_INTERFACE_VERSION))
                : nullptr;
            auto *networkingUtils = socketsProbeEnabled
                ? static_cast<ISteamNetworkingUtils *>(s_actualSteamClient->GetISteamGenericInterface(
                    user, pipe, STEAMNETWORKINGUTILS_INTERFACE_VERSION))
                : nullptr;
            auto *serverGC = new GCWrapper<ServerGC, NetworkingServer>{
                networkingMessages, networkingSockets, networkingUtils, socketsProbeEnabled,
                GetConfig().m_networkingSocketsProbePauseCallbacksMs,
                GetConfig().m_networkingSocketsProbeSingleClose,
                GetConfig().m_networkingSocketsProbeRedialDelayMs, pipe, user };
            {
                std::lock_guard lifecycleLock{ s_serverGCLifecycleMutex };
                // Publish the pointer only after the wrapper is fully constructed;
                // the listener update path uses the same lock while observing it.
                s_serverGC = serverGC;
            }
            s_rconServer.SetServerCommandHandler(GCMM::ExecuteCommand);
        }
        else
        {
            assert(!s_clientGC);

            uint64_t steamId = GetUserSteamId(pipe, user);
            if (!steamId)
            {
                ReportUnavailableGCInterface(STEAMUSER_INTERFACE_VERSION);
                return;
            }

            const bool socketsProbeEnabled = GetConfig().m_networkingSocketsProbe;
            auto *networkingSockets = socketsProbeEnabled
                ? static_cast<ISteamNetworkingSockets *>(s_actualSteamClient->GetISteamGenericInterface(
                    user, pipe, STEAMNETWORKINGSOCKETS_INTERFACE_VERSION))
                : nullptr;
            auto *networkingUtils = socketsProbeEnabled
                ? static_cast<ISteamNetworkingUtils *>(s_actualSteamClient->GetISteamGenericInterface(
                    user, pipe, STEAMNETWORKINGUTILS_INTERFACE_VERSION))
                : nullptr;
            s_clientGC = new GCWrapper<ClientGC, NetworkingClient>{
                networkingMessages, networkingSockets, networkingUtils, socketsProbeEnabled,
                GetConfig().m_networkingSocketsProbePauseCallbacksMs,
                GetConfig().m_networkingSocketsProbeSingleClose, 0, pipe, user, steamId };
            s_rconServer.RegisterClient(&s_clientGC->m_gc);
        }
    }

    ~SteamGameCoordinatorProxy()
    {
        if (m_server)
        {
            s_rconServer.SetServerCommandHandler({});
            UnregisterServerGameEventListener();
            {
                std::lock_guard lifecycleLock{ s_serverGCLifecycleMutex };
                delete s_serverGC;
                s_serverGC = nullptr;
            }

            s_steamGameServer = nullptr;
        }
        else
        {
            if (s_clientGC)
            {
                s_rconServer.UnregisterClient(&s_clientGC->m_gc);
            }

            WatchPassthrough::DetachAll();

            delete s_clientGC;
            s_clientGC = nullptr;
            s_pendingMicroTransactionAuthorization.reset();
            s_pendingCursorRestore.reset();
        }
    }

    EGCResults SendMessage(auto original, uint32 unMsgType, const void *pubData, uint32 cubData)
    {
        if (!HasGC())
        {
            // The game still calls this after we failed to start a GC, so report
            // the result Steam uses when no GC is reachable instead of trapping.
            return k_EGCResultNotLoggedOn;
        }

        MMProbe::Observe(m_server, true, unMsgType, pubData, cubData);

        if (!m_server && WatchPassthrough::IsEnabled())
        {
            InstallSend(original);

            if (WatchPassthrough::IsHello(unMsgType))
            {
                ForwardHello(unMsgType, pubData, cubData);
            }
            else if (WatchPassthrough::Forwards(unMsgType))
            {
                if (ForwardRequest(unMsgType, pubData, cubData))
                {
                    // The real GC owns the request. Suppress the local reply.
                    return k_EGCResultOK;
                }

                // The Steam call failed, so let the local GC answer.
                Platform::Print("watch passthrough: could not forward %s, answering locally\n",
                    MessageName(unMsgType & ~ProtobufMask));
            }
        }

        if (m_server)
        {
            s_serverGC->m_gc.PostToGC(GCEvent::Message, unMsgType, pubData, cubData);
        }
        else
        {
            s_clientGC->m_gc.PostToGC(GCEvent::Message, unMsgType, pubData, cubData);
        }

        return k_EGCResultOK;
    }

    bool IsMessageAvailable(auto original, uint32 *pcubMsgSize)
    {
        if (!HasGC())
        {
            return false;
        }

        if (!m_server && WatchPassthrough::IsEnabled())
        {
            InstallAvailable(original);
        }

        if (m_server)
        {
            s_serverGC->m_messageQueue.DiscardStale([](uint64_t peer, uint64_t generation)
                { return s_serverGC->m_networking.CacheGeneration(peer) == generation; });
            return s_serverGC->m_messageQueue.IsMessageAvailable(*pcubMsgSize);
        }
        else
        {
            return s_clientGC->m_messageQueue.IsMessageAvailable(*pcubMsgSize);
        }
    }

    EGCResults RetrieveMessage(auto original, uint32 *punMsgType, void *pubDest, uint32 cubDest, uint32 *pcubMsgSize)
    {
        if (!HasGC())
        {
            return k_EGCResultNoMessage;
        }

        if (!m_server && WatchPassthrough::IsEnabled())
        {
            InstallRetrieve(original);
        }

        bool result;

        if (m_server)
        {
            s_serverGC->m_messageQueue.DiscardStale([](uint64_t peer, uint64_t generation)
                { return s_serverGC->m_networking.CacheGeneration(peer) == generation; });
            result = s_serverGC->m_messageQueue.RetrieveMessage(*punMsgType, pubDest, cubDest, *pcubMsgSize);
        }
        else
        {
            result = s_clientGC->m_messageQueue.RetrieveMessage(*punMsgType, pubDest, cubDest, *pcubMsgSize);
        }

        if (!result)
        {
            if (cubDest < *pcubMsgSize)
            {
                return k_EGCResultBufferTooSmall;
            }

            return k_EGCResultNoMessage;
        }

        if (m_server && (*punMsgType & ProtobufMask) && InventorySync::IsSOCacheMessage(*punMsgType & ~ProtobufMask))
            InventorySync::Trace("retrieve", 0, *pcubMsgSize, *punMsgType & ~ProtobufMask);
        if (m_server && *punMsgType == (k_ESOMsg_CacheSubscribed | ProtobufMask))
            InventorySync::TraceLoadout("retrieve", pubDest, *pcubMsgSize);
        if (m_server && GetConfig().m_networkingSocketsProbe
            && (GetConfig().m_networkingSocketsProbeSingleClose || GetConfig().m_networkingSocketsProbeSync)
            && *punMsgType == (k_ESOMsg_CacheSubscribed | ProtobufMask))
        {
            Platform::Print("NetworkingServer: game retrieved SOCache subscription (%u bytes)\n", *pcubMsgSize);
        }
        MMProbe::Observe(m_server, false, *punMsgType, pubDest, *pcubMsgSize);

        return k_EGCResultOK;
    }
};

// stupid hack
constexpr SteamAPICall_t CheckSignatureCall = 0x6666666666666666;

// proxy to handle dll signature checks and avoid unnecessary security warnings
class SteamUtilsProxy final
{
public:
    bool IsAPICallCompleted(auto original, SteamAPICall_t hSteamAPICall, bool *pbFailed)
    {
        if (hSteamAPICall == CheckSignatureCall)
        {
            if (pbFailed)
            {
                *pbFailed = false;
            }

            return true;
        }

        if (SavedItemShuffles::IsWriteCall(hSteamAPICall)
            || SavedItemShuffles::IsReadCall(hSteamAPICall))
        {
            if (pbFailed)
            {
                *pbFailed = false;
            }

            return true;
        }

        return original(hSteamAPICall, pbFailed);
    }

    ESteamAPICallFailure GetAPICallFailureReason(auto original, SteamAPICall_t hSteamAPICall)
    {
        if (hSteamAPICall == CheckSignatureCall
            || SavedItemShuffles::IsWriteCall(hSteamAPICall)
            || SavedItemShuffles::IsReadCall(hSteamAPICall))
        {
            return k_ESteamAPICallFailureNone;
        }

        return original(hSteamAPICall);
    }

    bool GetAPICallResult(auto original, SteamAPICall_t hSteamAPICall, void *pCallback, int cubCallback, int iCallbackExpected, bool *pbFailed)
    {
        if (hSteamAPICall == CheckSignatureCall
            && cubCallback == sizeof(CheckFileSignature_t)
            && iCallbackExpected == CheckFileSignature_t::k_iCallback)
        {
            if (pbFailed)
            {
                *pbFailed = false;
            }

            CheckFileSignature_t result{};
            result.m_eCheckFileSignature = k_ECheckFileSignatureNoSignaturesFoundForThisApp;
            memcpy(pCallback, &result, sizeof(result));
            return true;
        }

        if (SavedItemShuffles::IsWriteCall(hSteamAPICall))
        {
            return SavedItemShuffles::GetWriteCallResult(hSteamAPICall,
                pCallback, cubCallback, iCallbackExpected, pbFailed);
        }

        if (SavedItemShuffles::IsReadCall(hSteamAPICall))
        {
            return SavedItemShuffles::GetReadCallResult(hSteamAPICall,
                pCallback, cubCallback, iCallbackExpected, pbFailed);
        }

        return original(hSteamAPICall, pCallback, cubCallback, iCallbackExpected, pbFailed);
    }

    SteamAPICall_t CheckFileSignature(auto, const char *)
    {
        // handle this
        return CheckSignatureCall;
    }
};

class SteamRemoteStorageProxy final
{
    bool UseLocalStorage(const char *path) const
    {
        return SavedItemShuffles::ShouldUseLocalStorage(AppId::GetOverride(), path);
    }

public:
    bool FileWrite(auto original, const char *pchFile, const void *pvData, int32 cubData)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile, pvData, cubData);
        }

        if (cubData < 0)
        {
            return false;
        }

        return SavedItemShuffles::FileWrite(pvData, static_cast<uint32_t>(cubData));
    }

    int32 FileRead(auto original, const char *pchFile, void *pvData, int32 cubDataToRead)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile, pvData, cubDataToRead);
        }

        return SavedItemShuffles::FileRead(pvData, cubDataToRead);
    }

    SteamAPICall_t FileWriteAsync(auto original, const char *pchFile, const void *pvData, uint32 cubData)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile, pvData, cubData);
        }

        return SavedItemShuffles::MakeWriteCall(
            SavedItemShuffles::FileWrite(pvData, cubData));
    }

    SteamAPICall_t FileReadAsync(auto original, const char *pchFile, uint32 nOffset, uint32 cubToRead)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile, nOffset, cubToRead);
        }

        return SavedItemShuffles::MakeReadCall(nOffset, cubToRead);
    }

    bool FileReadAsyncComplete(auto original, SteamAPICall_t hReadCall, void *pvBuffer, uint32 cubToRead)
    {
        if (!SavedItemShuffles::IsReadCall(hReadCall))
        {
            return original(hReadCall, pvBuffer, cubToRead);
        }

        return SavedItemShuffles::CompleteReadCall(hReadCall, pvBuffer, cubToRead);
    }

    bool FileForget(auto original, const char *pchFile)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile);
        }

        return SavedItemShuffles::FileForget();
    }

    bool FileDelete(auto original, const char *pchFile)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile);
        }

        return SavedItemShuffles::FileDelete();
    }

    bool FileExists(auto original, const char *pchFile)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile);
        }

        return SavedItemShuffles::FileExists();
    }

    bool FilePersisted(auto original, const char *pchFile)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile);
        }

        return SavedItemShuffles::FilePersisted();
    }

    int32 GetFileSize(auto original, const char *pchFile)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile);
        }

        return SavedItemShuffles::GetFileSize();
    }

    int64 GetFileTimestamp(auto original, const char *pchFile)
    {
        if (!UseLocalStorage(pchFile))
        {
            return original(pchFile);
        }

        return SavedItemShuffles::GetFileTimestamp();
    }
};

static std::vector<UserStatsReceived_t> s_userStatsReceivedCallbacks;
static std::vector<UserStatsStored_t> s_userStatsStoredCallbacks;
static std::vector<UserAchievementStored_t> s_userAchievementStoredCallbacks;

static uint64 LocalUserStatsGameId()
{
    return CGameID(AppId::GetOverride()).ToUint64();
}

static void QueueUserStatsReceivedCallback(uint64 steamId, EResult result)
{
    UserStatsReceived_t callback{};
    callback.m_nGameID = LocalUserStatsGameId();
    callback.m_eResult = result;
    callback.m_steamIDUser = CSteamID{ steamId };
    s_userStatsReceivedCallbacks.push_back(callback);
}

static void QueueUserStatsStoredCallback(EResult result)
{
    UserStatsStored_t callback{};
    callback.m_nGameID = LocalUserStatsGameId();
    callback.m_eResult = result;
    s_userStatsStoredCallbacks.push_back(callback);
}

static void QueueUserAchievementStoredCallback(const char *name,
    uint32 currentProgress = 0, uint32 maxProgress = 0)
{
    UserAchievementStored_t callback{};
    callback.m_nGameID = LocalUserStatsGameId();
    snprintf(callback.m_rgchAchievementName,
        sizeof(callback.m_rgchAchievementName), "%s", name);
    callback.m_nCurProgress = currentProgress;
    callback.m_nMaxProgress = maxProgress;
    s_userAchievementStoredCallbacks.push_back(callback);
}

class SteamUserStatsProxy final
{
public:
    SteamUserStatsProxy(HSteamPipe pipe, HSteamUser user)
        : m_steamId{ GetUserSteamId(pipe, user) }
        , m_store{ LocalUserStats::LocalPath }
    {
    }

    bool RequestCurrentStats(auto original)
    {
        if (!AppId::IsOriginal())
        {
            Platform::Print("Handling RequestCurrentStats for custom appid\n");
            LocalUserStats::LoadResult result = m_store.IsLoaded()
                ? LocalUserStats::LoadResult::Success
                : m_store.Load();
            bool success = result == LocalUserStats::LoadResult::Success
                || result == LocalUserStats::LoadResult::NotFound;
            if (!success)
            {
                Platform::Print("Loading local user stats failed (%d)\n",
                    static_cast<int>(result));
            }
            QueueUserStatsReceivedCallback(m_steamId,
                success ? k_EResultOK : k_EResultFail);
            return true;
        }

        return original();
    }

    bool GetStat(auto original, const char *name, int32 *value)
    {
        if (!AppId::IsOriginal())
        {
            return name && value && m_store.GetStat(name, *value);
        }
        return original(name, value);
    }

    bool GetStat(auto original, const char *name, float *value)
    {
        if (!AppId::IsOriginal())
        {
            return name && value && m_store.GetStat(name, *value);
        }
        return original(name, value);
    }

    bool SetStat(auto original, const char *name, int32 value)
    {
        if (!AppId::IsOriginal())
        {
            return name && m_store.SetStat(name, value);
        }
        return original(name, value);
    }

    bool SetStat(auto original, const char *name, float value)
    {
        if (!AppId::IsOriginal())
        {
            return name && m_store.SetStat(name, value);
        }
        return original(name, value);
    }

    bool GetAchievement(auto original, const char *name, bool *achieved)
    {
        if (!AppId::IsOriginal())
        {
            uint32 unlockTime{};
            return name && achieved
                && m_store.GetAchievement(name, *achieved, unlockTime);
        }
        return original(name, achieved);
    }

    bool GetAchievementAndUnlockTime(auto original, const char *name,
        bool *achieved, uint32 *unlockTime)
    {
        if (!AppId::IsOriginal())
        {
            return name && achieved && unlockTime
                && m_store.GetAchievement(name, *achieved, *unlockTime);
        }
        return original(name, achieved, unlockTime);
    }

    bool SetAchievement(auto original, const char *name)
    {
        if (!AppId::IsOriginal())
        {
            std::time_t currentTime = std::time(nullptr);
            uint32 unlockTime = currentTime > 0
                && static_cast<uint64_t>(currentTime) <= std::numeric_limits<uint32>::max()
                ? static_cast<uint32>(currentTime)
                : 0;
            return name && m_store.SetAchievement(name, unlockTime);
        }
        return original(name);
    }

    bool ClearAchievement(auto original, const char *name)
    {
        if (!AppId::IsOriginal())
        {
            return name && m_store.ClearAchievement(name);
        }
        return original(name);
    }

    bool StoreStats(auto original)
    {
        if (!AppId::IsOriginal())
        {
            if (!m_store.IsLoaded())
            {
                return false;
            }

            std::vector<std::string> storedAchievements;
            bool success = m_store.Save(storedAchievements);
            if (!success)
            {
                Platform::Print("Saving local user stats to %s failed\n",
                    LocalUserStats::LocalPath);
            }
            QueueUserStatsStoredCallback(success ? k_EResultOK : k_EResultFail);
            if (success)
            {
                for (const std::string &name : storedAchievements)
                {
                    QueueUserAchievementStoredCallback(name.c_str());
                }
            }
            return true;
        }
        return original();
    }

    bool IndicateAchievementProgress(auto original, const char *name,
        uint32 currentProgress, uint32 maxProgress)
    {
        if (!AppId::IsOriginal())
        {
            bool achieved{};
            uint32 unlockTime{};
            if (!name || !m_store.GetAchievement(name, achieved, unlockTime))
            {
                return false;
            }
            QueueUserAchievementStoredCallback(name, currentProgress, maxProgress);
            return true;
        }
        return original(name, currentProgress, maxProgress);
    }

    bool ResetAllStats(auto original, bool achievementsToo)
    {
        if (!AppId::IsOriginal())
        {
            if (!m_store.ResetAllStats(achievementsToo))
            {
                return false;
            }

            std::vector<std::string> storedAchievements;
            bool success = m_store.Save(storedAchievements);
            if (!success)
            {
                Platform::Print("Saving local user stats to %s failed\n",
                    LocalUserStats::LocalPath);
            }
            QueueUserStatsStoredCallback(success ? k_EResultOK : k_EResultFail);
            return success;
        }
        return original(achievementsToo);
    }

    SteamAPICall_t RequestUserStats(auto original, CSteamID steamIDUser)
    {
        if (!AppId::IsOriginal())
        {
            // not used by csgo, but warn anyway
            Platform::Print("RequestUserStats not handled for custom appid\n");
        }

        return original(steamIDUser);
    }

private:
    uint64 m_steamId;
    LocalUserStats::Store m_store;
};

class SteamGameServerProxy final
{
public:
    bool InitGameServer(auto original, uint32 unIP, uint16 usGamePort, uint16 usQueryPort, uint32 unFlags, AppId_t nGameAppId, const char *pchVersionString)
    {
        // no longer present in steamworks sdk
        constexpr uint32 k_unServerFlagSecure = 2;

        // disable secure mode for local servers
        unFlags &= ~k_unServerFlagSecure;

        // make sure we're up to date
        pchVersionString = "1.99.9.9";

        // The proxy must be initialized for the app ID selected by AppId.
        assert(nGameAppId == AppId::GetOverride());

        return original(unIP, usGamePort, usQueryPort, unFlags, nGameAppId, pchVersionString);
    }

    void SetGameTags(auto original, const char *pchGameTags)
    {
        std::string tags = pchGameTags ? pchGameTags : "";

        if (!tags.empty())
        {
            tags.append(",csgo_gc");
        }
        else
        {
            tags.append("csgo_gc");
        }

        original(tags.c_str());
    }

    EBeginAuthSessionResult BeginAuthSession(auto original, const void *pAuthTicket, int cbAuthTicket, CSteamID steamID)
    {
        EBeginAuthSessionResult result = original(pAuthTicket, cbAuthTicket, steamID);
        if (s_serverGC && result == k_EBeginAuthSessionResultOK)
        {
            s_serverGC->m_networking.ClientConnected(steamID.ConvertToUint64(), pAuthTicket, cbAuthTicket);
        }

        return result;
    }

    void EndAuthSession(auto original, CSteamID steamID)
    {
        if (s_serverGC)
        {
            s_serverGC->m_networking.ClientDisconnected(steamID.ConvertToUint64());

            // also remember to unsub from the socache!!! not sure if this does anything in newer builds though
            s_serverGC->m_gc.PostToGC(GCEvent::ClientSOCacheUnsubscribe, steamID.ConvertToUint64(), nullptr, 0);
        }

        original(steamID);
    }
};

class SteamUserProxy final
{
public:
    HAuthTicket GetAuthSessionTicket(auto original, void *pTicket, int cbMaxTicket, uint32 *pcbTicket)
    {
        HAuthTicket ticket = original(pTicket, cbMaxTicket, pcbTicket);
        if (s_clientGC && ticket != k_HAuthTicketInvalid)
        {
            s_clientGC->m_networking.SetAuthTicket(ticket, pTicket, *pcbTicket);
        }

        return ticket;
    }

    HAuthTicket GetAuthSessionTicket(auto original, void *pTicket, int cbMaxTicket, uint32 *pcbTicket, const SteamNetworkingIdentity *pSteamNetworkingIdentity)
    {
        HAuthTicket ticket = original(pTicket, cbMaxTicket, pcbTicket, pSteamNetworkingIdentity);
        if (s_clientGC && ticket != k_HAuthTicketInvalid)
        {
            s_clientGC->m_networking.SetAuthTicket(ticket, pTicket, *pcbTicket);
        }

        return ticket;
    }

    void CancelAuthTicket(auto original, HAuthTicket hAuthTicket)
    {
        if (s_clientGC)
        {
            s_clientGC->m_networking.ClearAuthTicket(hAuthTicket);
        }

        original(hAuthTicket);
    }
};

class SteamMatchmakingServersProxy final
{
public:
    static MatchMakingKeyValuePair_t *ModifyFilters(MatchMakingKeyValuePair_t *pchFilters, uint32 nFilters, std::vector<MatchMakingKeyValuePair_t> &buffer)
    {
        buffer.reserve(nFilters + 1);
        if (nFilters > 0)
        {
            buffer.assign(pchFilters, pchFilters + nFilters);
        }

        if (GetConfig().m_showCsgoGCServersOnly)
        {
            buffer.push_back({ "gametagsand", "csgo_gc" });
        }

        return buffer.data();
    }

    HServerListRequest RequestInternetServerList(auto original,
        AppId_t iApp,
        MatchMakingKeyValuePair_t **ppchFilters,
        uint32 nFilters,
        ISteamMatchmakingServerListResponse *pRequestServersResponse)
    {
        CheckServerBrowserPatch();

        std::vector<MatchMakingKeyValuePair_t> buffer;
        MatchMakingKeyValuePair_t *filters = ModifyFilters(*ppchFilters, nFilters, buffer);
        return original(iApp, &filters, static_cast<uint32>(buffer.size()), pRequestServersResponse);
    }

    HServerListRequest RequestLANServerList(auto original,
        AppId_t iApp,
        ISteamMatchmakingServerListResponse *pRequestServersResponse)
    {
        CheckServerBrowserPatch();

        return original(iApp, pRequestServersResponse);
    }

    HServerListRequest RequestFriendsServerList(auto original,
        AppId_t iApp,
        MatchMakingKeyValuePair_t **ppchFilters,
        uint32 nFilters,
        ISteamMatchmakingServerListResponse *pRequestServersResponse)
    {
        CheckServerBrowserPatch();

        std::vector<MatchMakingKeyValuePair_t> buffer;
        MatchMakingKeyValuePair_t *filters = ModifyFilters(*ppchFilters, nFilters, buffer);
        return original(iApp, &filters, static_cast<uint32>(buffer.size()), pRequestServersResponse);
    }

    HServerListRequest RequestFavoritesServerList(auto original,
        AppId_t iApp,
        MatchMakingKeyValuePair_t **ppchFilters,
        uint32 nFilters,
        ISteamMatchmakingServerListResponse *pRequestServersResponse)
    {
        CheckServerBrowserPatch();

        std::vector<MatchMakingKeyValuePair_t> buffer;
        MatchMakingKeyValuePair_t *filters = ModifyFilters(*ppchFilters, nFilters, buffer);
        return original(iApp, &filters, static_cast<uint32>(buffer.size()), pRequestServersResponse);
    }

    HServerListRequest RequestHistoryServerList(auto original,
        AppId_t iApp,
        MatchMakingKeyValuePair_t **ppchFilters,
        uint32 nFilters,
        ISteamMatchmakingServerListResponse *pRequestServersResponse)
    {
        CheckServerBrowserPatch();

        std::vector<MatchMakingKeyValuePair_t> buffer;
        MatchMakingKeyValuePair_t *filters = ModifyFilters(*ppchFilters, nFilters, buffer);
        return original(iApp, &filters, static_cast<uint32>(buffer.size()), pRequestServersResponse);
    }

    HServerListRequest RequestSpectatorServerList(auto original,
        AppId_t iApp,
        MatchMakingKeyValuePair_t **ppchFilters,
        uint32 nFilters,
        ISteamMatchmakingServerListResponse *pRequestServersResponse)
    {
        CheckServerBrowserPatch();

        std::vector<MatchMakingKeyValuePair_t> buffer;
        MatchMakingKeyValuePair_t *filters = ModifyFilters(*ppchFilters, nFilters, buffer);
        return original(iApp, &filters, static_cast<uint32>(buffer.size()), pRequestServersResponse);
    }
};

// now generate the proxy glue...
#include <proxy/steamgamecoordinatorproxy001.h>
#include <proxy/steamgameserverproxy010.h>
#include <proxy/steamgameserverproxy011.h>
#include <proxy/steamgameserverproxy012.h>
#include <proxy/steamgameserverproxy013.h>
#include <proxy/steamgameserverproxy014.h>
#include <proxy/steammatchmakingserversproxy002.h>
#include <proxy/steamremotestorageproxy014.h>
#include <proxy/steamremotestorageproxy016.h>
#include <proxy/steamuserproxy014.h>
#include <proxy/steamuserproxy015.h>
#include <proxy/steamuserproxy016.h>
#include <proxy/steamuserproxy017.h>
#include <proxy/steamuserproxy018.h>
#include <proxy/steamuserproxy019.h>
#include <proxy/steamuserproxy020.h>
#include <proxy/steamuserproxy021.h>
#include <proxy/steamuserproxy022.h>
#include <proxy/steamuserstatsproxy009.h>
#include <proxy/steamuserstatsproxy010.h>
#include <proxy/steamuserstatsproxy011.h>
#include <proxy/steamuserstatsproxy012.h>
#include <proxy/steamutilsproxy002.h>
#include <proxy/steamutilsproxy005.h>
#include <proxy/steamutilsproxy006.h>
#include <proxy/steamutilsproxy007.h>
#include <proxy/steamutilsproxy008.h>
#include <proxy/steamutilsproxy009.h>
#include <proxy/steamutilsproxy010.h>

template<typename Proxy, typename... Args>
inline Proxy *GetOrCreate(std::unique_ptr<Proxy> &pointer, Args &&...args)
{
    if (!pointer)
    {
        pointer = std::make_unique<Proxy>(std::forward<Args>(args)...);
    }

    return pointer.get();
}

static bool VersionNameIs(const char *version, const char *prefix)
{
    size_t prefixLength = strlen(prefix);
    if (!strncmp(version, prefix, prefixLength))
    {
        if (isdigit(static_cast<unsigned char>(version[prefixLength])))
        {
            return true;
        }
    }

    return false;
}

static bool VersionNumberIs(const char *version, const char *suffix)
{
    return std::string_view{ version }.ends_with(suffix);
}

class SteamInterfaceProxy
{
public:
    SteamInterfaceProxy(HSteamPipe pipe, HSteamUser user)
        : m_steamPipe{ pipe }
        , m_steamUser{ user }
    {
    }

    void *GetInterface(const char *version, void *original)
    {
        auto it = m_interfaces.find(version);
        if (it != m_interfaces.end())
        {
            return it->second.instance;
        }

        // create the interface thunk and shared data on-demand
#define PROXY_INTERFACE(base, number, ...) \
    if (VersionNumberIs(version, #number)) \
    { \
        auto *proxy = new base##Proxy##number{ static_cast<I##base##number *>(original), GetOrCreate(m_proxy##base __VA_OPT__(,) __VA_ARGS__) }; \
        void *instance = static_cast<I##base##number *>(proxy); \
        m_interfaces.emplace(version, InterfaceProxy{ instance, std::unique_ptr<void, void (*)(void *)>(proxy, [](void *p) { delete static_cast<base##Proxy##number *>(p); }) }); \
        return instance; \
    }

        if (VersionNameIs(version, "SteamGameCoordinator"))
        {
            PROXY_INTERFACE(SteamGameCoordinator, 001, m_steamPipe, m_steamUser);
            Platform::Print("Can't hook %s\n", version);
            return nullptr;
        }

        if (VersionNameIs(version, "SteamGameServer"))
        {
            PROXY_INTERFACE(SteamGameServer, 010);
            PROXY_INTERFACE(SteamGameServer, 011);
            PROXY_INTERFACE(SteamGameServer, 012);
            PROXY_INTERFACE(SteamGameServer, 013);
            PROXY_INTERFACE(SteamGameServer, 014);
            Platform::Print("Can't hook %s\n", version);
            return nullptr;
        }

        if (VersionNameIs(version, "SteamMatchMakingServers"))
        {
            PROXY_INTERFACE(SteamMatchmakingServers, 002);
            Platform::Print("Can't hook %s\n", version);
            return nullptr;
        }

        if (VersionNameIs(version, "SteamUser"))
        {
            PROXY_INTERFACE(SteamUser, 014);
            PROXY_INTERFACE(SteamUser, 015);
            PROXY_INTERFACE(SteamUser, 016);
            PROXY_INTERFACE(SteamUser, 017);
            PROXY_INTERFACE(SteamUser, 018);
            PROXY_INTERFACE(SteamUser, 019);
            PROXY_INTERFACE(SteamUser, 020);
            PROXY_INTERFACE(SteamUser, 021);
            PROXY_INTERFACE(SteamUser, 022);
            Platform::Print("Can't hook %s\n", version);
            return nullptr;
        }

        if (VersionNameIs(version, "STEAMUSERSTATS_INTERFACE_VERSION"))
        {
            PROXY_INTERFACE(SteamUserStats, 009, m_steamPipe, m_steamUser);
            PROXY_INTERFACE(SteamUserStats, 010, m_steamPipe, m_steamUser);
            PROXY_INTERFACE(SteamUserStats, 011, m_steamPipe, m_steamUser);
            PROXY_INTERFACE(SteamUserStats, 012, m_steamPipe, m_steamUser);
            Platform::Print("Can't hook %s\n", version);
            return nullptr;
        }

        if (VersionNameIs(version, "STEAMREMOTESTORAGE_INTERFACE_VERSION"))
        {
            PROXY_INTERFACE(SteamRemoteStorage, 014);
            PROXY_INTERFACE(SteamRemoteStorage, 016);
            Platform::Print("Can't hook %s\n", version);
            return nullptr;
        }

        if (VersionNameIs(version, "SteamUtils"))
        {
            // old csgo builds fetch SteamUtils with a stale version...
            // technically no need to handle this, but do it for completeness sake
            PROXY_INTERFACE(SteamUtils, 002);

            PROXY_INTERFACE(SteamUtils, 005);
            PROXY_INTERFACE(SteamUtils, 006);
            PROXY_INTERFACE(SteamUtils, 007);
            PROXY_INTERFACE(SteamUtils, 008);
            PROXY_INTERFACE(SteamUtils, 009);
            PROXY_INTERFACE(SteamUtils, 010);
            Platform::Print("Can't hook %s\n", version);
            return nullptr;
        }
#undef PROXY_INTERFACE

        // not proxied
        return nullptr;
    }

private:
    struct InterfaceProxy
    {
        void *instance;
        std::unique_ptr<void, void (*)(void *)> owner;
    };

    HSteamPipe m_steamPipe;
    HSteamUser m_steamUser;

    // steam interface thunks
    std::unordered_map<std::string, InterfaceProxy> m_interfaces;

    // version agnostic proxy data
    std::unique_ptr<SteamGameCoordinatorProxy> m_proxySteamGameCoordinator;
    std::unique_ptr<SteamUtilsProxy> m_proxySteamUtils;
    std::unique_ptr<SteamUserStatsProxy> m_proxySteamUserStats;
    std::unique_ptr<SteamGameServerProxy> m_proxySteamGameServer;
    std::unique_ptr<SteamUserProxy> m_proxySteamUser;
    std::unique_ptr<SteamMatchmakingServersProxy> m_proxySteamMatchmakingServers;
    std::unique_ptr<SteamRemoteStorageProxy> m_proxySteamRemoteStorage;
};

class SteamClientProxy final
{
    std::map<uint64_t, SteamInterfaceProxy> m_proxies;

    uint64_t ProxyKey(uint32_t pipe, uint32_t user)
    {
        return static_cast<uint64_t>(user) | (static_cast<uint64_t>(pipe) << 32);
    }

    SteamInterfaceProxy &GetProxy(HSteamPipe pipe, HSteamUser user, [[maybe_unused]] bool allowNoUser)
    {
        assert(pipe);
        assert(user || allowNoUser);

        auto result = m_proxies.try_emplace(ProxyKey(pipe, user), pipe, user);
        return result.first->second;
    }

public:
    ~SteamClientProxy()
    {
        assert(m_proxies.empty());
    }

    bool BReleaseSteamPipe(auto original, HSteamPipe hSteamPipe)
    {
        if (hSteamPipe == s_serverSteamPipe)
        {
            s_serverSteamPipe = 0;
        }

        auto lo = m_proxies.lower_bound(ProxyKey(hSteamPipe, 0));
        auto hi = m_proxies.upper_bound(ProxyKey(hSteamPipe, std::numeric_limits<uint32_t>::max()));
        m_proxies.erase(lo, hi);
        return original(hSteamPipe);
    }

    HSteamUser CreateLocalUser(auto original, HSteamPipe *phSteamPipe, EAccountType eAccountType)
    {
        HSteamUser user = original(phSteamPipe, eAccountType);
        if (user && (eAccountType == k_EAccountTypeGameServer || eAccountType == k_EAccountTypeAnonGameServer))
        {
            assert(!s_serverSteamPipe && *phSteamPipe);
            s_serverSteamPipe = *phSteamPipe;
        }

        return user;
    }

    void ReleaseUser(auto original, HSteamPipe hSteamPipe, HSteamUser hUser)
    {
        m_proxies.erase(ProxyKey(hSteamPipe, hUser));
        original(hSteamPipe, hUser);
    }

    template<typename T>
    T *ProxyInterface(T *original, HSteamUser user, HSteamPipe pipe, const char *version, bool allowNoUser = false)
    {
        if (!original || !version)
        {
            return original;
        }

        SteamInterfaceProxy &proxy = GetProxy(pipe, user, allowNoUser);
        T *result = static_cast<T *>(proxy.GetInterface(version, original));
        return result ? result : original;
    }

    ISteamUser *GetISteamUser(auto original, HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char *pchVersion)
    {
        return ProxyInterface(original(hSteamUser, hSteamPipe, pchVersion), hSteamUser, hSteamPipe, pchVersion);
    }

    ISteamGameServer *GetISteamGameServer(auto original, HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char *pchVersion)
    {
        return ProxyInterface(original(hSteamUser, hSteamPipe, pchVersion), hSteamUser, hSteamPipe, pchVersion);
    }

    ISteamUtils *GetISteamUtils(auto original, HSteamPipe hSteamPipe, const char *pchVersion)
    {
        return ProxyInterface(original(hSteamPipe, pchVersion), 0, hSteamPipe, pchVersion, true);
    }

    ISteamMatchmakingServers *GetISteamMatchmakingServers(auto original, HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char *pchVersion)
    {
        return ProxyInterface(original(hSteamUser, hSteamPipe, pchVersion), hSteamUser, hSteamPipe, pchVersion);
    }

    void *GetISteamGenericInterface(auto original, HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char *pchVersion)
    {
        return ProxyInterface(original(hSteamUser, hSteamPipe, pchVersion), hSteamUser, hSteamPipe, pchVersion, true);
    }

    ISteamRemoteStorage *GetISteamRemoteStorage(auto original, HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char *pchVersion)
    {
        return ProxyInterface(original(hSteamUser, hSteamPipe, pchVersion), hSteamUser, hSteamPipe, pchVersion);
    }

    ISteamUserStats *GetISteamUserStats(auto original, HSteamUser hSteamUser, HSteamPipe hSteamPipe, const char *pchVersion)
    {
        return ProxyInterface(original(hSteamUser, hSteamPipe, pchVersion), hSteamUser, hSteamPipe, pchVersion);
    }

    void DestroyAllInterfaces(auto original)
    {
        m_proxies.clear();
        original();
    }
};

static SteamClientProxy s_steamClientProxy;

// steamclient proxy glue
#include <proxy/steamclientproxy010.h>
#include <proxy/steamclientproxy011.h>
#include <proxy/steamclientproxy012.h>
#include <proxy/steamclientproxy013.h>
#include <proxy/steamclientproxy014.h>
#include <proxy/steamclientproxy015.h>
#include <proxy/steamclientproxy016.h>
#include <proxy/steamclientproxy017.h>
#include <proxy/steamclientproxy018.h>
#include <proxy/steamclientproxy019.h>
#include <proxy/steamclientproxy020.h>

using CreateInterface_t = void *(*)(const char *, int *);

static CreateInterface_t Og_CreateInterface;

static void *Hk_CreateInterface(const char *name, int *errorCode)
{
    void *result = Og_CreateInterface(name, errorCode);

    if (VersionNameIs(name, "SteamClient"))
    {
        // this assumes the original pointer won't change, which it shouln't
#define CHECK_STEAMCLIENT(version) \
    if (VersionNumberIs(name, #version)) \
    { \
        static SteamClientProxy##version proxy{ static_cast<ISteamClient##version *>(result), &s_steamClientProxy }; \
        return static_cast<ISteamClient##version *>(&proxy); \
    }
        CHECK_STEAMCLIENT(020)
        CHECK_STEAMCLIENT(019)
        CHECK_STEAMCLIENT(018)
        CHECK_STEAMCLIENT(017)
        CHECK_STEAMCLIENT(016)
        CHECK_STEAMCLIENT(015)
        CHECK_STEAMCLIENT(014)
        CHECK_STEAMCLIENT(013)
        CHECK_STEAMCLIENT(012)
        CHECK_STEAMCLIENT(011)
        CHECK_STEAMCLIENT(010)
#undef CHECK_STEAMCLIENT
        Platform::Print("Can't hook %s\n", name);
    }

    return result;
}

// ============================================================================
// Callback Handling Infrastructure - Handle Steam API callbacks
// ============================================================================

struct CallbackHook
{
    int id;
    CCallbackBase *callback;
};

static bool ShouldHookCallback(int id)
{
    if (!AppId::IsOriginal()
        && (id == UserStatsReceived_t::k_iCallback
            || id == UserStatsStored_t::k_iCallback
            || id == UserAchievementStored_t::k_iCallback))
    {
        return true;
    }

    // we want to handle all gc callbacks
    switch (id)
    {
    case GCMessageAvailable_t::k_iCallback:
    case GCMessageFailed_t::k_iCallback:
    case MicroTxnAuthorizationResponse_t::k_iCallback:
        return true;

    default:
        return false;
    }
}

class CallbackAccessor : public CCallbackBase
{
public:
    static bool IsGameServer(const CCallbackBase &callback)
    {
        return (callback.*Flags) & k_ECallbackFlagsGameServer;
    }

    static void SetRegistered(CCallbackBase &callback, bool registered)
    {
        if (registered)
        {
            (callback.*Flags) |= k_ECallbackFlagsRegistered;
        }
        else
        {
            (callback.*Flags) &= ~k_ECallbackFlagsRegistered;
        }
    }

private:
    // The protected member belongs to CCallbackBase. Access it on the base
    // subobject, since none of the registered callbacks are CallbackAccessors.
    static constexpr uint8 CCallbackBase::*Flags = &CallbackAccessor::m_nCallbackFlags;
};

class CallbackHooks
{
public:
    // returns true if callback was handled
    bool RegisterCallback(CCallbackBase *callback, int id)
    {
        if (!ShouldHookCallback(id))
        {
            return false;
        }

        assert((void *)callback != (void *)0xDDDDDDDD);
        CallbackHook callbackHook{ id, callback };
        m_hooks.push_back(callbackHook);

        CallbackAccessor::SetRegistered(*callback, true);
        return true;
    }

    // returns true if callback was handled
    bool UnregisterCallback(CCallbackBase *callback)
    {
        bool unregistered = false;

        // iterate over all hooks, just in case...
        for (auto it = m_hooks.begin(); it != m_hooks.end();)
        {
            if (it->callback == callback)
            {
                unregistered = true;
                it = m_hooks.erase(it);
            }
            else
            {
                ++it;
            }
        }

        if (unregistered)
        {
            CallbackAccessor::SetRegistered(*callback, false);
            return true;
        }

        return false;
    }

    // runs callbacks matching id immediately
    void RunCallback(bool server, int id, void *param)
    {
        std::vector<CCallbackBase *> callbacks;
        for (const CallbackHook &hook : m_hooks)
        {
            bool serverCallback = CallbackAccessor::IsGameServer(*hook.callback);
            if (server == serverCallback && hook.id == id)
            {
                callbacks.push_back(hook.callback);
            }
        }

        // Only dispatch callbacks that are still registered. New registrations
        // are deferred until the next callback run.
        for (CCallbackBase *callback : callbacks)
        {
            auto hook = std::find_if(m_hooks.begin(), m_hooks.end(), [callback, id](const CallbackHook &entry) {
                return entry.callback == callback && entry.id == id;
            });
            if (hook != m_hooks.end()
                && server == CallbackAccessor::IsGameServer(*callback))
            {
                callback->Run(param);
            }
        }
    }

private:
    std::list<CallbackHook> m_hooks;
};

static CallbackHooks &GetCallbackHooks()
{
    // Steam interface proxy destruction unregisters callbacks after ordinary
    // file-scope objects have begun to tear down. Keep the registry alive for
    // the lifetime of the loaded module so those late unregisters stay valid.
    static CallbackHooks *hooks = new CallbackHooks;
    return *hooks;
}

static void (*Og_SteamAPI_RegisterCallback)(class CCallbackBase *pCallback, int iCallback);
static void (*Og_SteamAPI_UnregisterCallback)(class CCallbackBase *pCallback);
static void (*Og_SteamAPI_RunCallbacks)();
static void (*Og_SteamGameServer_RunCallbacks)();

static void Hk_SteamAPI_RegisterCallback(class CCallbackBase *pCallback, int iCallback)
{
    if (GetCallbackHooks().RegisterCallback(pCallback, iCallback))
    {
        return;
    }

    Og_SteamAPI_RegisterCallback(pCallback, iCallback);
}

static void Hk_SteamAPI_UnregisterCallback(class CCallbackBase *pCallback)
{
    if (GetCallbackHooks().UnregisterCallback(pCallback))
    {
        return;
    }

    Og_SteamAPI_UnregisterCallback(pCallback);
}

// Re-reads the networking interface for an already running client GC. Steam may
// recycle generic interface objects while processing its own callbacks (the
// store authorization flow does this in practice), so this is refreshed on both
// sides of the callback pass.
static void RefreshClientNetworkingMessages()
{
    ISteamNetworkingMessages *networkingMessages = GetSteamNetworkingMessages(
        s_clientGC->m_steamPipe, s_clientGC->m_steamUser);

    if (!networkingMessages)
    {
        // Keep the interface we already have rather than clearing it.
        return;
    }

    s_clientGC->m_networking.SetNetworkingMessages(networkingMessages);
}

// Applying the code.pbin bypass
//
// The engine initialises the Panorama frontend during UI start-up and maps the
// module on its own schedule. That happens before the frame loop starts handing
// us SteamAPI_RunCallbacks, so a per-frame hook is too late: by the time it first
// runs, the frontend package has already been validated and rejected.
//
// Loading the module ourselves would settle the ordering, but panorama.dll lives
// in bin/ and is not on the loader search path, so it cannot be pulled in directly.
// The reliable option is to watch for the mapping from a thread of our own: the
// module appears exactly once, we patch it at that moment, and the thread exits.
// Watching costs one cheap module lookup per tick and stops for good on the first
// hit or after the timeout.
static constexpr std::chrono::milliseconds kPanoramaWatchInterval{ 2 };
static constexpr std::chrono::milliseconds kPanoramaWatchTimeout{ 120000 };
// How long to let the engine finish mapping the module's sections before we read
// them. The module base appears before its code is necessarily readable.
static constexpr std::chrono::milliseconds kPanoramaMappingSettle{ 2 };

static void PanoramaWatchThread()
{
    const auto deadline = std::chrono::steady_clock::now() + kPanoramaWatchTimeout;

    while (std::chrono::steady_clock::now() < deadline)
    {
        // The module is usable once its headers are mapped and identify the
        // architecture; Apply re-checks everything else it depends on.
        if (Platform::GetModuleBitness("panorama") != 0)
        {
            std::this_thread::sleep_for(kPanoramaMappingSettle);

            if (Panorama::Apply(/*verbose*/ false))
            {
                Platform::Print("Panorama: relaxed code.pbin signature check\n");
            }
            else
            {
                Platform::Print("Panorama: code.pbin check left untouched (unsupported build)\n");
            }

            return;
        }

        std::this_thread::sleep_for(kPanoramaWatchInterval);
    }
}

static void StartPanoramaWatch()
{
    if (!GetConfig().m_allowUnsignedPanorama)
    {
        return;
    }

    static bool started = false;
    if (started)
    {
        return;
    }

    started = true;

    // Detached on purpose: the watch is self-terminating (it either patches once or
    // times out), and there is nobody to join it later, since we never block the
    // thread that started it.
    std::thread{ PanoramaWatchThread }.detach();
}


static void Hk_SteamAPI_RunCallbacks()
{
    if (NetworkingSocketsProbe::ShouldPauseNormalCallbacks()) return;
    // The GC worker owns the NetworkingSockets pump while the probe runs. Only
    // serialize Og_SteamAPI_RunCallbacks itself: skipping or locking the entire
    // function also stalls Messages refresh, GC frames, MicroTxn timers and host
    // events. With the probe off this is a no-op and the stock pump is unchanged.
    const bool serializedPump = NetworkingSocketsProbe::PumpSerialized();

    const auto callbackPassStarted = std::chrono::steady_clock::now();
    std::optional<uint64_t> transactionToAuthorize;

    if (s_clientGC)
    {
        if (s_pendingMicroTransactionAuthorization
            && s_pendingMicroTransactionAuthorization->notBefore <= callbackPassStarted)
        {
            transactionToAuthorize = s_pendingMicroTransactionAuthorization->transactionId;
            s_pendingMicroTransactionAuthorization.reset();
        }

        RefreshClientNetworkingMessages();
    }

    const bool traceCallbacks = GetConfig().m_networkingSyncTrace;
    const auto pumpAt = traceCallbacks ? InventorySync::TraceClock::now() : InventorySync::TraceClock::time_point{};
    if (serializedPump)
    {
        NetworkingSocketsProbe::HostPumpLock pumpLock;
        if (pumpLock) Og_SteamAPI_RunCallbacks();
    }
    else
    {
        Og_SteamAPI_RunCallbacks();
    }
    if (traceCallbacks)
    {
        static thread_local InventorySync::PumpTrace client;
        client.Finish("client_host_gap", "client_host_call", pumpAt);
    }

    UpdateClientGameEventListeners();

    if (s_clientGC)
    {
        RefreshClientNetworkingMessages();

        std::vector<EventData> events;
        s_clientGC->m_gc.GetHostEvents(events);

        // poll events
        for (EventData &event : events)
        {
            switch (static_cast<HostEvent>(event.type))
            {
            case HostEvent::Message:
                s_clientGC->m_messageQueue.AddMessage(static_cast<uint32_t>(event.id), std::move(event.buffer));
                break;

            case HostEvent::NetMessage:
                s_clientGC->m_networking.SendHostEvent(event);
                break;

            case HostEvent::MicroTransactionResponse:
                if (!event.id)
                {
                    Platform::Print("Ignoring MicroTxnAuthorizationResponse_t with order id 0\n");
                    break;
                }
                s_pendingMicroTransactionAuthorization = PendingMicroTransactionAuthorization{
                    event.id, callbackPassStarted + MicroTransactionAuthorizationDelay
                };
                Platform::Print("Scheduled MicroTxnAuthorizationResponse_t for transaction %llu\n",
                    event.id);
                break;

            case HostEvent::RestoreMouseCursor:
                s_pendingCursorRestore = callbackPassStarted + CursorRestoreDelay;
                break;

            default:
                assert(false);
                break;
            }
        }

        if (s_pendingCursorRestore && *s_pendingCursorRestore <= callbackPassStarted)
        {
            s_pendingCursorRestore.reset();
            Platform::RestoreMouseCursor();
        }

        // poll networking
        s_clientGC->m_networking.Update(&s_clientGC->m_gc);

        // Fold the tournament replies the real GC produced into the same queue,
        // so the game picks them up on this pass. Nothing else is kept: the local
        // GC owns the rest of the conversation.
        if (WatchPassthrough::IsEnabled())
        {
            std::vector<std::pair<uint32_t, std::vector<uint8_t>>> replies;
            std::vector<uint32_t> droppedTypes;
            WatchPassthrough::Pump(replies, droppedTypes);

            for (auto &[type, buffer] : replies)
            {
                Platform::Print("watch passthrough: delivering %s (%u bytes)\n",
                    MessageName(type & ~ProtobufMask), static_cast<uint32_t>(buffer.size()));
                s_clientGC->m_messageQueue.AddMessage(type, std::move(buffer));
            }

            for (uint32_t type : droppedTypes)
            {
                Platform::Print("watch passthrough: dropping upstream %s\n",
                    MessageName(type & ~ProtobufMask));
            }
        }

        // run client gc callbacks
        uint32_t messageSize;
        if (s_clientGC->m_messageQueue.IsMessageAvailable(messageSize))
        {
            GCMessageAvailable_t param{};
            param.m_nMessageSize = messageSize;
            GetCallbackHooks().RunCallback(false, GCMessageAvailable_t::k_iCallback, &param);
        }

        if (transactionToAuthorize)
        {
            Platform::Print("Running MicroTxnAuthorizationResponse_t for transaction %llu\n",
                *transactionToAuthorize);
            MicroTxnAuthorizationResponse_t response{};
            response.m_unAppID = AppId::GetOverride();
            response.m_ulOrderID = *transactionToAuthorize;
            response.m_bAuthorized = 1;
            GetCallbackHooks().RunCallback(false, MicroTxnAuthorizationResponse_t::k_iCallback, &response);
        }
    }

    std::vector<UserStatsReceived_t> receivedCallbacks;
    std::vector<UserStatsStored_t> storedCallbacks;
    std::vector<UserAchievementStored_t> achievementCallbacks;
    receivedCallbacks.swap(s_userStatsReceivedCallbacks);
    storedCallbacks.swap(s_userStatsStoredCallbacks);
    achievementCallbacks.swap(s_userAchievementStoredCallbacks);

    for (UserStatsReceived_t &data : receivedCallbacks)
    {
        GetCallbackHooks().RunCallback(false, UserStatsReceived_t::k_iCallback, &data);
    }
    for (UserStatsStored_t &data : storedCallbacks)
    {
        GetCallbackHooks().RunCallback(false, UserStatsStored_t::k_iCallback, &data);
    }
    for (UserAchievementStored_t &data : achievementCallbacks)
    {
        GetCallbackHooks().RunCallback(false, UserAchievementStored_t::k_iCallback, &data);
    }
}

static void Hk_SteamGameServer_RunCallbacks()
{
    const bool serializedPump = NetworkingSocketsProbe::PumpSerialized();
    // Steam callbacks can release or replace s_serverGC. Keep the outer trace
    // independent of its lifetime and of any calls nested inside the pump.
    static thread_local ServerSteamTrace callbackTrace;
    auto &pump = callbackTrace.Begin(ServerSteamTrace::Op::Callbacks, 0);
    const bool traceCallbacks = GetConfig().m_networkingSyncTrace;
    const auto pumpAt = traceCallbacks ? InventorySync::TraceClock::now() : InventorySync::TraceClock::time_point{};
    if (serializedPump)
    {
        NetworkingSocketsProbe::HostPumpLock pumpLock;
        if (pumpLock) Og_SteamGameServer_RunCallbacks();
    }
    else
    {
        Og_SteamGameServer_RunCallbacks();
    }
    callbackTrace.Finish(pump, 0);
    if (traceCallbacks)
    {
        static thread_local InventorySync::PumpTrace server;
        server.Finish("server_host_gap", "server_host_call", pumpAt);
    }

    UpdateServerGameEventListener();

    if (s_serverGC)
    {
        // only run server gc when logged on as an attempt to more accurately mimic real gc behaviour
        // FIXME: does csgo handle CMsgConnectionStatus?
        if (!s_steamGameServer || !s_steamGameServer->BLoggedOn())
        {
            return;
        }

        if (s_serverSOCacheResetPending.exchange(false)) s_serverGC->m_networking.ResetSOCache();
        GCMM::OnServerFrame(s_steamGameServer->GetSteamID().ConvertToUint64());

        std::vector<EventData> events;
        s_serverGC->m_gc.GetHostEvents(events);

        // poll events
        for (EventData &event : events)
        {
            switch ((HostEvent)event.type)
            {
            case HostEvent::Message:
                s_serverGC->m_messageQueue.AddMessage((uint32_t)event.id, std::move(event.buffer));
                break;

            case HostEvent::NetMessage:
                s_serverGC->m_networking.SendHostEvent(event);
                break;

            case HostEvent::ValidatedNetMessage:
                s_serverGC->m_networking.DeliverValidatedEvent(event,
                    [&event](uint32_t type, std::vector<uint8_t> &&payload)
                    {
                        s_serverGC->m_gc.PostToGC(GCEvent::NetMessageCommitted, event.id,
                            payload.data(), static_cast<uint32_t>(payload.size()), event.generation);
                        if (type & ProtobufMask)
                            s_serverGC->m_messageQueue.AddMessage(type, std::move(payload), event.id, event.generation);
                    });
                break;

            case HostEvent::InventorySyncRejected:
                s_serverGC->m_networking.RejectSync(event);
                break;

            case HostEvent::ResetSOCaches:
                s_serverGC->m_networking.ResetSOCache(event.id);
                break;

            default:
                assert(false);
                break;
            }
        }

        // run server gc callbacks
        s_serverGC->m_messageQueue.DiscardStale([](uint64_t peer, uint64_t generation)
            { return s_serverGC->m_networking.CacheGeneration(peer) == generation; });
        uint32_t messageSize;
        if (s_serverGC->m_messageQueue.IsMessageAvailable(messageSize))
        {
            GCMessageAvailable_t param{};
            param.m_nMessageSize = messageSize;
            GetCallbackHooks().RunCallback(true, GCMessageAvailable_t::k_iCallback, &param);
        }

        // The game callback above may have released the server interfaces.
        if (!s_serverGC) return;
        s_serverGC->m_networking.DrainSockets(s_serverGC->m_gc);
        s_serverGC->m_networking.ReceiveMessages(s_serverGC->m_gc);

        // Drive snapshot requests, transport recovery, and versioned cache status.
        s_serverGC->m_networking.Update();
    }
}

// shows a message box and exits on failure
static void HookCreate(const char *name, void *target, void *hook, void **bridge)
{
    funchook_t *funchook = funchook_create();
    if (!funchook)
    {
        // unlikely (only allocates) but check anyway
        Platform::Error("funchook_create failed for %s", name);
    }

    void *temp = target;
    int result = funchook_prepare(funchook, &temp, hook);
    if (result != 0)
    {
        Platform::Error("funchook_prepare failed for %s: %s", name, funchook_error_message(funchook));
    }

    *bridge = temp;

    result = funchook_install(funchook, 0);
    if (result != 0)
    {
        Platform::Error("funchook_install failed for %s: %s", name, funchook_error_message(funchook));
    }
}

// ============================================================================
// Function Interception - Install funchook hooks on Steam API functions
// ============================================================================

#define INLINE_HOOK(a) HookCreate(#a, reinterpret_cast<void *>(p##a), reinterpret_cast<void *>(Hk_##a), reinterpret_cast<void **>(&Og_##a));

static bool InitializeSteamAPI(void *steamApi, bool dedicated)
{
    if (dedicated)
    {
        using NewInit_t = decltype(SteamInternal_GameServer_Init) *;
        // Older Steam API builds export SteamGameServer_Init, while newer ones
        // expose SteamInternal_GameServer_Init.
        using OldInit_t = bool (*)(uint32, uint16, uint16, uint16, EServerMode, const char *);

        // try the new entry point first
        auto newInit = reinterpret_cast<NewInit_t>(Platform::GetSymbol(steamApi, "SteamInternal_GameServer_Init"));
        if (newInit)
        {
            return newInit(0, 0, 0, STEAMGAMESERVER_QUERY_PORT_SHARED, eServerModeNoAuthentication, "1.38.7.9");
        }

        auto oldInit = reinterpret_cast<OldInit_t>(Platform::GetSymbol(steamApi, "SteamGameServer_Init"));
        if (oldInit)
        {
            return oldInit(0, 0, 0, STEAMGAMESERVER_QUERY_PORT_SHARED, eServerModeNoAuthentication, "1.38.7.9");
        }

        Platform::Error("Could not get SteamGameServer_Init");
    }
    else
    {
        // i think SteamAPI_InitEx is a thing in newer SDKs... not relevant for csgo though
        using Init_t = decltype(SteamAPI_Init) *;

        auto init = reinterpret_cast<Init_t>(Platform::GetSymbol(steamApi, "SteamAPI_Init"));
        if (init)
        {
            return init();
        }

        Platform::Error("Could not get SteamAPI_Init");
    }
}

static void ShutdownSteamAPI(void *steamApi, bool dedicated)
{
    if (dedicated)
    {
        using Shutdown_t = decltype(SteamGameServer_Shutdown) *;

        auto shutdown = reinterpret_cast<Shutdown_t>(Platform::GetSymbol(steamApi, "SteamGameServer_Shutdown"));
        if (shutdown)
        {
            return shutdown();
        }

        Platform::Error("Could not get SteamGameServer_Shutdown");
    }
    else
    {
        using Shutdown_t = decltype(SteamAPI_Shutdown) *;

        auto shutdown = reinterpret_cast<Shutdown_t>(Platform::GetSymbol(steamApi, "SteamAPI_Shutdown"));
        if (shutdown)
        {
            return shutdown();
        }

        Platform::Error("Could not get SteamAPI_Shutdown");
    }
}

static void InstallSteamClientProxy(const void *steamClientPath)
{
    // load steamclient and don't free it so our hooks persist
    void *steamClient = Platform::LoadDynamicLibrary(steamClientPath);
    if (!steamClient)
    {
        Platform::Error("Could not load steamclient");
    }

    auto pCreateInterface = reinterpret_cast<CreateInterface_t>(Platform::GetSymbol(steamClient, "CreateInterface"));
    if (!pCreateInterface)
    {
        Platform::Error("Could not get steamclient factory");
    }

    // get the actual latest steamclient instance, gets used if we want to actually use any steam interfaces
    s_actualSteamClient = static_cast<ISteamClient *>(pCreateInterface(STEAMCLIENT_INTERFACE_VERSION, nullptr));
    if (!s_actualSteamClient)
    {
        // Without this we cannot reach any other interface, so no GC will start.
        // The game keeps running and gets told that the GC is unavailable.
        Platform::Print("Steam did not provide %s; running without a GC for this session\n",
            STEAMCLIENT_INTERFACE_VERSION);
    }

    INLINE_HOOK(CreateInterface);
}

#if defined(__linux__)
static decltype(SteamInternal_GameServer_Init) *Og_SteamInternal_GameServer_Init;

static bool Hk_SteamInternal_GameServer_Init(uint32 ip, uint16 steamPort, uint16 gamePort,
    uint16 queryPort, EServerMode mode, const char *version)
{
    // Do not pin steamclient across the engine's preliminary Steam shutdown.
    // Its file writer must still be alive when the server creates its pipe.
    static std::once_flag installed;
    std::call_once(installed, []
    {
        char path[4096];
        InstallSteamClientProxy(Platform::SteamClientPath(path, sizeof(path)) ? path : "steamclient.so");
    });
    return Og_SteamInternal_GameServer_Init(ip, steamPort, gamePort, queryPort, mode, version);
}
#endif

void SteamHookInstall(bool dedicated)
{
    AppId::Init();

    // no need to write steam_appid.txt, the env var takes precedence
    Platform::SetEnvVar("SteamAppId", std::to_string(AppId::GetOverride()).c_str());

    // load steam api and don't free it so our hooks persist
    void *steamApi = Platform::LoadDynamicLibrary(STEAM_API_LIB);
    if (!steamApi)
    {
        Platform::Error("Could not load steam_api");
    }

    // see if we should write funchook logs to file
    if (GetConfig().m_logOutput == LogOutputFile)
    {
        // same file as gc logs... both will open, append, and close so it's fine
        funchook_set_debug_file("gc_log.txt");
    }

#if defined(__linux__)
    auto pSteamInternal_GameServer_Init = Platform::GetSymbol(steamApi, "SteamInternal_GameServer_Init");
    if (dedicated && pSteamInternal_GameServer_Init)
    {
        INLINE_HOOK(SteamInternal_GameServer_Init);
    }
    else
#endif
    {
        if (!InitializeSteamAPI(steamApi, dedicated))
        {
            Platform::Error("Steam initialization failed. Please try the following steps:\n"
                            "- Ensure that Steam is running.\n"
                            "- Restart Steam and try again.\n"
                            "- Verify that you have launched app %u through Steam at least once.",
                AppId::GetOverride());
        }

        uint8_t steamClientPath[4096]; // wchar_t on Windows
        if (!Platform::SteamClientPath(steamClientPath, sizeof(steamClientPath)))
        {
            Platform::Error("Could not get steamclient module path");
        }
        ShutdownSteamAPI(steamApi, dedicated);
        InstallSteamClientProxy(steamClientPath);
    }

#define GET_STEAM_API_FUNC_CHECKED(name) \
    void *p##name = Platform::GetSymbol(steamApi, #name); \
    if (!p##name) \
    { \
        Platform::Error("Could not get %s", #name); \
    }
    GET_STEAM_API_FUNC_CHECKED(SteamAPI_RegisterCallback);
    GET_STEAM_API_FUNC_CHECKED(SteamAPI_UnregisterCallback);
    GET_STEAM_API_FUNC_CHECKED(SteamAPI_RunCallbacks);
    GET_STEAM_API_FUNC_CHECKED(SteamGameServer_RunCallbacks);
#undef GET_STEAM_API_FUNC_CHECKED

    // steam api hooks for gc callbacks
    INLINE_HOOK(SteamAPI_RegisterCallback);
    INLINE_HOOK(SteamAPI_UnregisterCallback);
    INLINE_HOOK(SteamAPI_RunCallbacks);
    INLINE_HOOK(SteamGameServer_RunCallbacks);

    s_rconServer.Start();

    // The frontend is set up during engine start-up, which can happen before the
    // frame loop starts handing us SteamAPI_RunCallbacks, so this cannot wait for
    // that hook. Start watching here, where we are still ahead of the UI.
    StartPanoramaWatch();
}

// these are here for the networking code, just bounce off the trampolines

S_API void S_CALLTYPE SteamAPI_RegisterCallback(class CCallbackBase *pCallback, int iCallback)
{
    return Og_SteamAPI_RegisterCallback(pCallback, iCallback);
}

S_API void S_CALLTYPE SteamAPI_UnregisterCallback(class CCallbackBase *pCallback)
{
    return Og_SteamAPI_UnregisterCallback(pCallback);
}
