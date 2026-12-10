#include "voice_init_guard_patch.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

static void Check(bool condition, const char *description)
{
    printf("%s: %s\n", condition ? "PASS" : "FAIL", description);
    if (!condition)
    {
        ++g_failures;
    }
}

// The vulnerable sequence, exactly as it appears in the final CS:GO
// vaudio_celt.dll: compare eax with CELT_VERSION (4), signed JGE over the
// false-return path, then index the four-entry version table. The table
// displacement is deliberately excluded from the signature because the image
// base moves under ASLR.
static const uint8_t kPrologue[] = {
    0x83, 0xF8, 0x04,                         // cmp eax, 4
    0x0F, 0x8D, 0x27, 0x00, 0x00, 0x00,       // jge false_return (+0x27)
    0x89, 0x46, 0x10,                         // mov [esi+0x10], eax
    0x8D, 0x04, 0x40,                         // lea eax, [eax+eax*2]
    0x8B, 0x0C, 0x85,                         // mov ecx, [eax*4+table]
};

static const uint8_t kFalseReturn[] = {
    0x32, 0xC0, 0x5E, 0x5D, 0xC2, 0x0C, 0x00, // xor eax,eax; pop esi; pop ebp; ret 0xc
};

// In the shipped module the false-return path sits well past the table access,
// so the fixture keeps that distance instead of packing the bytes together.
static constexpr size_t kFalseReturnOffset = 48;
static constexpr size_t kCodeSize = kFalseReturnOffset + sizeof(kFalseReturn);
static constexpr size_t kBranchOpcodeOffset = 4;
static constexpr size_t kBranchDisplacementOffset = 6;
static constexpr size_t kShortFalseReturnOffset = 32;
static constexpr size_t kShortCodeSize = kShortFalseReturnOffset + sizeof(kFalseReturn);

static void BuildShortVulnerable(uint8_t *code)
{
    memset(code, 0x90, kShortCodeSize);
    memcpy(code, kPrologue, 3); // cmp eax, 4
    code[3] = 0x7D; // short jge
    code[4] = static_cast<uint8_t>(kShortFalseReturnOffset - 5);
    memcpy(code + 5, kPrologue + 9, 9); // table-load instruction prefix
    memcpy(code + kShortFalseReturnOffset, kFalseReturn, sizeof(kFalseReturn));
}

static void BuildVulnerable(uint8_t *code)
{
    memset(code, 0x90, kCodeSize);
    memcpy(code, kPrologue, sizeof(kPrologue));
    memcpy(code + kFalseReturnOffset, kFalseReturn, sizeof(kFalseReturn));
}

