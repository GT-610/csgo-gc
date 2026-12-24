#pragma once

#include <cstdint>
#include <string>

namespace ServiceHttp
{

struct Url
{
    bool secure{ false };
    std::string host;
    uint16_t port{ 0 };
    std::string pathAndQuery;
};

bool ParseUrl(const std::string &url, Url &parsed);

using GetFn = bool (*)(const std::string &url, const std::string &bearerToken,
    std::string &body, int timeoutSeconds);

bool Get(const std::string &url, const std::string &bearerToken,
    std::string &body, int timeoutSeconds);

// Test hook; production always uses PlatformHttpGet.
void SetOverride(GetFn fn);

} // namespace ServiceHttp

bool PlatformHttpGet(const std::string &url, const std::string &bearerToken,
    std::string &body, int timeoutSeconds);
