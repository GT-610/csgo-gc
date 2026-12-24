#include "stdafx.h"
#include "service_http.h"

#include <algorithm>
#include <cctype>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "crypt32.lib")
#endif
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

namespace
{

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle InvalidSocket = INVALID_SOCKET;
void CloseSocket(SocketHandle s) { if (s != InvalidSocket) closesocket(s); }
bool SocketInit()
{
    static bool initialized = false;
    static bool ok = false;
    if (initialized) return ok;
    initialized = true;
    WSADATA data{};
    ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    return ok;
}
#else
using SocketHandle = int;
constexpr SocketHandle InvalidSocket = -1;
void CloseSocket(SocketHandle s) { if (s >= 0) close(s); }
bool SocketInit() { return true; }
#endif

bool SetSocketTimeout(SocketHandle socket, int timeoutSeconds)
{
#ifdef _WIN32
    DWORD ms = static_cast<DWORD>(std::max(1, timeoutSeconds) * 1000);
    return setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&ms), sizeof(ms)) == 0
        && setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&ms), sizeof(ms)) == 0;
#else
    timeval tv{};
    tv.tv_sec = std::max(1, timeoutSeconds);
    tv.tv_usec = 0;
    return setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0
        && setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
#endif
}

SocketHandle ConnectTcp(const ServiceHttp::Url &url, int timeoutSeconds)
{
    if (!SocketInit()) return InvalidSocket;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const std::string port = std::to_string(url.port ? url.port : (url.secure ? 443 : 80));
    addrinfo *result = nullptr;
    if (getaddrinfo(url.host.c_str(), port.c_str(), &hints, &result) != 0)
    {
        return InvalidSocket;
    }

    SocketHandle socketHandle = InvalidSocket;
    for (addrinfo *it = result; it; it = it->ai_next)
    {
        socketHandle = static_cast<SocketHandle>(::socket(it->ai_family, it->ai_socktype, it->ai_protocol));
        if (socketHandle == InvalidSocket) continue;

        SetSocketTimeout(socketHandle, timeoutSeconds);
#ifdef SO_NOSIGPIPE
        {
            int one = 1;
            setsockopt(socketHandle, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        }
#endif
        if (connect(socketHandle, it->ai_addr, static_cast<int>(it->ai_addrlen)) == 0)
        {
            break;
        }
        CloseSocket(socketHandle);
        socketHandle = InvalidSocket;
    }

    freeaddrinfo(result);
    return socketHandle;
}

bool SendAll(SocketHandle socket, const void *data, size_t size)
{
    const char *ptr = static_cast<const char *>(data);
    while (size > 0)
    {
#ifdef _WIN32
        int sent = ::send(socket, ptr, static_cast<int>(std::min<size_t>(size, 16 * 1024)), 0);
#else
        ssize_t sent = ::send(socket, ptr, std::min<size_t>(size, 16 * 1024), MSG_NOSIGNAL);
#endif
        if (sent <= 0) return false;
        ptr += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

bool ReadAll(SocketHandle socket, std::string &out)
{
    char buffer[4096];
    for (;;)
    {
#ifdef _WIN32
        int received = ::recv(socket, buffer, sizeof(buffer), 0);
#else
        ssize_t received = ::recv(socket, buffer, sizeof(buffer), 0);
#endif
        if (received == 0) return true;
        if (received < 0) return !out.empty();
        if (out.size() + static_cast<size_t>(received) > 1024 * 1024) return false;
        out.append(buffer, static_cast<size_t>(received));
    }
}

std::string BuildRequest(const ServiceHttp::Url &url, const std::string &bearerToken)
{
    std::string request;
    request += "GET " + (url.pathAndQuery.empty() ? std::string{ "/" } : url.pathAndQuery) + " HTTP/1.1\r\n";
    request += "Host: " + url.host + "\r\n";
    request += "User-Agent: csgo-gc/1.0\r\n";
    request += "Accept: application/json, text/plain, */*\r\n";
    request += "Connection: close\r\n";
    if (!bearerToken.empty())
    {
        request += "Authorization: Bearer " + bearerToken + "\r\n";
    }
    request += "\r\n";
    return request;
}

bool ParseHttpResponse(const std::string &response, int &status, std::string &body)
{
    const size_t headerEnd = response.find("\r\n\r\n");
    if (headerEnd == std::string::npos) return false;
    const std::string headers = response.substr(0, headerEnd);
    body = response.substr(headerEnd + 4);

    const size_t lineEnd = headers.find("\r\n");
    const std::string statusLine = headers.substr(0, lineEnd == std::string::npos ? headers.size() : lineEnd);
    // HTTP/1.1 200 ...
    const size_t firstSpace = statusLine.find(' ');
    if (firstSpace == std::string::npos) return false;
    const size_t secondSpace = statusLine.find(' ', firstSpace + 1);
    const std::string code = statusLine.substr(firstSpace + 1,
        (secondSpace == std::string::npos ? statusLine.size() : secondSpace) - (firstSpace + 1));
    try
    {
        status = std::stoi(code);
    }
    catch (...)
    {
        return false;
    }

    // Minimal header parse for Transfer-Encoding: chunked.
    std::string lowerHeaders = headers;
    std::transform(lowerHeaders.begin(), lowerHeaders.end(), lowerHeaders.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lowerHeaders.find("transfer-encoding: chunked") != std::string::npos)
    {
        std::string decoded;
        size_t pos = 0;
        while (pos < body.size())
        {
            size_t eol = body.find("\r\n", pos);
            if (eol == std::string::npos) return false;
            std::string lenStr = body.substr(pos, eol - pos);
            size_t semi = lenStr.find(';');
            if (semi != std::string::npos) lenStr.resize(semi);
            size_t chunkLen = 0;
            try { chunkLen = static_cast<size_t>(std::stoul(lenStr, nullptr, 16)); }
            catch (...) { return false; }
            pos = eol + 2;
            if (chunkLen == 0) break;
            if (pos + chunkLen > body.size()) return false;
            decoded.append(body, pos, chunkLen);
            pos += chunkLen;
            if (pos + 2 > body.size() || body.compare(pos, 2, "\r\n") != 0) return false;
            pos += 2;
        }
        body.swap(decoded);
    }
    return true;
}

bool HttpGetPlain(const ServiceHttp::Url &url, const std::string &bearerToken,
    std::string &body, int timeoutSeconds)
{
    SocketHandle socket = ConnectTcp(url, timeoutSeconds);
    if (socket == InvalidSocket) return false;

    const std::string request = BuildRequest(url, bearerToken);
    bool ok = SendAll(socket, request.data(), request.size());
    std::string response;
    if (ok) ok = ReadAll(socket, response);
    CloseSocket(socket);
    if (!ok) return false;

    int status = 0;
    if (!ParseHttpResponse(response, status, body)) return false;
    return status >= 200 && status < 300;
}

#ifdef _WIN32
void LoadWindowsRootCerts(mbedtls_x509_crt &cacert)
{
    HCERTSTORE store = CertOpenSystemStoreA(0, "ROOT");
    if (!store) return;
    PCCERT_CONTEXT ctx = nullptr;
    while ((ctx = CertEnumCertificatesInStore(store, ctx)) != nullptr)
    {
        mbedtls_x509_crt_parse(&cacert, ctx->pbCertEncoded, ctx->cbCertEncoded);
    }
    CertCloseStore(store, 0);
}
#endif

bool LoadCaCerts(mbedtls_x509_crt &cacert)
{
    bool loaded = false;
#ifdef _WIN32
    LoadWindowsRootCerts(cacert);
    // Consider it loaded if parse added certs; mbedtls doesn't expose count easily,
    // but trying a TLS handshake will fail closed if empty.
    loaded = true;
#else
    const char *paths[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/cert.pem",
        "/usr/local/share/certs/ca-root-nss.crt",
        "/etc/ssl/ca-bundle.pem",
        nullptr
    };
    for (const char **p = paths; *p; ++p)
    {
        if (mbedtls_x509_crt_parse_file(&cacert, *p) == 0)
        {
            loaded = true;
            break;
        }
    }
    const char *dirs[] = { "/etc/ssl/certs", "/usr/share/ca-certificates", nullptr };
    for (const char **d = dirs; *d && !loaded; ++d)
    {
        if (mbedtls_x509_crt_parse_path(&cacert, *d) == 0)
        {
            loaded = true;
        }
    }
#endif
    return loaded;
}

bool HttpsGet(const ServiceHttp::Url &url, const std::string &bearerToken,
    std::string &body, int timeoutSeconds)
{
    mbedtls_net_context serverFd;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt cacert;
    mbedtls_ctr_drbg_context ctrDrbg;
    mbedtls_entropy_context entropy;

    mbedtls_net_init(&serverFd);
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_x509_crt_init(&cacert);
    mbedtls_ctr_drbg_init(&ctrDrbg);
    mbedtls_entropy_init(&entropy);

    bool ok = false;
    std::string response;
    do
    {
        const char *pers = "csgo_gc_http";
        if (mbedtls_ctr_drbg_seed(&ctrDrbg, mbedtls_entropy_func, &entropy,
            reinterpret_cast<const unsigned char *>(pers), std::strlen(pers)) != 0)
        {
            break;
        }

        if (!LoadCaCerts(cacert))
        {
            Platform::Print("ServiceHttp: no CA certificates available for HTTPS\n");
            break;
        }

        const std::string port = std::to_string(url.port ? url.port : 443);
        if (mbedtls_net_connect(&serverFd, url.host.c_str(), port.c_str(), MBEDTLS_NET_PROTO_TCP) != 0)
        {
            break;
        }
        // Best-effort timeout.
        mbedtls_net_usleep(0);

        if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
            MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0)
        {
            break;
        }
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&conf, &cacert, nullptr);
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &ctrDrbg);
        mbedtls_ssl_conf_read_timeout(&conf, static_cast<uint32_t>(std::max(1, timeoutSeconds) * 1000));

        if (mbedtls_ssl_setup(&ssl, &conf) != 0) break;
        if (mbedtls_ssl_set_hostname(&ssl, url.host.c_str()) != 0) break;
        mbedtls_ssl_set_bio(&ssl, &serverFd, mbedtls_net_send, nullptr, mbedtls_net_recv_timeout);

        int ret;
        while ((ret = mbedtls_ssl_handshake(&ssl)) != 0)
        {
            if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
            {
                char err[128];
                mbedtls_strerror(ret, err, sizeof(err));
                Platform::Print("ServiceHttp: TLS handshake failed for %s: %s\n", url.host.c_str(), err);
                goto cleanup;
            }
        }

        {
            uint32_t flags = mbedtls_ssl_get_verify_result(&ssl);
            if (flags != 0)
            {
                Platform::Print("ServiceHttp: certificate verification failed for %s (flags=%u)\n",
                    url.host.c_str(), flags);
                goto cleanup;
            }
        }

        {
            const std::string request = BuildRequest(url, bearerToken);
            const unsigned char *p = reinterpret_cast<const unsigned char *>(request.data());
            size_t left = request.size();
            while (left > 0)
            {
                ret = mbedtls_ssl_write(&ssl, p, left);
                if (ret <= 0)
                {
                    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
                    goto cleanup;
                }
                p += ret;
                left -= static_cast<size_t>(ret);
            }
        }

        for (;;)
        {
            unsigned char buf[4096];
            ret = mbedtls_ssl_read(&ssl, buf, sizeof(buf));
            if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || ret == 0) break;
            if (ret < 0) goto cleanup;
            if (response.size() + static_cast<size_t>(ret) > 1024 * 1024) goto cleanup;
            response.append(reinterpret_cast<char *>(buf), static_cast<size_t>(ret));
        }

        {
            int status = 0;
            if (!ParseHttpResponse(response, status, body)) goto cleanup;
            ok = status >= 200 && status < 300;
        }
    } while (false);

