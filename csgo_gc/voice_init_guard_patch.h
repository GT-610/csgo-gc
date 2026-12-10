#pragma once

#include <stddef.h>
#include <stdint.h>

namespace VoiceInitGuard
{

enum class CeltVersionCheckStatus
{
    NeedsPatch,
    AlreadyPatched,
    Unsupported,
};

// Map either signed JGE encoding to the corresponding unsigned JAE encoding.
// Already-safe JAE opcodes map to themselves; unsupported opcodes return false.
bool GetSafeCeltBranchOpcode(uint8_t branchOpcode, uint8_t &safeOpcode);

// must compare eax with CELT_VERSION (4), branch on signed >=, then index the
// four-entry version table. Its branch target must be the function's false
// return path. The patch changes JGE to JAE so negative versions are rejected.
CeltVersionCheckStatus FindCeltVersionCheck(const uint8_t *code, size_t codeSize,
    size_t &branchOpcodeOffset);

} // namespace VoiceInitGuard
