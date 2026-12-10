#include "stdafx.h"
#include "platform.h"
#include "config.h" // yuck
#include <windows.h>

namespace Platform
{

using ConColorMsg_t = void (*)(const uint8_t *, const char *, ...);
static ConColorMsg_t s_ConColorMsg;

void Initialize()
{
    // remove the old log file
    DeleteFileA("gc_log.txt");

    HMODULE tier0 = GetModuleHandleW(L"tier0.dll");
    if (tier0)
    {
        s_ConColorMsg = (ConColorMsg_t)GetProcAddress(tier0, "?ConColorMsg@@YAXABVColor@@PBDZZ");
    }
}

void Print(const char *format, ...)
{
    va_list ap;
    char buffer[4096];

    va_start(ap, format);
    vsnprintf(buffer, sizeof(buffer), format, ap);
    va_end(ap);

    // Buffer first, then consult the config. Messages logged while the config
    // is still under construction would otherwise be dropped entirely.
    LogOutput logOutput = GetConfig().m_logOutput;
    if (logOutput <= LogOutputNone)
    {
        // no logging
        return;
    }

    if (s_ConColorMsg)
    {
        uint8_t color[4] = { 0, 255, 128, 255 };
        s_ConColorMsg(color, "[GC] %s", buffer);
    }

    // optionally also log to file
    if (logOutput >= LogOutputFile)
    {
        FILE *f = fopen("gc_log.txt", "a");
        if (f)
        {
            fprintf(f, "%s", buffer);
            fclose(f);
        }
    }
}

void Error(const char *format, ...)
{
    va_list ap;
    char buffer[4096];

    va_start(ap, format);
    vsnprintf(buffer, sizeof(buffer), format, ap);
    va_end(ap);

    MessageBoxA(nullptr, buffer, "csgo_gc", MB_OK | MB_ICONERROR);
    ExitProcess(1);
}

bool SteamClientPath(void *buffer, size_t bufferSize)
{
    HMODULE steamclient = GetModuleHandleW(L"steamclient.dll");
    if (!steamclient)
    {
        return false;
    }

    DWORD bufferLength = static_cast<DWORD>(bufferSize / sizeof(wchar_t));
    DWORD result = GetModuleFileNameW(steamclient, reinterpret_cast<wchar_t *>(buffer), bufferLength);
    return result > 0 && result < bufferLength;
}

void *LoadDynamicLibrary(const void *pathBuffer)
{
    const wchar_t *path = reinterpret_cast<const wchar_t *>(pathBuffer);

    // Bare Steam API names rely on the normal Windows DLL search order. The
    // DLL-load-directory flag is only valid when the path is fully qualified.
    if (!wcschr(path, L'\\') && !wcschr(path, L'/'))
    {
        return LoadLibraryW(path);
    }

    return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}

void *GetSymbol(void *handle, const char *symbol)
{
    return GetProcAddress(static_cast<HMODULE>(handle), symbol);
}

void *ModuleFactory(std::string_view moduleName)
{
    std::string actualModuleName;
    actualModuleName.assign(moduleName);
    actualModuleName.append(".dll");

    HMODULE module = GetModuleHandleA(actualModuleName.c_str());
    if (!module)
    {
        return nullptr;
    }

    return GetProcAddress(module, "CreateInterface");
}

void SetEnvVar(const char *name, const char *value)
{
    SetEnvironmentVariableA(name, value);
}

bool WriteToProtectedMemory(void *address, const void *data, size_t size, bool needsExecute)
{
    DWORD newProtect = needsExecute ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    DWORD oldProtect;

    if (!VirtualProtect(address, size, newProtect, &oldProtect))
    {
        return false;
    }

    memcpy(address, data, size);
    bool restoreOk = VirtualProtect(address, size, oldProtect, &oldProtect);

    if (needsExecute)
    {
        restoreOk = FlushInstructionCache(GetCurrentProcess(), address, size) && restoreOk;
    }

    return restoreOk;
}

static void *Q_memmem(const void *_haystack, size_t haystack_len, const void *_needle, size_t needle_len)
{
    uint8_t *haystack = (uint8_t *)_haystack;
    uint8_t *needle = (uint8_t *)_needle;

    uint8_t *ptr = haystack;
    uint8_t *end = haystack + haystack_len;

    while ((size_t)(end - ptr) >= needle_len)
    {
        ptr = (uint8_t *)memchr(ptr, *needle, end - ptr);
        if (!ptr)
        {
            return NULL;
        }

        if (!memcmp(ptr, needle, needle_len))
        {
            return ptr;
        }

        ptr++;
    }

    return NULL;
}

bool UpdateGraffitiKey(std::string_view moduleName, const void *original, const void *replacement, size_t size)
{
    std::string actualModuleName;
    actualModuleName.assign(moduleName);
    actualModuleName.append(".dll");

    HMODULE module = GetModuleHandleA(actualModuleName.c_str());
    if (!module)
    {
        return false;
    }

    LPBYTE moduleBase = reinterpret_cast<LPBYTE>(module);
    PIMAGE_DOS_HEADER dosHeader = reinterpret_cast<PIMAGE_DOS_HEADER>(moduleBase);
    PIMAGE_NT_HEADERS ntHeaders = reinterpret_cast<PIMAGE_NT_HEADERS>(moduleBase + dosHeader->e_lfanew);
    DWORD moduleSize = ntHeaders->OptionalHeader.SizeOfImage;

    void *address = Q_memmem(moduleBase, moduleSize, original, size);
    if (!address)
    {
        return false;
    }

    return WriteToProtectedMemory(address, replacement, size, false);
}

// FIXME: generalize and use for graffiti public key as well
static bool GetCodeSection(HMODULE module, uint8_t **pstart, uint8_t **pend)
{
    uint8_t *base = reinterpret_cast<uint8_t *>(module);

    PIMAGE_DOS_HEADER dosHeader = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    PIMAGE_NT_HEADERS ntHeaders = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dosHeader->e_lfanew);

