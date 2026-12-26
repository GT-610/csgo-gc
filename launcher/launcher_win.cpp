#include "gc_launch_options.h"

#include <windows.h>
#include <wchar.h>
#include <array>
#include <string>

#if !defined(DEDICATED)

#define DLL_EXPORT extern "C" __declspec(dllexport)

DLL_EXPORT DWORD NvOptimusEnablement = 1;
DLL_EXPORT int AmdPowerXpressRequestHighPerformance = 1;

// Security stubs - these are required by the game launcher but not used
// for actual security checks in our implementation
DLL_EXPORT bool BSecureAllowed(unsigned char *pData, int nSize, int nType)
{
    // Game expects this to return true to proceed with launch
    // The parameters are not used in our implementation
    return true;
}

DLL_EXPORT int CountFilesCompletedTrustCheck()
{
    // Game expects this to return 0 to indicate no pending checks
    return 0;
}

DLL_EXPORT int CountFilesNeedTrustCheck()
{
    // Game expects this to return 0 to indicate no files need checking
    return 0;
}

DLL_EXPORT int GetTotalFilesLoaded()
{
    // Game expects this to return 0 to indicate no files loaded yet
    return 0;
}

DLL_EXPORT int RuntimeCheck(int nType, int nFlags)
{
    // Game expects this to return 0 to indicate runtime is valid
    return 0;
}

#endif

#if defined(DEDICATED)
#define LAUNCHER_LIB "dedicated"
#define SYMBOL_NAME "DedicatedMain"
#else
#define LAUNCHER_LIB "launcher"
#define SYMBOL_NAME "LauncherMain"
#endif

typedef int (*OldLauncherMain_t)(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd);
typedef int (*NewLauncherMain_t)(bool bSecure, HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd);

// Signature verified against LauncherMain in the final supported CS:GO client.
// Unknown client launchers fail closed instead of guessing their ABI.
static bool HasSupportedLauncherMainSignature(const void *entryPoint)
{
#if defined(DEDICATED) || !defined(_M_IX86)
    return false;
#else
    static constexpr uint8_t Signature[] = {
        0x55, // push ebp
        0x8B, 0xEC, // mov ebp, esp
        0x83, 0xE4, 0xF8, // and esp, -8
        0x8B, 0x45, 0x0C, // mov eax, [ebp+0x0C]
        0x81, 0xEC, 0x1C, 0x02, 0x00, 0x00 // sub esp, 0x21C
    };

    return memcmp(entryPoint, Signature, sizeof(Signature)) == 0;
#endif
}

typedef void (*InstallGC_t)(bool dedicated);

static void ErrorMessageBox(const wchar_t *format, ...)
{
    va_list ap;
    wchar_t buffer[4096];

    va_start(ap, format);
    _vsnwprintf_s(buffer, std::size(buffer), format, ap);
    va_end(ap);

    MessageBoxW(nullptr, buffer, L"csgo_gc", MB_OK | MB_ICONERROR);
}

static const wchar_t *ErrorString(DWORD error)
{
    static wchar_t buffer[4096];

    int result = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM
            | FORMAT_MESSAGE_IGNORE_INSERTS
            | FORMAT_MESSAGE_MAX_WIDTH_MASK,
        nullptr,
        error,
        0,
        buffer,
        std::size(buffer),
        nullptr);

    return result ? buffer : L"Unknown error";
}

