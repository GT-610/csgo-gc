#pragma once

#include <cstdint>
#include <string>

namespace ServiceClient
{
// Runs once at startup before ClientGC/Inventory are created.
// Applies profile to config and stores service state for ClientGC.
void Initialize(uint64_t steamId);
}
