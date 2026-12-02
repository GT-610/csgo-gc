#include "stdafx.h"
#include "rcon_server.h"
#include "config.h"
#include "gc_client.h"

#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace
{

constexpr int32_t SourceRconResponseValue = 0;
constexpr int32_t SourceRconExecCommand = 2;
constexpr int32_t SourceRconAuth = 3;
constexpr int32_t SourceRconAuthResponse = 2;
constexpr int32_t SourceRconMinPacketSize = 10; // request id + type + two null bytes
constexpr int32_t SourceRconMaxPacketSize = 4096;
constexpr size_t MaxConcurrentConnections = 32;
constexpr auto AuthTimeout = std::chrono::seconds{ 5 };
constexpr auto SocketIoTimeout = std::chrono::milliseconds{ 1000 };

#ifdef _WIN32
using SocketType = SOCKET;
constexpr SocketType InvalidSocket = INVALID_SOCKET;
#else
using SocketType = int;
constexpr SocketType InvalidSocket = -1;
#endif

SocketType FromHandle(uintptr_t handle)
{
    return static_cast<SocketType>(handle);
}

uintptr_t ToHandle(SocketType socket)
{
    return static_cast<uintptr_t>(socket);
}

void CloseSocket(SocketType socket)
{
    if (socket == InvalidSocket)
    {
        return;
    }

#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
}

void ShutdownSocket(SocketType socket)
{
    if (socket == InvalidSocket)
    {
        return;
    }

#ifdef _WIN32
    shutdown(socket, SD_BOTH);
#else
    shutdown(socket, SHUT_RDWR);
#endif
}

int LastSocketError()
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool SetSocketTimeout(SocketType socket, int option, std::chrono::milliseconds duration)
{
    auto milliseconds = duration.count();
#ifdef _WIN32
    const DWORD timeout = static_cast<DWORD>(milliseconds);
    return setsockopt(socket, SOL_SOCKET, option, reinterpret_cast<const char *>(&timeout), sizeof(timeout)) == 0;
#else
    timeval timeout{};
    timeout.tv_sec = milliseconds / 1000;
    timeout.tv_usec = (milliseconds % 1000) * 1000;
    return setsockopt(socket, SOL_SOCKET, option, &timeout, sizeof(timeout)) == 0;
#endif
}

bool IsLoopbackAddress(const addrinfo &address)
{
    if (address.ai_family == AF_INET && address.ai_addrlen >= sizeof(sockaddr_in))
    {
        const auto *ipv4 = reinterpret_cast<const sockaddr_in *>(address.ai_addr);
        return (ntohl(ipv4->sin_addr.s_addr) >> 24) == 127;
    }
    if (address.ai_family == AF_INET6 && address.ai_addrlen >= sizeof(sockaddr_in6))
    {
        const auto *ipv6 = reinterpret_cast<const sockaddr_in6 *>(address.ai_addr);
        return IN6_IS_ADDR_LOOPBACK(&ipv6->sin6_addr);
    }
    return false;
}

int32_t ReadInt32LE(const char *data)
{
    const auto *bytes = reinterpret_cast<const unsigned char *>(data);
    return static_cast<int32_t>(
        static_cast<uint32_t>(bytes[0])
        | (static_cast<uint32_t>(bytes[1]) << 8)
        | (static_cast<uint32_t>(bytes[2]) << 16)
        | (static_cast<uint32_t>(bytes[3]) << 24));
}

void AppendInt32LE(std::string &buffer, int32_t value)
{
    uint32_t unsignedValue = static_cast<uint32_t>(value);
    buffer.push_back(static_cast<char>(unsignedValue & 0xff));
    buffer.push_back(static_cast<char>((unsignedValue >> 8) & 0xff));
    buffer.push_back(static_cast<char>((unsignedValue >> 16) & 0xff));
    buffer.push_back(static_cast<char>((unsignedValue >> 24) & 0xff));
}

bool IsValidSourcePacketSize(int32_t size)
{
    return size >= SourceRconMinPacketSize && size <= SourceRconMaxPacketSize;
}

bool SendAll(SocketType socket, const char *data, size_t size)
{
    while (size)
    {
#if defined(_WIN32) || !defined(MSG_NOSIGNAL)
        constexpr int SendFlags = 0;
#else
        constexpr int SendFlags = MSG_NOSIGNAL;
#endif
        int sent = send(socket, data, static_cast<int>(size), SendFlags);
        if (sent <= 0)
        {
            return false;
        }

        data += sent;
        size -= sent;
    }

    return true;
}

bool SendSourcePacket(SocketType socket, int32_t requestId, int32_t type, std::string_view body)
{
    if (body.size() > static_cast<size_t>(SourceRconMaxPacketSize - SourceRconMinPacketSize))
    {
        // Existing clients expect one response packet per command.
        body = "ERR response_too_long";
    }

    std::string packet;
    packet.reserve(sizeof(int32_t) * 3 + body.size() + 2);
    AppendInt32LE(packet, static_cast<int32_t>(sizeof(int32_t) * 2 + body.size() + 2));
    AppendInt32LE(packet, requestId);
    AppendInt32LE(packet, type);
    packet.append(body.data(), body.size());
    packet.push_back('\0');
    packet.push_back('\0');
    return SendAll(socket, packet.data(), packet.size());
}

} // namespace