cleanup:
    mbedtls_ssl_close_notify(&ssl);
    mbedtls_net_free(&serverFd);
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_x509_crt_free(&cacert);
    mbedtls_ctr_drbg_free(&ctrDrbg);
    mbedtls_entropy_free(&entropy);
    return ok;
}

ServiceHttp::GetFn g_override = nullptr;

} // namespace

namespace ServiceHttp
{

bool ParseUrl(const std::string &url, Url &parsed)
{
    parsed = {};
    std::string rest = url;
    if (rest.rfind("https://", 0) == 0)
    {
        parsed.secure = true;
        parsed.port = 443;
        rest = rest.substr(8);
    }
    else if (rest.rfind("http://", 0) == 0)
    {
        parsed.secure = false;
        parsed.port = 80;
        rest = rest.substr(7);
    }
    else
    {
        return false;
    }

    const size_t slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    parsed.pathAndQuery = slash == std::string::npos ? "/" : rest.substr(slash);
    if (authority.empty()) return false;

    auto parsePort = [](const std::string &text, uint16_t &port) -> bool
    {
        try
        {
            const int value = std::stoi(text);
            if (value <= 0 || value > 65535) return false;
            port = static_cast<uint16_t>(value);
            return true;
        }
        catch (...)
        {
            return false;
        }
    };

    if (authority.front() == '[')
    {
        const size_t end = authority.find(']');
        if (end == std::string::npos) return false;
        parsed.host = authority.substr(1, end - 1);
        if (end + 1 < authority.size() && authority[end + 1] == ':')
        {
            if (!parsePort(authority.substr(end + 2), parsed.port)) return false;
        }
    }
    else
    {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos && authority.find(':') == colon)
        {
            parsed.host = authority.substr(0, colon);
            if (!parsePort(authority.substr(colon + 1), parsed.port)) return false;
        }
        else
        {
            parsed.host = authority;
        }
    }

    return !parsed.host.empty() && parsed.port != 0;
}

void SetOverride(GetFn fn)
{
    g_override = fn;
}

bool Get(const std::string &url, const std::string &bearerToken,
    std::string &body, int timeoutSeconds)
{
    if (g_override)
    {
        return g_override(url, bearerToken, body, timeoutSeconds);
    }
    return PlatformHttpGet(url, bearerToken, body, timeoutSeconds);
}

} // namespace ServiceHttp

bool PlatformHttpGet(const std::string &url, const std::string &bearerToken,
    std::string &body, int timeoutSeconds)
{
    ServiceHttp::Url parsed;
    if (!ServiceHttp::ParseUrl(url, parsed))
    {
        Platform::Print("ServiceHttp: invalid URL '%s'\n", url.c_str());
        return false;
    }

    if (parsed.secure)
    {
        return HttpsGet(parsed, bearerToken, body, timeoutSeconds);
    }
    return HttpGetPlain(parsed, bearerToken, body, timeoutSeconds);
}

