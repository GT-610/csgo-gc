#pragma once

#include <cstdint>
#include <string>

class UpdateCheck
{
public:
    static UpdateCheck &Instance();

    void Run();

    bool Configured() const;
    bool ConnectionError() const;
    bool UpdateRequired() const;
    bool Blocked() const;
    uint32_t ForcedAppIdVersion() const;

private:
    bool m_configured{};
    bool m_connectionError{};
    bool m_updateRequired{};
    uint32_t m_requiredVersion{};
};
