#include "stdafx.h"
#include "gc_client.h"
#include "keyvalue.h"
#include "rcon_server.h"
#include "test_filesystem.h"

#include <cstdarg>
#include <cstdio>

#ifdef _WIN32
#include <winsock2.h>
#undef RemoveDirectory
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

// Test-only access to the connection-worker bookkeeping.
struct RconServerTests
{
    static void AddWorker(RconServer &server, bool finished)
    {
        auto flag = std::make_shared<std::atomic<bool>>(finished);
        std::lock_guard lock{ server.m_mutex };
        server.m_connectionThreads.push_back(RconServer::ConnectionWorker{
            std::thread{ [] {} }, flag });
    }

    static size_t WorkerCount(RconServer &server)
    {
        std::lock_guard lock{ server.m_mutex };
        return server.m_connectionThreads.size();
    }

    static uintptr_t Listener(RconServer &server)
    {
        std::lock_guard lock{ server.m_mutex };
        return server.m_listenSocket;
    }

    static void Reap(RconServer &server) { server.ReapFinishedConnectionThreads(); }

    static void ReleaseAll(RconServer &server) { server.JoinConnectionThreads(); }
};

namespace
{

std::mutex s_logMutex;
std::condition_variable s_logChanged;
std::vector<std::string> s_logMessages;

bool WriteConfig(bool withPassword = true, const char *bindAddress = "192.0.2.1", int port = 37016)
{
    if (!TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue config{ "root" };
    KeyValue &rcon = config.AddSubkey("rcon");
    rcon.AddNumber("enabled", 1);
    rcon.AddString("bind_address", bindAddress);
    rcon.AddNumber("port", port);
    if (withPassword)
    {
        rcon.AddString("password", "test-password");
    }
    return config.WriteToFile("csgo_gc/config.txt");
}

bool WaitForLog(std::string_view fragment)
{
    std::unique_lock lock{ s_logMutex };
    return s_logChanged.wait_for(lock, std::chrono::seconds{ 5 }, [fragment] {
        return std::any_of(s_logMessages.begin(), s_logMessages.end(), [fragment](const std::string &message) {
            return message.find(fragment) != std::string::npos;
        });
    });
}

size_t CountLogs(std::string_view fragment)
{
    std::lock_guard lock{ s_logMutex };
    return static_cast<size_t>(std::count_if(s_logMessages.begin(), s_logMessages.end(), [fragment](const std::string &message) {
        return message.find(fragment) != std::string::npos;
    }));
}

bool ListenerFailureDisablesRconWithoutRetrying()
{
    if (!WriteConfig())
    {
        return false;
    }

    RconServer server;
    server.Start();
    if (!WaitForLog("RCON: bind failed on 192.0.2.1:37016"))
    {
        return false;
    }

    server.RegisterClient(nullptr);
    server.Stop();

    return CountLogs("RCON: starting listener thread") == 1
        && CountLogs("RCON: disabled for this process after listener failure") == 1;
}

bool NonLoopbackListenerRequiresPassword()
{
    if (!WriteConfig(false))
    {
        return false;
    }

    RconServer server;
    server.Start();
    return WaitForLog("RCON: a password is required for a non-loopback bind address");
}

#ifdef _WIN32
using TestSocketHandle = SOCKET;
using AddressLength = int;
constexpr TestSocketHandle InvalidTestSocket = INVALID_SOCKET;
#else
using TestSocketHandle = int;
using AddressLength = socklen_t;
constexpr TestSocketHandle InvalidTestSocket = -1;
#endif

struct TestSocket
{
    TestSocketHandle handle = socket(AF_INET, SOCK_STREAM, 0);

    ~TestSocket()
    {
        if (handle != InvalidTestSocket)
        {
#ifdef _WIN32
            closesocket(handle);
#else
            close(handle);
#endif
        }
    }

    bool Connect(const sockaddr_in &address) const
    {
        if (handle == InvalidTestSocket)
        {
            return false;
        }
#ifdef _WIN32
        const DWORD timeout = 8000;
#else
        const timeval timeout{ 8, 0 };
#endif
        return setsockopt(handle, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char *>(&timeout), sizeof(timeout)) == 0
            && connect(handle, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0;
    }

    bool Exchange(std::string_view request, std::string_view expected) const
    {
        if (send(handle, request.data(), static_cast<int>(request.size()), 0) != static_cast<int>(request.size()))
        {
            return false;
        }

        std::string response(expected.size(), '\0');
        size_t offset = 0;
        while (offset < response.size())
        {
            int received = recv(handle, response.data() + offset, static_cast<int>(response.size() - offset), 0);
            if (received <= 0)
            {
                return false;
            }
            offset += received;
        }
        return response == expected;
    }
};

bool AuthenticationDeadlineOnlyAppliesBeforeAuthentication()
{
    using namespace std::string_view_literals;
    if (!WriteConfig(true, "127.0.0.1", 0))
    {
        return false;
    }

    RconServer server;
    server.Start();
    if (!WaitForLog("RCON: listening on 127.0.0.1:0"))
    {
        return false;
    }

    sockaddr_in address{};
    AddressLength addressLength = sizeof(address);
    const auto listener = static_cast<TestSocketHandle>(RconServerTests::Listener(server));
    if (getsockname(listener, reinterpret_cast<sockaddr *>(&address), &addressLength) != 0)
    {
        return false;
    }

    TestSocket authenticated;
    TestSocket idle;
    if (!authenticated.Connect(address) || !idle.Connect(address)
        || !authenticated.Exchange("\x17\0\0\0\1\0\0\0\3\0\0\0test-password\0\0"sv,
            "\x0a\0\0\0\1\0\0\0\0\0\0\0\0\0" "\x0a\0\0\0\1\0\0\0\2\0\0\0\0\0"sv))
    {
        return false;
    }

    char byte{};
    // The idle connection was accepted after the authenticated one. When it
    // closes, the earlier connection must still be able to execute commands.
    return recv(idle.handle, &byte, 1, 0) == 0
        && authenticated.Exchange("\x0e\0\0\0\2\0\0\0\2\0\0\0ping\0\0"sv,
            "\x11\0\0\0\2\0\0\0\0\0\0\0OK pong\0\0"sv);
}

bool FinishedConnectionThreadsAreReapedWithoutBlocking()
{
    RconServer server;
    RconServerTests::AddWorker(server, true);
    const size_t before = RconServerTests::WorkerCount(server);
    // Reaping a finished worker joins it and drops it from the live list.
    const auto started = std::chrono::steady_clock::now();
    RconServerTests::Reap(server);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    const size_t after = RconServerTests::WorkerCount(server);
    if (before != 1 || after != 0) return false;
    if (elapsed > std::chrono::seconds{ 2 }) return false;

    // A worker that never sets its flag must be kept, not joined or dropped.
    RconServerTests::AddWorker(server, false);
    RconServerTests::Reap(server);
    const bool kept = RconServerTests::WorkerCount(server) == 1;
    RconServerTests::ReleaseAll(server);
    return kept;
}

} // namespace

namespace Platform
{

void Print(const char *format, ...)
{
    char buffer[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    {
        std::lock_guard lock{ s_logMutex };
        s_logMessages.emplace_back(buffer);
    }
    s_logChanged.notify_all();
}

} // namespace Platform

std::string ClientGC::RunRconCommand(std::string)
{
    return {};
}

std::string ClientGC::RconCommandUsageList()
{
    return {};
}

int main(int argc, char **argv)
{
    bool success;
    if (argc == 2 && std::string_view{ argv[1] } == "--no-password")
    {
        success = NonLoopbackListenerRequiresPassword();
    }
    else if (argc == 2 && std::string_view{ argv[1] } == "--auth-deadline")
    {
        success = AuthenticationDeadlineOnlyAppliesBeforeAuthentication();
        if (!success)
        {
            fprintf(stderr, "RCON authentication deadline test failed\n");
        }
    }
    else
    {
        success = ListenerFailureDisablesRconWithoutRetrying();
        success &= FinishedConnectionThreadsAreReapedWithoutBlocking();
    }

    TestFilesystem::RemoveFile("csgo_gc/config.txt");
    TestFilesystem::RemoveDirectory("csgo_gc");
    return success ? 0 : 1;
}
