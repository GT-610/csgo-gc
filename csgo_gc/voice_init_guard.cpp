#include "stdafx.h"
#include "voice_init_guard.h"
#include "voice_init_guard_patch.h"
#include "platform.h"

#ifndef _WIN32
#include <funchook.h>
#include <dlfcn.h>
#else
#include <windows.h>
#endif

namespace VoiceInitGuard
{
namespace
{

static std::mutex s_patchMutex;
static bool s_guardInstalled;
static bool s_patchResultLogged;
static bool s_patchFailed;

#ifndef _WIN32
static funchook_t *s_funchook;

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
        if (actual != static_cast<unsigned char>(celtName[i]))
        {
            return false;
        }
    }

    const char suffix = baseName[sizeof(celtName) - 1];
    return suffix == '\0' || suffix == '.' || suffix == '_';
}
#else
static HMODULE s_pinnedCeltModule;

// Return the loaded module's path without truncating long installation paths.
static bool GetModulePath(HMODULE module, std::wstring &path)
{
    std::vector<wchar_t> buffer(32768);
    DWORD length = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= static_cast<DWORD>(buffer.size()))
    {
        return false;
    }

    path.assign(buffer.data(), length);
    return true;
}

static bool GetFullPath(const std::wstring &path, std::wstring &fullPath)
{
    std::vector<wchar_t> buffer(32768);
    DWORD length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (length == 0 || length >= static_cast<DWORD>(buffer.size()))
    {
        return false;
    }

    fullPath.assign(buffer.data(), length);
    return true;
}

static bool PathsMatch(const std::wstring &left, const std::wstring &right)
{
    std::wstring fullLeft;
    std::wstring fullRight;
    if (!GetFullPath(left, fullLeft) || !GetFullPath(right, fullRight))
    {
        return false;
    }

    return CompareStringOrdinal(fullLeft.c_str(), static_cast<int>(fullLeft.size()),
        fullRight.c_str(), static_cast<int>(fullRight.size()), TRUE) == CSTR_EQUAL;
}
#endif