RconServer::RconServer() = default;

class RconServer::ActiveClientCommand
{
public:
    explicit ActiveClientCommand(RconServer &server)
        : m_server{ server }
    {
        std::lock_guard lock{ m_server.m_mutex };
        m_client = m_server.m_client;
        if (m_client)
        {
            m_server.m_activeClientCommands++;
        }
    }

    ~ActiveClientCommand()
    {
        if (!m_client)
        {
            return;
        }

        std::lock_guard lock{ m_server.m_mutex };
        m_server.m_activeClientCommands--;
        m_server.m_clientIdle.notify_all();
    }

    ClientGC *Client() const { return m_client; }

private:
    RconServer &m_server;
    ClientGC *m_client{};
};

RconServer::~RconServer()
{
    Stop();
}

void RconServer::Start()
{
    std::lock_guard lifecycleLock{ m_lifecycleMutex };
    const GCConfig &config = GetConfig();

    Platform::Print("RCON: config enabled=%d bind_address=%s port=%u protocol=source password=%s\n",
        config.m_rconEnabled ? 1 : 0,
        config.m_rconBindAddress.c_str(),
        config.m_rconPort,
        config.m_rconPassword.empty() ? "empty" : "set");

    if (!config.m_rconEnabled)
    {
        Platform::Print("RCON: disabled\n");
        return;
    }

    switch (m_listenerState.load())
    {
    case ListenerState::Starting:
    case ListenerState::Running:
        Platform::Print("RCON: already running\n");
        return;

    case ListenerState::Failed:
        Platform::Print("RCON: disabled for this process after listener failure\n");
        return;

    case ListenerState::Stopped:
        Platform::Print("RCON: already stopped\n");
        return;

    case ListenerState::NotStarted:
        break;
    }

    m_listenerState.store(ListenerState::Starting);
    m_running.store(true);
    Platform::Print("RCON: starting listener thread\n");
    try
    {
        m_thread = std::thread{ &RconServer::ThreadMain, this };
    }
    catch (const std::system_error &error)
    {
        MarkListenerFailed();
        Platform::Print("RCON: failed to start listener thread (error %d); disabled for this process\n",
            error.code().value());
    }
}

void RconServer::Stop()
{
    std::lock_guard lifecycleLock{ m_lifecycleMutex };
    m_listenerState.store(ListenerState::Stopped);
    m_running.store(false);

    SocketType listenSocket = InvalidSocket;
    {
        std::lock_guard lock{ m_mutex };
        listenSocket = FromHandle(m_listenSocket);
        m_listenSocket = ToHandle(InvalidSocket);
    }

    ShutdownSocket(listenSocket);
    CloseSocket(listenSocket);

    if (m_thread.joinable())
    {
        m_thread.join();
    }

    JoinConnectionThreads();
}

void RconServer::RegisterClient(ClientGC *client)
{
    Start();

    std::lock_guard lock{ m_mutex };
    m_client = client;
}