static void *LoadModuleAndFindSymbol(const wchar_t *absoluteModulePath, const char *symbol)
{
    HMODULE module = LoadLibraryExW(absoluteModulePath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module)
    {
        const DWORD error = GetLastError();
        const wchar_t *hint = L"";
        if (error == ERROR_PROC_NOT_FOUND)
        {
            hint = L"\nA required function is missing from a dependency. Check Windows and DLL versions.";
        }
        else if (error == ERROR_MOD_NOT_FOUND)
        {
            hint = L"\nCheck that this DLL and its dependencies are installed.";
        }
        ErrorMessageBox(L"Could not load '%ls':\nWin32 error %lu: %ls%ls",
            absoluteModulePath, error, ErrorString(error), hint);
        return nullptr;
    }

    void *function = GetProcAddress(module, symbol);
    if (!function)
    {
        const DWORD error = GetLastError();
        ErrorMessageBox(L"Could not find '%S' in '%ls':\nWin32 error %lu: %ls",
            symbol, absoluteModulePath, error, ErrorString(error));
        return nullptr;
    }

    return function;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd)
{
    wchar_t baseDir[MAX_PATH];
    wchar_t modulePath[MAX_PATH];

    DWORD baseDirLength = GetModuleFileNameW(nullptr, baseDir, std::size(baseDir));
    if (!baseDirLength || baseDirLength == std::size(baseDir))
    {
        const DWORD error = GetLastError();
        ErrorMessageBox(L"GetModuleFileName failed:\nWin32 error %lu: %ls", error, ErrorString(error));
        return 1;
    }

    // rip off exe from the path
    wchar_t *slash = wcsrchr(baseDir, '\\');
    if (!slash)
    {
        ErrorMessageBox(L"Could not determine the launcher directory");
        return 1;
    }

    *slash = '\0';

    // add bin dir to PATH
    {
        // allocate this on the heap
        std::wstring replacePath;
        replacePath.reserve(2048);

        replacePath.append(baseDir);
        replacePath.append(L"\\bin\\" GC_LIB_DIR "\\;");

        const wchar_t *currentPath = _wgetenv(L"PATH");
        if (currentPath)
        {
            replacePath.append(currentPath);
        }

        _wputenv_s(L"PATH", replacePath.c_str());
    }

    // Decide whether to load csgo_gc before touching its DLL. In vanilla mode
    // we skip InstallGC entirely, so no Steam hooks, RCON or steam.inf rewrite.
    std::string filteredCmdLine{ lpCmdLine ? lpCmdLine : "" };
    const GCLaunch::Options launchOptions = GCLaunch::ParseWindowsCommandLine(filteredCmdLine);
    const bool loadGc = launchOptions.gcOverride >= 0
        ? launchOptions.gcOverride != 0
        : GCLaunch::ReadEnableCsgoGcDefault("csgo_gc/config.txt") != 0;

    _snwprintf_s(modulePath, std::size(modulePath), L"%ls\\bin\\" GC_LIB_DIR "\\" LAUNCHER_LIB GC_LIB_SUFFIX GC_LIB_EXTENSION, baseDir);
    void *LauncherMain = LoadModuleAndFindSymbol(modulePath, SYMBOL_NAME);
    if (!LauncherMain)
    {
        // LoadModuleAndFindSymbol told us why
        return 1;
    }

    if (loadGc)
    {
        _snwprintf_s(modulePath, std::size(modulePath), L"%ls\\csgo_gc\\" GC_LIB_DIR "\\"
                                                        "csgo_gc" GC_LIB_EXTENSION,
            baseDir);
        InstallGC_t InstallGC = (InstallGC_t)LoadModuleAndFindSymbol(modulePath, "InstallGC");
        if (!InstallGC)
        {
            // LoadModuleAndFindSymbol told us why
            return 1;
        }

#if defined(DEDICATED)
        InstallGC(true);
#else
        InstallGC(false);
#endif
    }

#if defined(DEDICATED)
    return reinterpret_cast<OldLauncherMain_t>(LauncherMain)(hInstance, hPrevInstance, filteredCmdLine.data(), nShowCmd);
#else
    if (!HasSupportedLauncherMainSignature(LauncherMain))
    {
        ErrorMessageBox(L"Unsupported LauncherMain ABI");
        return 1;
    }

    return reinterpret_cast<NewLauncherMain_t>(LauncherMain)(true, hInstance, hPrevInstance, filteredCmdLine.data(), nShowCmd);
#endif
}
