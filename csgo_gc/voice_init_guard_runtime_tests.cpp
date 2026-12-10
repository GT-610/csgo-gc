#include "voice_init_guard_patch.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>

class IVoiceCodec
{
protected:
    virtual ~IVoiceCodec() = default;

public:
    virtual bool Init(int quality) = 0;
    virtual void Release() = 0;
    virtual int Compress(const char *, int, char *, int, bool) = 0;
    virtual int Decompress(const char *, int, char *, int) = 0;
    virtual bool ResetState() = 0;
};

using CreateInterfaceFn = void *(*)(const char *, int *);

static bool PatchLoadedCelt(HMODULE module)
{
    auto *base = reinterpret_cast<uint8_t *>(module);
    auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
    {
        return false;
    }

    auto *nt = reinterpret_cast<IMAGE_NT_HEADERS32 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386)
    {
        return false;
    }

    auto *section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        if (!(section[i].Characteristics & IMAGE_SCN_CNT_CODE))
        {
            continue;
        }

        auto *start = base + section[i].VirtualAddress;
        size_t size = section[i].Misc.VirtualSize;
        size_t offset = 0;
        VoiceInitGuard::CeltVersionCheckStatus status =
            VoiceInitGuard::FindCeltVersionCheck(start, size, offset);
        if (status == VoiceInitGuard::CeltVersionCheckStatus::AlreadyPatched)
        {
            return true;
        }
        if (status != VoiceInitGuard::CeltVersionCheckStatus::NeedsPatch)
        {
            return false;
        }

        uint8_t safeOpcode = 0;
        if (!VoiceInitGuard::GetSafeCeltBranchOpcode(start[offset], safeOpcode)
            || safeOpcode == start[offset])
        {
            return false;
        }

        DWORD oldProtect = 0;
        if (!VirtualProtect(start + offset, 1, PAGE_EXECUTE_READWRITE, &oldProtect))
        {
            return false;
        }

        memcpy(start + offset, &safeOpcode, 1);
        const bool cacheSyncOk = FlushInstructionCache(GetCurrentProcess(), start + offset, 1) != FALSE;

        DWORD ignored = 0;
        const bool restoreOk = VirtualProtect(start + offset, 1, oldProtect, &ignored) != FALSE;
        if (!cacheSyncOk || !restoreOk)
        {
            return false;
        }

        size_t verifiedOffset = 0;
        return VoiceInitGuard::FindCeltVersionCheck(start, size, verifiedOffset)
                == VoiceInitGuard::CeltVersionCheckStatus::AlreadyPatched
            && verifiedOffset == offset;
    }

    return false;
}

static int TestCelt(const char *path, bool applyPatch)
{
    HMODULE module = LoadLibraryExA(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module)
    {
        fprintf(stderr, "LoadLibraryExA failed: %lu\n", GetLastError());
        return 2;
    }

    if (applyPatch && !PatchLoadedCelt(module))
    {
        fprintf(stderr, "the verified CELT guard signature was not patched\n");
        FreeLibrary(module);
        return 3;
    }

    // The guard keeps one loader reference for the process lifetime. The
    // filesystem's later LoadModule call must share this mapped image, and its
    // unload must not remove the patched copy.
    HMODULE engineReference = LoadLibraryExA(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (engineReference != module)
    {
        fprintf(stderr, "a repeated load did not return the pinned CELT image\n");
        return 9;
    }
    if (!FreeLibrary(engineReference) || GetModuleHandleA("vaudio_celt.dll") != module)
    {
        fprintf(stderr, "releasing the second reference removed the pinned CELT image\n");
        return 10;
    }

    if (applyPatch && !PatchLoadedCelt(module))
    {
        fprintf(stderr, "CELT patch was lost after releasing the second reference\n");
        return 11;
    }

    auto factory = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(module, "CreateInterface"));
    if (!factory)
    {
        fprintf(stderr, "CreateInterface export missing\n");
        FreeLibrary(module);
        return 4;
    }

    // Unpatched mode exists only to observe the original behaviour of the
    // shipped module. It is the baseline that shows what the guard prevents.
    if (!applyPatch)
    {
        auto *codec = static_cast<IVoiceCodec *>(factory("vaudio_celt", nullptr));
        if (!codec)
        {
            fprintf(stderr, "vaudio_celt factory returned null\n");
            return 8;
        }

        const bool accepted = codec->Init(-1);
        printf("unpatched Init(-1) returned %d (1 means the negative version reached the table index)\n",
            accepted ? 1 : 0);
        return 0;
    }

    auto createCodec = [&](int expectedQuality, bool expectedResult) {
        auto *codec = static_cast<IVoiceCodec *>(factory("vaudio_celt", nullptr));
        if (!codec)
        {
            fprintf(stderr, "vaudio_celt factory returned null\n");
            return false;
        }

        bool result = codec->Init(expectedQuality);
        codec->Release();
        if (result != expectedResult)
        {
            fprintf(stderr, "Init(%d) returned %d, expected %d\n", expectedQuality,
                result ? 1 : 0, expectedResult ? 1 : 0);
            return false;
        }
        return true;
    };

    // A supported table index must retain the original behavior.
    if (!createCodec(0, true))
    {
        FreeLibrary(module);
        return 5;
    }

    // This is the network-controlled negative value that previously indexed
    // before g_CeltVersion. The patched branch must reject it before the load.
    if (!createCodec(-1, false))
    {
        FreeLibrary(module);
        return 6;
    }

    if (!createCodec(4, false))
    {
        FreeLibrary(module);
        return 7;
    }

    puts("CELT guard runtime test passed: Init(0) works, Init(-1) and Init(4) reject");
    return 0;
}
#endif

int main(int argc, char **argv)
{
#ifdef _WIN32
    const char *path = "vaudio_celt.dll";
    bool applyPatch = true;

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--unpatched") == 0)
        {
            applyPatch = false;
        }
        else
        {
            path = argv[i];
        }
    }

    return TestCelt(path, applyPatch);
#else
    (void)argc;
    (void)argv;
    puts("CELT guard runtime test is Windows-only");
    return 0;
#endif
}
