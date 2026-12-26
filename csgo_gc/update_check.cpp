#include "stdafx.h"
#include "update_check.h"
#include "config.h"
#include "service_http.h"
#include "platform.h"

#include <cctype>
#include <cstdlib>

namespace
{

bool ParseVersionField(const std::string &json, uint32_t &version)
{
    const std::string key = "\"version\"";
    size_t pos = json.find(key);
    if (pos == std::string::npos)
    {
        return false;
    }
    pos = json.find(':', pos + key.size());
    if (pos == std::string::npos)
    {
        return false;
    }
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos])))
    {
        ++pos;
    }
    if (pos >= json.size())
    {
        return false;
    }
    if (json[pos] == '"')
    {
        ++pos;
        char *end = nullptr;
        unsigned long value = std::strtoul(json.c_str() + pos, &end, 10);
        if (end == json.c_str() + pos)
        {
            return false;
        }
        version = static_cast<uint32_t>(value);
        return true;
    }
    if (std::isdigit(static_cast<unsigned char>(json[pos])))
    {
        char *end = nullptr;
        unsigned long value = std::strtoul(json.c_str() + pos, &end, 10);
        if (end == json.c_str() + pos)
        {
            return false;
        }
        version = static_cast<uint32_t>(value);
        return true;
    }
    return false;
}

}

UpdateCheck &UpdateCheck::Instance()
{
    static UpdateCheck instance;
    return instance;
}

void UpdateCheck::Run()
{
    const GCConfig &config = GetConfig();
    m_configured = !config.m_updatesServer.empty();
    m_connectionError = false;
    m_updateRequired = false;
    m_requiredVersion = 0;

    if (!m_configured)
    {
        return;
    }

    std::string body;
    if (!ServiceHttp::Get(config.m_updatesServer, std::string{}, body, 10))
    {
        m_connectionError = true;
        Platform::Print("Updates: manifest unavailable, blocking\n");
        return;
    }

    uint32_t required = 0;
    if (!ParseVersionField(body, required))
    {
        m_connectionError = true;
        Platform::Print("Updates: manifest invalid, blocking\n");
        return;
    }

    m_requiredVersion = required;
    if (config.m_version < required)
    {
        m_updateRequired = true;
        Platform::Print("Updates: update required, local=%u required=%u\n", config.m_version, required);
        return;
    }

    Platform::Print("Updates: ok, local=%u required=%u\n", config.m_version, required);
}

bool UpdateCheck::Configured() const { return m_configured; }
bool UpdateCheck::ConnectionError() const { return m_connectionError; }
bool UpdateCheck::UpdateRequired() const { return m_updateRequired; }
bool UpdateCheck::Blocked() const { return m_connectionError || m_updateRequired; }

uint32_t UpdateCheck::ForcedAppIdVersion() const
{
    if (m_updateRequired)
    {
        return m_requiredVersion > 2000000 ? m_requiredVersion : 2000000;
    }
    return 0;
}