#ifdef _WIN32
// Resolve the x86 code section of the module this load call just returned.
static bool GetCeltCodeSection(HMODULE module, uint8_t **start, size_t &size)
{
    auto *base = reinterpret_cast<uint8_t *>(module);
    auto *dosHeader = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE || dosHeader->e_lfanew <= 0)
    {
        return false;
    }

    auto *ntHeaders = reinterpret_cast<IMAGE_NT_HEADERS32 *>(base + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE
        || ntHeaders->FileHeader.Machine != IMAGE_FILE_MACHINE_I386
        || ntHeaders->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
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
// four-entry table. Returns false when the image is not the verified one.
static bool MakeCeltVersionCheckSafe(uint8_t *codeStart, size_t codeSize)
{
    std::lock_guard lock{ s_patchMutex };
    if (s_patchFailed)
    {
        return false;
    }

    size_t opcodeOffset = 0;
    CeltVersionCheckStatus status = FindCeltVersionCheck(codeStart, codeSize, opcodeOffset);

    if (status == CeltVersionCheckStatus::NeedsPatch)
    {
        const uint8_t originalOpcode = codeStart[opcodeOffset];
        uint8_t safeOpcode = 0;
        if (!GetSafeCeltBranchOpcode(originalOpcode, safeOpcode) || safeOpcode == originalOpcode)
        {
            return false;
        }

        if (!Platform::WriteToProtectedMemory(codeStart + opcodeOffset, &safeOpcode, 1, true))
        {
            s_patchFailed = true;
            return false;
        }

        size_t verifiedOffset = 0;
        status = FindCeltVersionCheck(codeStart, codeSize, verifiedOffset);
        if (status != CeltVersionCheckStatus::AlreadyPatched || verifiedOffset != opcodeOffset)
        {
            s_patchFailed = true;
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

#ifndef _WIN32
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
#else
// CELT is loaded through the filesystem module interface, whose implementation
// lives outside engine.dll. The launcher runs InstallGC before LauncherMain and
// stores the game DLLs under the executable's bin directory. Preloading that
// exact image lets the filesystem's later EXECUTABLE_PATH load share it. Keep our
// reference for the process lifetime so Voice_Deinit cannot unload the patch.
static bool PreloadAndPinCelt()
{
    if (s_pinnedCeltModule)
    {
        return true;
    }

    HMODULE executable = GetModuleHandleW(nullptr);
    std::wstring executablePath;
    if (!executable || !GetModulePath(executable, executablePath))
    {
        return false;
    }

    size_t separator = executablePath.find_last_of(L"\\/");
    if (separator == std::wstring::npos)
    {
        return false;
    }

    std::wstring celtPath = executablePath.substr(0, separator + 1);
    celtPath.append(L"bin\\vaudio_celt.dll");

    // Refuse a same-named image from a different location. The filesystem's
    // EXECUTABLE_PATH loader resolves the codec from this bin directory; an
    // ambiguous pre-existing image could otherwise leave a second copy unpatched.
    HMODULE alreadyLoaded = GetModuleHandleW(L"vaudio_celt.dll");
    if (alreadyLoaded)
    {
        std::wstring loadedPath;
        if (!GetModulePath(alreadyLoaded, loadedPath) || !PathsMatch(loadedPath, celtPath))
        {
            return false;
        }
    }

    HMODULE module = LoadLibraryExW(celtPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module || (alreadyLoaded && module != alreadyLoaded))
    {
        return false;
    }

    // This reference is deliberately never released. The engine owns its own
    // LoadModule/UnloadModule reference, while this one keeps the patched image
    // mapped across Voice_Deinit and subsequent voice reinitialization.
    s_pinnedCeltModule = module;

    uint8_t *codeStart = nullptr;
    size_t codeSize = 0;
    return GetCeltCodeSection(module, &codeStart, codeSize)
        && MakeCeltVersionCheckSafe(codeStart, codeSize);
}
#endif

#ifndef _WIN32
static void *Hook_dlopen(const char *fileName, int flags)
{
    void *module = s_originalDlopen(fileName, flags);
    if (!module || !IsCeltModulePath(fileName))
    {
        return module;
    }

    // dlopen returned a retained reference. Resolve the codec factory from that
    // handle and locate its containing image so a similarly named client/server
    // module cannot satisfy verification for a different returned image.
    void *factory = dlsym(module, "CreateInterface");
    uint8_t *codeStart = nullptr;
    uint8_t *codeEnd = nullptr;
    if (factory && Platform::GetModuleCodeSectionFromAddress(factory, &codeStart, &codeEnd)
        && codeStart && codeEnd && codeEnd > codeStart
        && MakeCeltVersionCheckSafe(codeStart, static_cast<size_t>(codeEnd - codeStart)))
    {
        return module;
    }

    // Fail closed without unloading from inside a loader hook.
    Platform::Print("voiceinit guard: refusing an unsupported CELT module; voice codec disabled for safety\n");
    return nullptr;
}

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
#endif

} // namespace

void Install()
{
    if (s_guardInstalled)
    {
        return;
    }

#ifdef _WIN32
    if (!PreloadAndPinCelt())
    {
        Platform::Error("voiceinit guard: could not preload and safely pin vaudio_celt.dll");
    }
#else
    auto dlopenFunction = reinterpret_cast<Dlopen_t>(dlsym(RTLD_DEFAULT, "dlopen"));
    if (!dlopenFunction)
    {
        Platform::Error("voiceinit guard: could not resolve dlopen");
    }

    InstallLoaderHook("dlopen", dlopenFunction, &Hook_dlopen, s_originalDlopen);

    if (Platform::GetModuleBitness("vaudio_celt") != 0 && !IsAlreadyLoadedCeltSafe())
    {
        Platform::Error("voiceinit guard: an already-loaded CELT module is unsupported");
    }
#endif

    s_guardInstalled = true;
    Platform::Print("voiceinit guard: armed before client engine startup\n");
}

} // namespace VoiceInitGuard
