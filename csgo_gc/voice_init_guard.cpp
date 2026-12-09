#include "stdafx.h"
#include "voice_init_guard.h"
#include "voice_init_guard_patch.h"
#include "platform.h"

#include <funchook.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace VoiceInitGuard
{
namespace
{

static funchook_t *s_funchook;
static std::mutex s_patchMutex;
static bool s_hookInstalled;
static bool s_patchResultLogged;

static bool IsCeltModulePath(const char *path)
{
    if (!path)
    {
        return false;
    }

    const char *baseName = path;
    for (const char *cursor = path; *cursor; ++cursor)
    {
        if (*cursor == '/' || *cursor == '\\')
        {
            baseName = cursor + 1;
        }
    }

    static constexpr char celtName[] = "vaudio_celt";
    for (size_t i = 0; i < sizeof(celtName) - 1; ++i)
    {
        unsigned char actual = static_cast<unsigned char>(baseName[i]);
        if (!actual)
        {
            return i == sizeof(celtName) - 1;
        }
#ifdef _WIN32
        actual = static_cast<unsigned char>(tolower(actual));
#endif
        if (actual != celtName[i])
        {
            return false;
        }
    }

    const char suffix = baseName[sizeof(celtName) - 1];
    return suffix == '\0' || suffix == '.' || suffix == '_';
}

#ifdef _WIN32
// Resolve the x86 code section of the module this load call just returned.
// Working from the handle keeps the guard tied to the image the engine is
// about to use, even if another module of the same name is already mapped.
static bool GetCeltCodeSection(HMODULE module, uint8_t **start, size_t &size)
{
    auto *base = reinterpret_cast<uint8_t *>(module);
    auto *dosHeader = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE)
    {
        return false;
    }

    auto *ntHeaders = reinterpret_cast<IMAGE_NT_HEADERS32 *>(base + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE
        || ntHeaders->FileHeader.Machine != IMAGE_FILE_MACHINE_I386)
    {
        return false;
    }

    auto *sectionHeader = IMAGE_FIRST_SECTION(ntHeaders);
    for (WORD i = 0; i < ntHeaders->FileHeader.NumberOfSections; i++)
    {
        if (!(sectionHeader[i].Characteristics & IMAGE_SCN_CNT_CODE))
        {
            continue;
        }

        *start = base + sectionHeader[i].VirtualAddress;
        size = sectionHeader[i].Misc.VirtualSize;
        return size != 0;
    }

    return false;
}
#else
using Dlopen_t = void *(*)(const char *, int);
static Dlopen_t s_originalDlopen;
#endif

// Turn the signed upper-bound-only check into an unsigned range check so a
// negative version coming from the network can no longer index before the
// four-entry table. Returns false when the image is not the verified one, in
// which case the caller must not let the engine initialise the codec.
static bool MakeCeltVersionCheckSafe(uint8_t *codeStart, size_t codeSize)
{
    std::lock_guard lock{ s_patchMutex };

    size_t opcodeOffset = 0;
    CeltVersionCheckStatus status = FindCeltVersionCheck(codeStart, codeSize, opcodeOffset);

    if (status == CeltVersionCheckStatus::NeedsPatch)
    {
        const uint8_t originalOpcode = codeStart[opcodeOffset];
        const uint8_t safeOpcode = originalOpcode == 0x8D ? 0x83 : 0x73;
        if (!Platform::WriteToProtectedMemory(codeStart + opcodeOffset, &safeOpcode, 1, true))
        {
            return false;
        }

        size_t verifiedOffset = 0;
        status = FindCeltVersionCheck(codeStart, codeSize, verifiedOffset);
        if (status != CeltVersionCheckStatus::AlreadyPatched || verifiedOffset != opcodeOffset)
        {
            return false;
        }
    }

    if (status != CeltVersionCheckStatus::AlreadyPatched)
    {
        return false;
    }

    if (!s_patchResultLogged)
    {
        s_patchResultLogged = true;
        Platform::Print("voiceinit guard: CELT version check now rejects negative and out-of-range versions\n");
    }

    return true;
}

static bool IsAlreadyLoadedCeltSafe()
{
    uint8_t *codeStart = nullptr;
    uint8_t *codeEnd = nullptr;
    if (!Platform::GetModuleCodeSection("vaudio_celt", &codeStart, &codeEnd)
        || !codeStart || !codeEnd || codeEnd <= codeStart
        || Platform::GetModuleBitness("vaudio_celt") != 32)
    {
        return false;
    }

    return MakeCeltVersionCheckSafe(codeStart, static_cast<size_t>(codeEnd - codeStart));
}

#ifdef _WIN32
using LoadLibraryExA_t = HMODULE(WINAPI *)(LPCSTR, HANDLE, DWORD);
static LoadLibraryExA_t s_originalLoadLibraryExA;

static HMODULE WINAPI Hook_LoadLibraryExA(LPCSTR fileName, HANDLE file, DWORD flags)
{
    HMODULE module = s_originalLoadLibraryExA(fileName, file, flags);
    if (!module || !IsCeltModulePath(fileName))
    {
        return module;
    }

    uint8_t *codeStart = nullptr;
    size_t codeSize = 0;
    if (GetCeltCodeSection(module, &codeStart, codeSize) && MakeCeltVersionCheckSafe(codeStart, codeSize))
    {
        return module;
    }

    // Fail closed: the engine sees a failed load, prints "Unable to load voice
    // codec" and disables voice, so it never reaches the codec's Init with an
    // attacker-controlled version. The module is deliberately left mapped
    // instead of being unloaded, because this codec's teardown path is not
    // safe to run from inside a loader hook.
    Platform::Print("voiceinit guard: refusing an unsupported CELT module; voice codec disabled for safety\n");
    return nullptr;
}
#else
static void *Hook_dlopen(const char *fileName, int flags)
{
    void *module = s_originalDlopen(fileName, flags);
    if (!module || !IsCeltModulePath(fileName))
    {
        return module;
    }

    if (IsAlreadyLoadedCeltSafe())
    {
        return module;
    }

    // Same fail-closed contract as on Windows: report a failed load rather
    // than unloading the module from inside the loader hook.
    Platform::Print("voiceinit guard: refusing an unsupported CELT module; voice codec disabled for safety\n");
    return nullptr;
}
#endif

template<typename Function>
static void InstallLoaderHook(const char *name, Function target, Function hook, Function &original)
{
    s_funchook = funchook_create();
    if (!s_funchook)
    {
        Platform::Error("voiceinit guard: funchook_create failed");
    }

    void *trampoline = reinterpret_cast<void *>(target);
    int result = funchook_prepare(s_funchook, &trampoline, reinterpret_cast<void *>(hook));
    if (result != 0)
    {
        Platform::Error("voiceinit guard: could not prepare %s hook: %s", name,
            funchook_error_message(s_funchook));
    }

    original = reinterpret_cast<Function>(trampoline);
    result = funchook_install(s_funchook, 0);
    if (result != 0)
    {
        Platform::Error("voiceinit guard: could not install %s hook: %s", name,
            funchook_error_message(s_funchook));
    }
}

} // namespace