void RconServer::UnregisterClient(ClientGC *client)
{
    std::unique_lock lock{ m_mutex };
    if (m_client == client)
    {
        m_client = nullptr;
        m_clientIdle.wait(lock, [this] { return m_activeClientCommands == 0; });
    }
}

void RconServer::ThreadMain()
{
#ifdef _WIN32
    WSADATA wsaData;
    int startupError = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (startupError != 0)
    {
        MarkListenerFailed();
        Platform::Print("RCON: WSAStartup failed (error %d); disabled for this process\n", startupError);
        return;
    }

    struct WinsockCleanup
    {
        ~WinsockCleanup() { WSACleanup(); }
    } winsockCleanup;
#endif

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    addrinfo *result = nullptr;
    std::string port = std::to_string(GetConfig().m_rconPort);
    int gai = getaddrinfo(GetConfig().m_rconBindAddress.c_str(), port.c_str(), &hints, &result);
    if (gai != 0)
    {
        MarkListenerFailed();
        Platform::Print("RCON: getaddrinfo failed for %s:%s (error %d); disabled for this process\n",
            GetConfig().m_rconBindAddress.c_str(),
            port.c_str(),
            gai);
        return;
    }

    const bool hasPassword = !GetConfig().m_rconPassword.empty();
    bool allowedAddress = false;
    SocketType listenSocket = InvalidSocket;
    const char *failedOperation = "socket";
    int socketError = 0;
    for (addrinfo *it = result; it; it = it->ai_next)
    {
        if (!hasPassword && !IsLoopbackAddress(*it))
        {
            continue;
        }
        allowedAddress = true;

        listenSocket = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (listenSocket == InvalidSocket)
        {
            failedOperation = "socket";
            socketError = LastSocketError();
            continue;
        }

        int reuse = 1;
        setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));

        if (bind(listenSocket, it->ai_addr, static_cast<int>(it->ai_addrlen)) != 0)
        {
            failedOperation = "bind";
            socketError = LastSocketError();
            CloseSocket(listenSocket);
            listenSocket = InvalidSocket;
            continue;
        }

        if (listen(listenSocket, 8) == 0)
        {
            break;
        }

        failedOperation = "listen";
        socketError = LastSocketError();
        CloseSocket(listenSocket);
        listenSocket = InvalidSocket;
    }

    freeaddrinfo(result);

    if (!allowedAddress)
    {
        MarkListenerFailed();
        Platform::Print("RCON: a password is required for a non-loopback bind address (%s); disabled for this process\n",
            GetConfig().m_rconBindAddress.c_str());
        return;
    }

    if (listenSocket == InvalidSocket)
    {
        MarkListenerFailed();
        Platform::Print("RCON: %s failed on %s:%s (socket error %d); disabled for this process\n",
            failedOperation,
            GetConfig().m_rconBindAddress.c_str(),
            port.c_str(),
            socketError);
        return;
    }

    ListenerState expected = ListenerState::Starting;
    if (!m_listenerState.compare_exchange_strong(expected, ListenerState::Running))
    {
        CloseSocket(listenSocket);
        return;
    }

    {
        std::lock_guard lock{ m_mutex };
        if (!m_running.load())
        {
            CloseSocket(listenSocket);
            return;
        }
        m_listenSocket = ToHandle(listenSocket);
    }

    if (!hasPassword)
    {
        Platform::Print("WARNING: RCON is listening on loopback without password authentication.\n");
    }
    Platform::Print("RCON: listening on %s:%s\n", GetConfig().m_rconBindAddress.c_str(), port.c_str());

    while (m_running.load())
    {
        SocketType clientSocket = accept(listenSocket, nullptr, nullptr);
        if (clientSocket == InvalidSocket)
        {
            if (m_running.load())
            {
                Platform::Print("RCON: accept failed (socket error %d); disabled for this process\n",
                    LastSocketError());
            }
            break;
        }

        const auto authDeadline = Clock::now() + AuthTimeout;
        ReapFinishedConnectionThreads();

        std::lock_guard lock{ m_mutex };
        if (m_connectionThreads.size() >= MaxConcurrentConnections)
        {
            CloseSocket(clientSocket);
            continue;
        }

        auto finished = std::make_shared<std::atomic<bool>>(false);
        auto &worker = m_connectionThreads.emplace_back();
        worker.finished = finished;
        try
        {
            worker.thread = std::thread{ &RconServer::HandleConnection, this, ToHandle(clientSocket), finished, authDeadline };
        }
        catch (const std::system_error &error)
        {
            m_connectionThreads.pop_back();
            CloseSocket(clientSocket);
            Platform::Print("RCON: failed to start connection thread (error %d)\n", error.code().value());
        }
    }

    {
        std::lock_guard lock{ m_mutex };
        m_listenSocket = ToHandle(InvalidSocket);
    }

    bool listenerFailed = m_running.exchange(false);
    if (listenerFailed)
    {
        CloseSocket(listenSocket);
        MarkListenerFailed();
    }

}