    PIMAGE_SECTION_HEADER sectionHeader = IMAGE_FIRST_SECTION(ntHeaders);

    for (WORD i = 0; i < ntHeaders->FileHeader.NumberOfSections; i++)
    {
        if (sectionHeader[i].Characteristics & IMAGE_SCN_CNT_CODE)
        {
            DWORD sectionStart = sectionHeader[i].VirtualAddress;
            DWORD sectionSize = sectionHeader[i].Misc.VirtualSize;
            *pstart = base + sectionStart;
            *pend = *pstart + sectionSize;
            return true;
        }
    }

    return false;
}

static uint8_t *FindUint32FromCode(uint8_t *start, uint8_t *end, uint32_t value)
{
    void *result = Q_memmem(start, end - start, &value, sizeof(value));
    return static_cast<uint8_t *>(result);
}

// the server browser filters out servers with appid < 200 or > 900 unless it's garry's mod,
// so replace gmod appid (4000) with the requested one
bool UpdateServerBrowserAppId(uint32_t appId)
{
    HMODULE module = GetModuleHandleA("serverbrowser.dll");
    if (!module)
    {
        // shouldn't happen
        return false;
    }

    uint8_t *codeStart, *codeEnd;
    if (!GetCodeSection(module, &codeStart, &codeEnd))
    {
        // shouldn't happen
        return false;
    }

    // FIXME: what would be an actually suitable delta? 64 is an overkill
    constexpr size_t MaxDelta = 64;
    uint8_t *searchStart = codeStart;

    while (searchStart < codeEnd)
    {
        // look for gmod first
        uint8_t *ptr4000 = FindUint32FromCode(searchStart, codeEnd, 4000);
        if (!ptr4000)
        {
            break;
        }

        // look up min and max addresses for 200 and 900
        // this is effectively always an overkill, but we want to make sure
        uint8_t *rangeStart = (ptr4000 >= codeStart + MaxDelta) ? (ptr4000 - MaxDelta) : codeStart;
        uint8_t *rangeEnd = (ptr4000 + MaxDelta <= codeEnd) ? (ptr4000 + MaxDelta) : codeEnd;

        // might compile to 199 or 901, so check all 4 and patch if 2 are found (bruh)
        bool foundLow = FindUint32FromCode(rangeStart, rangeEnd, 200);
        if (!foundLow)
        {
            foundLow = FindUint32FromCode(rangeStart, rangeEnd, 199);
        }

        bool foundHigh = FindUint32FromCode(rangeStart, rangeEnd, 900);
        if (!foundHigh)
        {
            foundHigh = FindUint32FromCode(rangeStart, rangeEnd, 901);
        }

        if (foundLow && foundHigh)
        {
            return WriteToProtectedMemory(ptr4000, &appId, sizeof(uint32_t), true);
        }

        searchStart = ptr4000 + 1;
    }

    return false;
}

