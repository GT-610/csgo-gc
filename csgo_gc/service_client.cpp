#include "stdafx.h"
#include "service_client.h"

#include "config.h"
#include "keyvalue.h"
#include "service_http.h"
#include "service_state.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>

namespace
{

std::string Trim(std::string_view text)
{
    size_t start = 0;
    while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) start++;
    size_t end = text.size();
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) end--;
    return std::string{ text.substr(start, end - start) };
}

std::optional<std::string> FindJsonString(std::string_view json, std::string_view key)
{
    const std::string needle = "\"" + std::string{ key } + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return std::nullopt;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string_view::npos) return std::nullopt;
    pos++;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) pos++;
    if (pos >= json.size() || json[pos] != '"') return std::nullopt;
    pos++;
    std::string value;
    while (pos < json.size())
    {
        const char c = json[pos++];
        if (c == '"') return value;
        if (c == '\\' && pos < json.size())
        {
            const char e = json[pos++];
            switch (e)
            {
            case '"': value.push_back('"'); break;
            case '\\': value.push_back('\\'); break;
            case '/': value.push_back('/'); break;
            case 'n': value.push_back('\n'); break;
            case 'r': value.push_back('\r'); break;
            case 't': value.push_back('\t'); break;
            default: value.push_back(e); break;
            }
            continue;
        }
        value.push_back(c);
    }
    return std::nullopt;
}

std::optional<int64_t> FindJsonInt(std::string_view json, std::string_view key)
{
    // Search including nested objects by simple key scan; callers use specific keys.
    const std::string needle = "\"" + std::string{ key } + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return std::nullopt;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string_view::npos) return std::nullopt;
    pos++;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) pos++;
    if (pos >= json.size()) return std::nullopt;
    if (json[pos] == '"')
    {
        auto s = FindJsonString(json, key);
        if (!s) return std::nullopt;
        try { return static_cast<int64_t>(std::stoll(*s)); } catch (...) { return std::nullopt; }
    }
    if (json[pos] == 't') return 1;
    if (json[pos] == 'f') return 0;
    size_t end = pos;
    if (end < json.size() && (json[end] == '-' || json[end] == '+')) end++;
    while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end]))) end++;
    if (end == pos) return std::nullopt;
    try { return static_cast<int64_t>(std::stoll(std::string{ json.substr(pos, end - pos) })); }
    catch (...) { return std::nullopt; }
}

std::optional<uint32_t> FindJsonUint(std::string_view json, std::string_view key)
{
    auto value = FindJsonInt(json, key);
    if (!value || *value < 0) return std::nullopt;
    return static_cast<uint32_t>(*value);
}

std::string ExtractObject(std::string_view json, std::string_view key)
{
    const std::string needle = "\"" + std::string{ key } + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return {};
    pos = json.find(':', pos + needle.size());
    if (pos == std::string_view::npos) return {};
    pos++;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) pos++;
    if (pos >= json.size() || json[pos] != '{') return {};
    int depth = 0;
    size_t start = pos;
    for (; pos < json.size(); pos++)
    {
        if (json[pos] == '{') depth++;
        else if (json[pos] == '}')
        {
            depth--;
            if (depth == 0) return std::string{ json.substr(start, pos - start + 1) };
        }
        else if (json[pos] == '"')
        {
            pos++;
            while (pos < json.size() && json[pos] != '"')
            {
                if (json[pos] == '\\') pos++;
                if (pos < json.size()) pos++;
            }
        }
    }
    return {};
}

void ApplyProfileJson(const std::string &json)
{
    ServiceProfile profile;
    // defaults preserved from config when field missing
    const GCConfig &cfg = GetConfig();
    profile.primeStatus = cfg.m_primeStatus;
    profile.vacBanned = cfg.m_vacBanned;
    profile.commendedFriendly = cfg.m_commendedFriendly;
    profile.commendedTeaching = cfg.m_commendedTeaching;
    profile.commendedLeader = cfg.m_commendedLeader;
    profile.level = cfg.m_level;
    profile.xp = cfg.m_xp;
    profile.competitiveRank = cfg.m_competitiveRank;
    profile.competitiveWins = cfg.m_competitiveWins;
    profile.wingmanRank = cfg.m_wingmanRank;
    profile.wingmanWins = cfg.m_wingmanWins;
    profile.dangerZoneRank = cfg.m_dangerZoneRank;
    profile.dangerZoneWins = cfg.m_dangerZoneWins;

    if (auto v = FindJsonInt(json, "prime_status")) profile.primeStatus = *v != 0;
    if (auto v = FindJsonInt(json, "vac_banned")) profile.vacBanned = *v != 0;
    if (auto v = FindJsonInt(json, "cmd_friendly")) profile.commendedFriendly = static_cast<int>(*v);
    if (auto v = FindJsonInt(json, "cmd_teaching")) profile.commendedTeaching = static_cast<int>(*v);
    if (auto v = FindJsonInt(json, "cmd_leader")) profile.commendedLeader = static_cast<int>(*v);
    if (auto v = FindJsonInt(json, "player_level")) profile.level = static_cast<int>(*v);
    if (auto v = FindJsonInt(json, "player_cur_xp")) profile.xp = static_cast<int>(*v);

    const std::string ranks = ExtractObject(json, "ranks");
    const std::string &r = ranks.empty() ? json : ranks;
    if (auto v = FindJsonInt(r, "competitive_rank")) profile.competitiveRank = static_cast<RankId>(*v);
    if (auto v = FindJsonInt(r, "competitive_wins")) profile.competitiveWins = static_cast<int>(*v);
    if (auto v = FindJsonInt(r, "wingman_rank")) profile.wingmanRank = static_cast<RankId>(*v);
    if (auto v = FindJsonInt(r, "wingman_wins")) profile.wingmanWins = static_cast<int>(*v);
    if (auto v = FindJsonInt(r, "dangerzone_rank")) profile.dangerZoneRank = static_cast<DangerZoneRankId>(*v);
    if (auto v = FindJsonInt(r, "dangerzone_wins")) profile.dangerZoneWins = static_cast<int>(*v);

    ApplyServiceProfile(profile);
}