void Install()
{
    if (s_hookInstalled)
    {
        return;
    }

#ifdef _WIN32
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto loadLibraryExA = kernel32
        ? reinterpret_cast<LoadLibraryExA_t>(GetProcAddress(kernel32, "LoadLibraryExA"))
        : nullptr;
    if (!loadLibraryExA)
    {
        Platform::Error("voiceinit guard: could not resolve LoadLibraryExA");
    }

    InstallLoaderHook("LoadLibraryExA", loadLibraryExA, &Hook_LoadLibraryExA,
        s_originalLoadLibraryExA);
#else
    auto dlopenFunction = reinterpret_cast<Dlopen_t>(dlsym(RTLD_DEFAULT, "dlopen"));
    if (!dlopenFunction)
    {
        Platform::Error("voiceinit guard: could not resolve dlopen");
    }

    InstallLoaderHook("dlopen", dlopenFunction, &Hook_dlopen, s_originalDlopen);
#endif

    s_hookInstalled = true;

    // Usually the codec is loaded lazily, but if an embedding launcher loaded it
    // before InstallGC, patch it now or refuse to start without a safe guard.
    if (Platform::GetModuleBitness("vaudio_celt") != 0 && !IsAlreadyLoadedCeltSafe())
    {
        Platform::Error("voiceinit guard: an already-loaded CELT module is unsupported");
    }

    Platform::Print("voiceinit guard: armed before client engine startup\n");
}

} // namespace VoiceInitGuard