// Resolve a platform-agnostic module name ("panorama") to the loaded module.
// The game loads most of these lazily, so a null result is expected before the
// module is first used and is not an error by itself.
static HMODULE GetLoadedModule(std::string_view moduleName)
{
    std::string name(moduleName);
    name.append(".dll");
    return GetModuleHandleA(name.c_str());
}

bool GetModuleCodeSection(std::string_view moduleName, uint8_t **start, uint8_t **end)
{
    HMODULE module = GetLoadedModule(moduleName);
    if (!module)
    {
        return false;
    }

    return GetCodeSection(module, start, end);
}

bool GetModuleCodeSectionFromAddress(void *address, uint8_t **start, uint8_t **end)
{
    if (!address || !start || !end)
    {
        return false;
    }

    HMODULE module = nullptr;
    constexpr DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
        | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    if (!GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(address), &module))
    {
        return false;
    }

    return GetCodeSection(module, start, end);
}

int GetModuleBitness(std::string_view moduleName)
{
    HMODULE module = GetLoadedModule(moduleName);
    if (!module)
    {
        return 0;
    }

    uint8_t *base = reinterpret_cast<uint8_t *>(module);
    PIMAGE_DOS_HEADER dosHeader = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    PIMAGE_NT_HEADERS ntHeaders = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dosHeader->e_lfanew);

    switch (ntHeaders->FileHeader.Machine)
    {
    case IMAGE_FILE_MACHINE_I386:
        return 32;
    case IMAGE_FILE_MACHINE_AMD64:
        return 64;
    default:
        return 0;
    }
}

bool GetModuleReadableRanges(std::string_view moduleName, std::vector<std::pair<uint8_t *, uint8_t *>> &ranges)
{
    HMODULE module = GetLoadedModule(moduleName);
    if (!module)
    {
        return false;
    }

    uint8_t *base = reinterpret_cast<uint8_t *>(module);
    PIMAGE_DOS_HEADER dosHeader = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    PIMAGE_NT_HEADERS ntHeaders = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dosHeader->e_lfanew);
    PIMAGE_SECTION_HEADER sectionHeader = IMAGE_FIRST_SECTION(ntHeaders);

    // The headers are mapped and readable, so they form the first interval.
    ranges.emplace_back(base, base + ntHeaders->OptionalHeader.SizeOfHeaders);

    for (WORD i = 0; i < ntHeaders->FileHeader.NumberOfSections; i++)
    {
        const IMAGE_SECTION_HEADER &section = sectionHeader[i];

        // Section alignment leaves padding between sections, and that padding is
        // not part of any section, so only the sections themselves are reported.
        DWORD span = section.Misc.VirtualSize;
        if (span == 0)
        {
            span = section.SizeOfRawData;
        }

        if (span == 0)
        {
            continue;
        }

        uint8_t *sectionStart = base + section.VirtualAddress;
        ranges.emplace_back(sectionStart, sectionStart + span);
    }

    return !ranges.empty();
}

void RestoreMouseCursor()
{
    // not needed on windows
}

} // namespace Platform
