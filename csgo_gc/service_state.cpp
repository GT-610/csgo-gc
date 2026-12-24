#include "stdafx.h"
#include "service_state.h"

#include <algorithm>

namespace
{
// Final legacy CS:GO client build is 1575. Any required_appid_version above it
// makes the archived client show "Update the game to continue playing".
constexpr uint32_t MinimumTriggeringAppIdVersion = 1576;
}

ServiceState &ServiceState::Instance()
{
    static ServiceState instance;
    return instance;
}

void ServiceState::Reset()
{
    std::lock_guard lock{ m_mutex };
    m_connectionError = false;
    m_profileActive = false;
    m_profileName.clear();
    m_inventoryData.clear();
    m_version = {};
}

void ServiceState::SetConnectionError(bool error)
{
    std::lock_guard lock{ m_mutex };
    m_connectionError = error;
}

void ServiceState::SetProfileActive(bool active, std::string name)
{
    std::lock_guard lock{ m_mutex };
    m_profileActive = active;
    m_profileName = std::move(name);
}

void ServiceState::SetVersion(const ServiceVersionState &version)
{
    std::lock_guard lock{ m_mutex };
    m_version = version;
}

void ServiceState::SetInventoryData(std::string vdf)
{
    std::lock_guard lock{ m_mutex };
    m_inventoryData = std::move(vdf);
}

bool ServiceState::ConnectionError() const
{
    std::lock_guard lock{ m_mutex };
    return m_connectionError;
}

bool ServiceState::UpdateRequired() const
{
    std::lock_guard lock{ m_mutex };
    return m_version.Outdated();
}

bool ServiceState::ProfileActive() const
{
    std::lock_guard lock{ m_mutex };
    return m_profileActive;
}

std::string ServiceState::ProfileName() const
{
    std::lock_guard lock{ m_mutex };
    return m_profileName;
}

std::string ServiceState::InventoryData() const
{
    std::lock_guard lock{ m_mutex };
    return m_inventoryData;
}

uint32_t ServiceState::ForcedAppIdVersion() const
{
    std::lock_guard lock{ m_mutex };
    if (!m_version.Outdated())
    {
        return 0;
    }
    return std::max(m_version.requiredVersion, MinimumTriggeringAppIdVersion);
}