void RconServer::MarkListenerFailed()
{
    m_running.store(false);

    ListenerState expected = ListenerState::Starting;
    if (!m_listenerState.compare_exchange_strong(expected, ListenerState::Failed))
    {
        expected = ListenerState::Running;
        m_listenerState.compare_exchange_strong(expected, ListenerState::Failed);
    }
}

void RconServer::HandleConnection(uintptr_t socketHandle, std::shared_ptr<std::atomic<bool>> finished, Clock::time_point authDeadline)
{
    SocketType socket = FromHandle(socketHandle);

#if !defined(_WIN32) && defined(SO_NOSIGPIPE)
    int noSigPipe = 1;
    setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif

    const bool sendTimeoutSet = SetSocketTimeout(socket, SO_SNDTIMEO, SocketIoTimeout);
    std::chrono::milliseconds receiveTimeout{};
    std::string buffer;
    char chunk[1024];
    bool authenticated = false;

    while (sendTimeoutSet && m_running.load())
    {
        auto timeout = SocketIoTimeout;
        if (!authenticated)
        {
            const auto remaining = authDeadline - Clock::now();
            if (remaining <= Clock::duration::zero())
            {
                break;
            }
            // A zero socket timeout means wait forever, so round up to milliseconds.
            timeout = std::min(timeout, std::chrono::ceil<std::chrono::milliseconds>(remaining));
        }
        if (timeout != receiveTimeout)
        {
            if (!SetSocketTimeout(socket, SO_RCVTIMEO, timeout))
            {
                break;
            }
            receiveTimeout = timeout;
        }

        int received = recv(socket, chunk, sizeof(chunk), 0);
        if (received == 0)
        {
            break;
        }

        if (received < 0)
        {
#ifndef _WIN32
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                continue;
            }
#else
            if (WSAGetLastError() == WSAETIMEDOUT)
            {
                continue;
            }
#endif
            break;
        }

        buffer.append(chunk, chunk + received);

        if (!HandlePacketBuffer(socketHandle, buffer, authenticated, authDeadline))
        {
            break;
        }
    }

    CloseSocket(socket);
    if (finished) finished->store(true, std::memory_order_release);
}

bool RconServer::HandlePacketBuffer(uintptr_t socketHandle, std::string &buffer, bool &authenticated, Clock::time_point authDeadline)
{
    while (buffer.size() >= sizeof(int32_t))
    {
        if (!authenticated && Clock::now() >= authDeadline)
        {
            return false;
        }

        int32_t packetSize = ReadInt32LE(buffer.data());
        if (!IsValidSourcePacketSize(packetSize))
        {
            Platform::Print("RCON: malformed Source packet size %d\n", packetSize);
            return false;
        }

        size_t fullPacketSize = sizeof(int32_t) + static_cast<size_t>(packetSize);
        if (buffer.size() < fullPacketSize)
        {
            return true;
        }

        const char *packet = buffer.data() + sizeof(int32_t);
        int32_t requestId = ReadInt32LE(packet);
        int32_t type = ReadInt32LE(packet + sizeof(int32_t));
        std::string_view payload{ packet + sizeof(int32_t) * 2, static_cast<size_t>(packetSize - sizeof(int32_t) * 2) };

        size_t firstTerminator = payload.find('\0');
        if (firstTerminator == std::string_view::npos)
        {
            Platform::Print("RCON: malformed Source packet without body terminator\n");
            return false;
        }

        std::string_view body = payload.substr(0, firstTerminator);
        std::string_view tail = payload.substr(firstTerminator + 1);
        if (tail.empty() || tail.find('\0') == std::string_view::npos)
        {
            Platform::Print("RCON: malformed Source packet without empty terminator\n");
            return false;
        }

        if (!HandlePacket(socketHandle, requestId, type, body, authenticated))
        {
            return false;
        }

        buffer.erase(0, fullPacketSize);
    }

    return true;
}

