#pragma once

#include "config.h"

#include <mutex>
#include <string>

struct ServiceVersionState
{
    bool enforced{ false }; // updates_server configured
    bool online{ false };   // last version fetch succeeded
    uint32_t requiredVersion{ 0 };
    uint32_t localVersion{ 0 };

    bool Outdated() const { return enforced && online && localVersion < requiredVersion; }
};

// Startup-resolved state shared between the service client and ClientGC.
class ServiceState
{
public:
    static ServiceState &Instance();

    void Reset();
    void SetConnectionError(bool error);
    void SetProfileActive(bool active, std::string name);
    void SetVersion(const ServiceVersionState &version);
    void SetInventoryData(std::string vdf);

    bool ConnectionError() const;
    bool UpdateRequired() const;
    bool Blocked() const { return ConnectionError() || UpdateRequired(); }
    bool ProfileActive() const;
    const std::string &ProfileName() const;
    const std::string &InventoryData() const;
    // Value to advertise in required_appid_version when an update is required.
    uint32_t ForcedAppIdVersion() const;

private:
    mutable std::mutex m_mutex;
    bool m_connectionError{ false };
    bool m_profileActive{ false };
    std::string m_profileName;
    std::string m_inventoryData;
    ServiceVersionState m_version;
};