bool ParseVersionResponse(const std::string &body, uint32_t &version)
{
    const std::string trimmed = Trim(body);
    if (trimmed.empty()) return false;

    if (trimmed.front() == '{')
    {
        auto v = FindJsonUint(trimmed, "version");
        if (!v) v = FindJsonUint(trimmed, "required_version");
        if (!v) v = FindJsonUint(trimmed, "latest_version");
        if (!v) return false;
        version = *v;
        return true;
    }

    try
    {
        unsigned long parsed = std::stoul(trimmed);
        version = static_cast<uint32_t>(parsed);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::string BuildUrl(const std::string &base, uint64_t steamId)
{
    std::string url = base;
    // Replace {steamid} placeholder if present.
    const std::string needle = "{steamid}";
    size_t pos = url.find(needle);
    if (pos != std::string::npos)
    {
        url.replace(pos, needle.size(), std::to_string(steamId));
        return url;
    }
    // Append ?steamid=... or &steamid=...
    url.push_back(url.find('?') == std::string::npos ? '?' : '&');
    url += "steamid=";
    url += std::to_string(steamId);
    return url;
}

const GCConfig::ServerEntry *SelectServer(const GCConfig &config)
{
    const GCConfig::ServerEntry *selected = nullptr;
    for (const auto &server : config.m_servers)
    {
        if (!selected || server.priority < selected->priority)
        {
            selected = &server;
        }
    }
    return selected;
}

} // namespace

namespace ServiceClient
{

void Initialize(uint64_t steamId)
{
    ServiceState &state = ServiceState::Instance();
    state.Reset();

    const GCConfig &config = GetConfig();
    const bool hasUpdatesServer = !config.m_updatesServerUrl.empty();
    const bool hasServers = !config.m_servers.empty();

    // #175: version check
    if (hasUpdatesServer)
    {
        ServiceVersionState version;
        version.enforced = true;
        version.localVersion = config.m_gcVersion;

        std::string body;
        if (ServiceHttp::Get(config.m_updatesServerUrl, {}, body, 5))
        {
            uint32_t required = 0;
            if (ParseVersionResponse(body, required))
            {
                version.online = true;
                version.requiredVersion = required;
                Platform::Print("Service: updates server ok, local=%u required=%u\n",
                    version.localVersion, version.requiredVersion);
            }
            else
            {
                // Unparseable response is treated as unreachable/fail-closed.
                Platform::Print("Service: updates server response was invalid, blocking\n");
            }
        }
        else
        {
            Platform::Print("Service: updates server unreachable, blocking\n");
        }

        // Fail-closed: if enforced but not online, block.
        if (!version.online)
        {
            state.SetConnectionError(true);
        }
        state.SetVersion(version);
    }

    // #174: server profile + inventory
    if (hasServers)
    {
        const GCConfig::ServerEntry *server = SelectServer(config);
        if (!server)
        {
            state.SetConnectionError(true);
            return;
        }

        std::string body;
        const std::string profileUrl = BuildUrl(server->url, steamId);
        if (!ServiceHttp::Get(profileUrl, server->token, body, 5))
        {
            Platform::Print("Service: profile server '%s' unreachable, blocking\n", server->name.c_str());
            state.SetConnectionError(true);
            state.SetProfileActive(true, server->name);
            return;
        }

        ApplyProfileJson(body);
        state.SetProfileActive(true, server->name);
        Platform::Print("Service: loaded profile from '%s'\n", server->name.c_str());

        // Inventory: separate URL (config inventory_url, or JSON inventory_url), else embedded VDF.
        std::string inventoryUrl = server->inventoryUrl;
        if (inventoryUrl.empty())
        {
            if (auto fromJson = FindJsonString(body, "inventory_url"))
            {
                inventoryUrl = *fromJson;
            }
        }

        if (!inventoryUrl.empty())
        {
            std::string inventoryBody;
            if (!ServiceHttp::Get(BuildUrl(inventoryUrl, steamId), server->token, inventoryBody, 5))
            {
                Platform::Print("Service: inventory server unreachable, blocking\n");
                state.SetConnectionError(true);
                return;
            }
            state.SetInventoryData(std::move(inventoryBody));
        }
        else
        {
            // Support inline inventory VDF as JSON string "inventory_vdf".
            if (auto inv = FindJsonString(body, "inventory_vdf"))
            {
                state.SetInventoryData(*inv);
            }
            // If no inventory is provided by server, keep local inventory (not blocking).
        }
    }

    // Offline mode when nothing configured: do nothing, preserve existing behavior.
}

} // namespace ServiceClient
