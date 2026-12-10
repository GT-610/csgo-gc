#include "voice_init_guard_patch.h"

#include <cstring>

namespace VoiceInitGuard
{
namespace
{

static bool Matches(const uint8_t *code, size_t codeSize, size_t offset,
    const uint8_t *bytes, size_t count)
{
    return offset <= codeSize && count <= codeSize - offset
        && memcmp(code + offset, bytes, count) == 0;
}

static bool IsFalseReturnPath(const uint8_t *code, size_t codeSize, size_t offset)
{
    // xor eax,eax; pop esi; pop ebp; ret 0x0c
    static constexpr uint8_t FalseReturn[] = { 0x32, 0xC0, 0x5E, 0x5D, 0xC2, 0x0C, 0x00 };
    return Matches(code, codeSize, offset, FalseReturn, sizeof(FalseReturn));
}

} // namespace

bool GetSafeCeltBranchOpcode(uint8_t branchOpcode, uint8_t &safeOpcode)
{
    switch (branchOpcode)
    {
    case 0x8D: // near JGE
        safeOpcode = 0x83; // near JAE
        return true;
    case 0x7D: // short JGE
        safeOpcode = 0x73; // short JAE
        return true;
    case 0x83: // already-safe near JAE
    case 0x73: // already-safe short JAE
        safeOpcode = branchOpcode;
        return true;
    default:
        return false;
    }
}

CeltVersionCheckStatus FindCeltVersionCheck(const uint8_t *code, size_t codeSize,
    size_t &branchOpcodeOffset)
{
    if (!code)
    {
        return CeltVersionCheckStatus::Unsupported;
    }

    static constexpr uint8_t CompareEaxVersion[] = { 0x83, 0xF8, 0x04 };
    static constexpr uint8_t IndexTable[] = {
        0x89, 0x46, 0x10, // mov [esi+0x10], eax
        0x8D, 0x04, 0x40, // lea eax, [eax+eax*2]
        0x8B, 0x0C, 0x85, // mov ecx, [eax*4+table]
    };

    size_t matchCount = 0;
    size_t matchedOpcodeOffset = 0;
    bool alreadyPatched = false;

    for (size_t compareOffset = 0;
         compareOffset <= codeSize && sizeof(CompareEaxVersion) <= codeSize - compareOffset;
         ++compareOffset)
    {
        if (!Matches(code, codeSize, compareOffset, CompareEaxVersion, sizeof(CompareEaxVersion)))
        {
            continue;
        }

        const size_t branchOffset = compareOffset + sizeof(CompareEaxVersion);
        size_t candidateOpcodeOffset = 0;
        size_t fallthroughOffset = 0;
        size_t branchTarget = 0;
        uint8_t branchOpcode = 0;

        if (branchOffset <= codeSize && codeSize - branchOffset >= 6
            && code[branchOffset] == 0x0F
            && (code[branchOffset + 1] == 0x8D || code[branchOffset + 1] == 0x83))
        {
            int32_t displacement;
            memcpy(&displacement, code + branchOffset + 2, sizeof(displacement));
            const int64_t target = static_cast<int64_t>(branchOffset + 6) + displacement;
            if (target < 0 || static_cast<uint64_t>(target) > codeSize)
            {
                continue;
            }

            branchOpcode = code[branchOffset + 1];
            candidateOpcodeOffset = branchOffset + 1;
            fallthroughOffset = branchOffset + 6;
            branchTarget = static_cast<size_t>(target);
        }
        else if (branchOffset <= codeSize && codeSize - branchOffset >= 2
            && (code[branchOffset] == 0x7D || code[branchOffset] == 0x73))
        {
            const int8_t displacement = static_cast<int8_t>(code[branchOffset + 1]);
            const int64_t target = static_cast<int64_t>(branchOffset + 2) + displacement;
            if (target < 0 || static_cast<uint64_t>(target) > codeSize)
            {
                continue;
            }

            branchOpcode = code[branchOffset];
            candidateOpcodeOffset = branchOffset;
            fallthroughOffset = branchOffset + 2;
            branchTarget = static_cast<size_t>(target);
        }
        else
        {
            continue;
        }

        // This exact sequence is the vulnerable four-entry table access in the
        // supported x86 CELT codec. Requiring both the table access and the
        // false-return target keeps a coincidental comparison from being patched.
        constexpr size_t IndexTableInstructionSize = sizeof(IndexTable) + sizeof(uint32_t);
        if (fallthroughOffset > codeSize
            || codeSize - fallthroughOffset < IndexTableInstructionSize
            || !Matches(code, codeSize, fallthroughOffset, IndexTable, sizeof(IndexTable))
            || !IsFalseReturnPath(code, codeSize, branchTarget))
        {
            continue;
        }

        ++matchCount;
        matchedOpcodeOffset = candidateOpcodeOffset;
        alreadyPatched = branchOpcode == 0x83 || branchOpcode == 0x73;
    }

    if (matchCount != 1)
    {
        branchOpcodeOffset = 0;
        return CeltVersionCheckStatus::Unsupported;
    }

    branchOpcodeOffset = matchedOpcodeOffset;
    return alreadyPatched ? CeltVersionCheckStatus::AlreadyPatched
                          : CeltVersionCheckStatus::NeedsPatch;
}

} // namespace VoiceInitGuard