bool RconServer::HandlePacket(uintptr_t socketHandle, int32_t requestId, int32_t type, std::string_view body, bool &authenticated)
{
    SocketType socket = FromHandle(socketHandle);

    if (type == SourceRconAuth)
    {
        authenticated = IsSourceRconPassword(body);
        int32_t authResponseId = authenticated ? requestId : -1;

        if (!authenticated)
        {
            Platform::Print("RCON: Source auth failed\n");
        }

        return SendSourcePacket(socket, requestId, SourceRconResponseValue, {})
            && SendSourcePacket(socket, authResponseId, SourceRconAuthResponse, {});
    }

    if (type != SourceRconExecCommand)
    {
        std::string response = "ERR unsupported packet type";
        return SendSourcePacket(socket, requestId, SourceRconResponseValue, response);
    }

    if (!authenticated)
    {
        std::string response = "ERR not authenticated";
        return SendSourcePacket(socket, requestId, SourceRconResponseValue, response);
    }

    std::string command{ body };
    std::string response = ExecuteCommand(std::move(command));
    return SendSourcePacket(socket, requestId, SourceRconResponseValue, response);
}

bool RconServer::IsSourceRconPassword(std::string_view password) const
{
    const std::string &configuredPassword = GetConfig().m_rconPassword;
    return configuredPassword.empty() || password == configuredPassword;
}

void RconServer::SetServerCommandHandler(ServerCommandHandler handler)
{
    std::lock_guard lock{ m_mutex };
    m_serverCommandHandler = std::move(handler);
}

std::string RconServer::ExecuteCommand(std::string command)
{
    std::istringstream stream{ command };
    std::string name;
    stream >> name;

    for (char &ch : name)
    {
        ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    }

    if (name == "ping")
    {
        return "OK pong";
    }

    // A client process may also host a listen-server GC. Keep its endpoint
    // assigned to the registered client; native server commands belong to a
    // dedicated process with no ClientGC.
    ActiveClientCommand activeCommand{ *this };
    if (ClientGC *client = activeCommand.Client())
    {
        return client->RunRconCommand(std::move(command));
    }

    ServerCommandHandler serverHandler;
    {
        std::lock_guard lock{ m_mutex };
        serverHandler = m_serverCommandHandler;
    }
    if (serverHandler)
    {
        if (auto response = serverHandler(command))
        {
            return *response;
        }
    }

    if (name == "status")
    {
        return "OK rcon=enabled client=none";
    }

    if (name == "clients")
    {
        return "OK no clients";
    }

    if (name == "help")
    {
        return "OK commands: " + ClientGC::RconCommandUsageList();
    }

    return "ERR no client gc";
}

void RconServer::ReapFinishedConnectionThreads()
{
    // Join only workers that already returned, so the accept loop never blocks
    // on an active connection. Joining a finished thread releases its handle.
    std::vector<ConnectionWorker> finished;
    {
        std::lock_guard lock{ m_mutex };
        auto &workers = m_connectionThreads;
        auto done = std::stable_partition(workers.begin(), workers.end(),
            [](const ConnectionWorker &worker) {
                return !worker.finished || !worker.finished->load(std::memory_order_acquire);
            });
        finished.assign(std::make_move_iterator(done), std::make_move_iterator(workers.end()));
        workers.erase(done, workers.end());
    }
    for (ConnectionWorker &worker : finished)
    {
        if (worker.thread.joinable())
        {
            worker.thread.join();
        }
    }
}

void RconServer::JoinConnectionThreads()
{
    std::vector<ConnectionWorker> workers;
    {
        std::lock_guard lock{ m_mutex };
        workers.swap(m_connectionThreads);
    }

    for (ConnectionWorker &worker : workers)
    {
        if (worker.thread.joinable())
        {
            worker.thread.join();
        }
    }
}