int main()
{
    uint8_t code[kCodeSize];
    size_t offset = 0;

    BuildVulnerable(code);
    Check(VoiceInitGuard::FindCeltVersionCheck(code, kCodeSize, offset)
            == VoiceInitGuard::CeltVersionCheckStatus::NeedsPatch,
        "vulnerable sequence is recognised");
    Check(offset == kBranchOpcodeOffset, "reported offset is the branch opcode");

    // The whole point of the guard: one byte turns the signed upper-bound-only
    // check into an unsigned range check, so negative values fail it.
    BuildVulnerable(code);
    code[kBranchOpcodeOffset] = 0x83;
    Check(VoiceInitGuard::FindCeltVersionCheck(code, kCodeSize, offset)
            == VoiceInitGuard::CeltVersionCheckStatus::AlreadyPatched,
        "patched sequence is recognised as already safe");
    Check(offset == kBranchOpcodeOffset, "patched offset is unchanged");

    uint8_t shortCode[kShortCodeSize];
    BuildShortVulnerable(shortCode);
    Check(VoiceInitGuard::FindCeltVersionCheck(shortCode, sizeof(shortCode), offset)
            == VoiceInitGuard::CeltVersionCheckStatus::NeedsPatch,
        "short-form vulnerable branch is recognised");
    Check(offset == 3, "short-form branch opcode offset is reported");
    uint8_t safeShortOpcode = 0;
    Check(VoiceInitGuard::GetSafeCeltBranchOpcode(shortCode[offset], safeShortOpcode)
            && safeShortOpcode == 0x73,
        "short JGE maps to short JAE");
    shortCode[offset] = safeShortOpcode;
    Check(VoiceInitGuard::FindCeltVersionCheck(shortCode, sizeof(shortCode), offset)
            == VoiceInitGuard::CeltVersionCheckStatus::AlreadyPatched,
        "short-form safe branch is recognised");

    // A second copy means the signature is ambiguous. Guessing which one is the
    // real check would risk patching unrelated code, so it must be refused.
    uint8_t duplicated[kCodeSize * 2];
    BuildVulnerable(duplicated);
    BuildVulnerable(duplicated + kCodeSize);
    Check(VoiceInitGuard::FindCeltVersionCheck(duplicated, sizeof(duplicated), offset)
            == VoiceInitGuard::CeltVersionCheckStatus::Unsupported,
        "ambiguous match is refused");

    uint8_t validThenInvalid[100];
    memset(validThenInvalid, 0x90, sizeof(validThenInvalid));
    BuildVulnerable(validThenInvalid);
    constexpr size_t kInvalidCandidateOffset = 64;
    memcpy(validThenInvalid + kInvalidCandidateOffset, kPrologue, 3);
    validThenInvalid[kInvalidCandidateOffset + 3] = 0x0F;
    validThenInvalid[kInvalidCandidateOffset + 4] = 0x8D;
    const int32_t invalidCandidateDisplacement = static_cast<int32_t>(kFalseReturnOffset)
        - static_cast<int32_t>(kInvalidCandidateOffset + 3 + 6);
    memcpy(validThenInvalid + kInvalidCandidateOffset + 5,
        &invalidCandidateDisplacement, sizeof(invalidCandidateDisplacement));
    Check(VoiceInitGuard::FindCeltVersionCheck(validThenInvalid, sizeof(validThenInvalid), offset)
            == VoiceInitGuard::CeltVersionCheckStatus::NeedsPatch,
        "valid match remains selected before an invalid later candidate");
    Check(offset == kBranchOpcodeOffset, "invalid later candidate does not overwrite the valid offset");

    // A comparison with the right shape but no four-entry table access behind
    // it is not this bug and must not be touched.
    BuildVulnerable(code);
    memset(code + sizeof(kPrologue) - 9, 0x90, 9);
    Check(VoiceInitGuard::FindCeltVersionCheck(code, kCodeSize, offset)
            == VoiceInitGuard::CeltVersionCheckStatus::Unsupported,
        "comparison without the table access is refused");

    // A branch that lands somewhere other than the false-return path is not
    // the check we verified.
    BuildVulnerable(code);
    code[kBranchDisplacementOffset] = 0x10;
    Check(VoiceInitGuard::FindCeltVersionCheck(code, kCodeSize, offset)
            == VoiceInitGuard::CeltVersionCheckStatus::Unsupported,
        "branch with an unrelated target is refused");

    // A branch that leaves the code section entirely is refused too.
    BuildVulnerable(code);
    code[kBranchDisplacementOffset] = 0x7F;
    Check(VoiceInitGuard::FindCeltVersionCheck(code, kCodeSize, offset)
            == VoiceInitGuard::CeltVersionCheckStatus::Unsupported,
        "branch leaving the code section is refused");

    BuildVulnerable(code);
    Check(VoiceInitGuard::FindCeltVersionCheck(code, kCodeSize - 1, offset)
            == VoiceInitGuard::CeltVersionCheckStatus::Unsupported,
        "truncated code section is refused");

    uint8_t truncatedTableInstruction[37];
    memset(truncatedTableInstruction, 0x90, sizeof(truncatedTableInstruction));
    constexpr size_t kLateCompareOffset = 16;
    constexpr size_t kLateBranchOffset = kLateCompareOffset + 3;
    constexpr size_t kLateFallthroughOffset = kLateBranchOffset + 6;
    memcpy(truncatedTableInstruction, kFalseReturn, sizeof(kFalseReturn));
    memcpy(truncatedTableInstruction + kLateCompareOffset, kPrologue, 3);
    truncatedTableInstruction[kLateBranchOffset] = 0x0F;
    truncatedTableInstruction[kLateBranchOffset + 1] = 0x8D;
    const int32_t backToFalseReturn = -static_cast<int32_t>(kLateFallthroughOffset);
    memcpy(truncatedTableInstruction + kLateBranchOffset + 2,
        &backToFalseReturn, sizeof(backToFalseReturn));
    memcpy(truncatedTableInstruction + kLateFallthroughOffset, kPrologue + 9, 9);
    Check(VoiceInitGuard::FindCeltVersionCheck(
            truncatedTableInstruction, sizeof(truncatedTableInstruction), offset)
            == VoiceInitGuard::CeltVersionCheckStatus::Unsupported,
        "incomplete table-load displacement at section end is refused");

    Check(VoiceInitGuard::FindCeltVersionCheck(nullptr, 0, offset)
            == VoiceInitGuard::CeltVersionCheckStatus::Unsupported,
        "null code section is refused");

    printf("%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
