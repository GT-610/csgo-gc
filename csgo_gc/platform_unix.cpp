#include "stdafx.h"
#include "platform.h"
#include "config.h" // yuck
#include <dlfcn.h>
#include <unistd.h>
#include <stdio.h>
#include <stdarg.h>
#include <cstring>
#include <sys/mman.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <CoreFoundation/CoreFoundation.h>
#include <libkern/OSCacheControl.h>
#else
#include <link.h>
#endif

namespace Platform
{

using ConColorMsg_t = void (*)(const uint8_t *, const char *, ...);
static ConColorMsg_t s_ConColorMsg;

void Initialize()
{
    // remove the old log file
    unlink("gc_log.txt");

#if defined(__APPLE__)
    void *tier0 = dlopen("libtier0.dylib", RTLD_LAZY);
#else
    // try client first
    void *tier0 = dlopen("libtier0_client.so", RTLD_LAZY);
    if (!tier0)
    {
        // try dedicated
        tier0 = dlopen("libtier0.so", RTLD_LAZY);
    }
#endif

    if (tier0)
    {
        s_ConColorMsg = (ConColorMsg_t)dlsym(tier0, "_Z11ConColorMsgRK5ColorPKcz");
        dlclose(tier0);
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
    char message[4096];

    va_start(ap, format);
    vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);

    fprintf(stderr, "csgo_gc: %s\n", message);

#if defined(__APPLE__)
    CFStringRef messageString = CFStringCreateWithCString(kCFAllocatorDefault, message, kCFStringEncodingUTF8);

    CFOptionFlags responseFlags;

    CFUserNotificationDisplayAlert(0, // timeout
        kCFUserNotificationStopAlertLevel, // docs: "The notification is very serious."
        nullptr, // iconURL
        nullptr, // soundURL
        nullptr, // localizationURL
        CFSTR("csgo_gc"), // alertHeader
        messageString, // alertMessage
        nullptr, // defaultButtonTitle
        nullptr, // alternateButtonTitle
        nullptr, // otherButtonTitle
        &responseFlags); // not used but idk if it can be null

    CFRelease(messageString);
#else
    // display a message box if we can
    // i don't want to link to sdl2 directly nor do i want it as a build dependency
    void *libSDL2 = dlopen("libSDL2.so", RTLD_LAZY);
    if (libSDL2)
    {
        using SDL_ShowSimpleMessageBox_t = int (*)(unsigned, const char *, const char *, void *);
        SDL_ShowSimpleMessageBox_t fuction = reinterpret_cast<SDL_ShowSimpleMessageBox_t>(dlsym(libSDL2, "SDL_ShowSimpleMessageBox"));
        if (fuction)
        {
            fuction(0, "csgo_gc", message, nullptr);
        }

        dlclose(libSDL2);
    }
#endif

    exit(1);
}

struct ModuleInfo
{
    std::string fullPath;
    void *baseAddress;
    size_t size;
};

#if defined(__APPLE__)
static size_t ImageSize64(mach_header_64 *header)
{
    size_t size = sizeof(*header) + header->sizeofcmds;

    load_command *loadCommand = (load_command *)(header + 1);

    for (uint32_t i = 0; i < header->ncmds; i++)
    {
        if (loadCommand->cmd == LC_SEGMENT_64)
        {
            size += ((segment_command_64 *)loadCommand)->vmsize;
        }

        loadCommand = (load_command *)((uint8_t *)loadCommand + loadCommand->cmdsize);
    }

    return size;
}

static bool GetModuleInfo(std::string_view moduleName, ModuleInfo &info)
{
    std::string search;
    search.assign("/"); // so that client won't return results for steamclient for example
    search.append(moduleName);

    uint32_t imageCount = _dyld_image_count();

    for (uint32_t i = 0; i < imageCount; i++)
    {
        const char *fullName = _dyld_get_image_name(i);
        if (fullName && strstr(fullName, search.c_str()))
        {
            // assume 64 bit, don't even check
            mach_header_64 *header = (mach_header_64 *)_dyld_get_image_header(i);
            if (!header)
            {
                assert(false);
                return false;
            }

            info.fullPath = fullName;
            info.baseAddress = header;
            info.size = ImageSize64(header);
            return true;
        }
    }

    return false;
}
#else
static bool GetModuleInfo(std::string_view moduleName, ModuleInfo &info)
{
    // abuse the fullPath field for searching
    info.fullPath.assign("/"); // so that client won't return results for steamclient for example
    info.fullPath.append(moduleName);

    auto callback = [](dl_phdr_info *info, size_t, void *data)
    {
        ModuleInfo *moduleInfo = static_cast<ModuleInfo *>(data);

        if (strstr(info->dlpi_name, moduleInfo->fullPath.c_str()))
        {
            moduleInfo->fullPath.assign(info->dlpi_name);
            moduleInfo->baseAddress = reinterpret_cast<void *>(info->dlpi_addr + info->dlpi_phdr[0].p_vaddr);
            moduleInfo->size = info->dlpi_phdr[0].p_memsz;
            return 1;
        }

        return 0;
    };

    return dl_iterate_phdr(callback, &info) ? true : false;
}
#endif

bool SteamClientPath(void *buffer, size_t bufferSize)
{
    ModuleInfo moduleInfo;
#if defined(__APPLE__)
    if (!GetModuleInfo("steamclient.dylib", moduleInfo))
#else
    if (!GetModuleInfo("steamclient.so", moduleInfo))
#endif
    {
        return false;
    }

    if (moduleInfo.fullPath.size() >= bufferSize)
    {
        return false;
    }

    memcpy(buffer, moduleInfo.fullPath.data(), moduleInfo.fullPath.size() + 1);
    return true;
}

void *LoadDynamicLibrary(const void *pathBuffer)
{
    return dlopen(reinterpret_cast<const char *>(pathBuffer), RTLD_NOW);
}

void *GetSymbol(void *handle, const char *symbol)
{
    return dlsym(handle, symbol);
}

void *ModuleFactory(std::string_view moduleName)
{
    ModuleInfo moduleInfo;

#if defined(__APPLE__)
    std::string primaryName;
    primaryName.assign(moduleName);
    primaryName.append(".dylib");
    if (!GetModuleInfo(primaryName, moduleInfo))
    {
        return nullptr;
    }
#else
    std::string primaryName;
    primaryName.assign(moduleName);
    primaryName.append("_client.so");

    if (!GetModuleInfo(primaryName, moduleInfo))
    {
        primaryName.assign(moduleName);
        primaryName.append(".so");
        if (!GetModuleInfo(primaryName, moduleInfo))
        {
            return nullptr;
        }
    }
#endif

    void *module = dlopen(moduleInfo.fullPath.c_str(), RTLD_NOW);
    if (!module)
    {
        return nullptr;
    }

    return dlsym(module, "CreateInterface");
}

void SetEnvVar(const char *name, const char *value)
{
    setenv(name, value, 1);
}

bool WriteToProtectedMemory(void *address, const void *data, size_t size, bool needsExecute)
{
    size_t pageSize = sysconf(_SC_PAGESIZE);
    void *alignedAddress = (void *)((size_t)address & ~(pageSize - 1));
    size_t alignedSize = ((size_t)address + size) - (size_t)alignedAddress;

    assert(alignedAddress <= address);
    assert(alignedSize >= size);

    int newFlags = PROT_READ | PROT_WRITE;
    if (needsExecute)
    {
        newFlags |= PROT_EXEC;
    }

    if (mprotect(alignedAddress, alignedSize, newFlags) != 0)
    {
        return false;
    }

    memcpy(address, data, size);

    // restore original protection (read-only for data, read+execute for code)
    int restoreFlags = PROT_READ;
    if (needsExecute)
    {
        restoreFlags |= PROT_EXEC;
    }
    bool restoreOk = mprotect(alignedAddress, alignedSize, restoreFlags) == 0;

    if (needsExecute)
    {
#if defined(__APPLE__)
        // macOS uses sys_icache_invalidate
        sys_icache_invalidate(alignedAddress, alignedSize);
#else
        __builtin___clear_cache((char *)alignedAddress, (char *)alignedAddress + alignedSize);
#endif
    }

    return restoreOk;
}

bool UpdateGraffitiKey(std::string_view moduleName, const void *original, const void *replacement, size_t size)
{
    std::string actualModuleName;

#if defined(__APPLE__)
    actualModuleName.assign(moduleName);
    actualModuleName.append(".dylib");

    ModuleInfo moduleInfo;
    if (!GetModuleInfo(actualModuleName, moduleInfo))
    {
        return false;
    }
#else
    // try client library first
    actualModuleName.assign(moduleName);
    actualModuleName.append("_client.so");

    ModuleInfo moduleInfo;
    if (!GetModuleInfo(actualModuleName, moduleInfo))
    {
        // try server library
        actualModuleName.assign(moduleName);
        actualModuleName.append(".so");

        if (!GetModuleInfo(actualModuleName, moduleInfo))
        {
            return false;
        }
    }
#endif

    void *address = memmem(moduleInfo.baseAddress, moduleInfo.size, original, size);
    if (!address)
    {
        return false;
    }

    return WriteToProtectedMemory(address, replacement, size, false);
}

// FIXME: generalize and use for graffiti public key as well
#if defined(__APPLE__)
static bool GetModuleCodeSection(mach_header_64 *header, intptr_t slide, uint8_t **pstart, uint8_t **pend)
{
    uint8_t *cmd = (uint8_t *)(header + 1);

    for (uint32_t i = 0; i < header->ncmds; i++)
    {
        load_command *lc = (load_command *)cmd;
        if (lc->cmd == LC_SEGMENT_64)
        {
            segment_command_64 *seg = (segment_command_64 *)lc;
            if (!strcmp(seg->segname, "__TEXT"))
            {
                section_64 *sect = (section_64 *)(seg + 1);
                for (uint32_t j = 0; j < seg->nsects; j++)
                {
                    if (!strcmp(sect[j].sectname, "__text"))
                    {
                        *pstart = reinterpret_cast<uint8_t *>(sect[j].addr + slide);
                        *pend = *pstart + sect[j].size;
                        return true;
                    }
                }
            }
        }

        cmd += lc->cmdsize;
    }

    return false;
}

static bool GetCodeSection(const char *name, uint8_t **pstart, uint8_t **pend)
{
    uint32_t imageCount = _dyld_image_count();

    for (uint32_t i = 0; i < imageCount; i++)
    {
        const char *fullName = _dyld_get_image_name(i);
        if (fullName && strstr(fullName, name))
        {
            // assume 64 bit, don't even check
            mach_header_64 *header = (mach_header_64 *)_dyld_get_image_header(i);
            intptr_t slide = _dyld_get_image_vmaddr_slide(i);
            return GetModuleCodeSection(header, slide, pstart, pend);
        }
    }

    return false;
}
#else
static bool GetCodeSection(const char *name, uint8_t **pstart, uint8_t **pend)
{
    struct SectionInfo
    {
        const char *searchName;
        uint8_t *start, *end;
    };

    SectionInfo info{};
    info.searchName = name;

    auto callback = [](dl_phdr_info *info, size_t, void *data)
    {
        SectionInfo *sectionInfo = static_cast<SectionInfo *>(data);

        if (strstr(info->dlpi_name, sectionInfo->searchName))
        {
            for (int i = 0; i < info->dlpi_phnum; i++)
            {
                if (info->dlpi_phdr[i].p_type == PT_LOAD && (info->dlpi_phdr[i].p_flags & PF_X))
                {
                    sectionInfo->start = reinterpret_cast<uint8_t *>(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
                    sectionInfo->end = sectionInfo->start + info->dlpi_phdr[i].p_memsz;
                    return 1;
                }
            }
        }

        return 0;
    };

    if (dl_iterate_phdr(callback, &info))
    {
        *pstart = info.start;
        *pend = info.end;
        return true;
    }

    return false;
}
#endif

bool GetModuleCodeSectionFromAddress(void *address, uint8_t **start, uint8_t **end)
{
    if (!address || !start || !end)
    {
        return false;
    }

#if defined(__APPLE__)
    Dl_info symbolInfo{};
    if (!dladdr(address, &symbolInfo) || !symbolInfo.dli_fbase)
    {
        return false;
    }

    for (uint32_t i = 0; i < _dyld_image_count(); ++i)
    {
        const mach_header *imageHeader = _dyld_get_image_header(i);
        if (reinterpret_cast<const void *>(imageHeader) != symbolInfo.dli_fbase)
        {
            continue;
        }

        auto *header = reinterpret_cast<mach_header_64 *>(const_cast<mach_header *>(imageHeader));
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        return GetModuleCodeSection(header, slide, start, end);
    }

    return false;
#else
    struct AddressSection
    {
        uintptr_t address;
        uint8_t *start;
        uint8_t *end;
    } section{ reinterpret_cast<uintptr_t>(address), nullptr, nullptr };

    auto callback = [](dl_phdr_info *image, size_t, void *data)
    {
        auto *result = static_cast<AddressSection *>(data);
        for (int i = 0; i < image->dlpi_phnum; ++i)
        {
            const ElfW(Phdr) &header = image->dlpi_phdr[i];
            if (header.p_type != PT_LOAD || !(header.p_flags & PF_X))
            {
                continue;
            }

            uintptr_t segmentStart = static_cast<uintptr_t>(image->dlpi_addr + header.p_vaddr);
            uintptr_t segmentEnd = segmentStart + header.p_memsz;
            if (result->address >= segmentStart && result->address < segmentEnd)
            {
                result->start = reinterpret_cast<uint8_t *>(segmentStart);
                result->end = reinterpret_cast<uint8_t *>(segmentEnd);
                return 1;
            }
        }

        return 0;
    };

    if (!dl_iterate_phdr(callback, &section) || !section.start || !section.end)
    {
        return false;
    }

    *start = section.start;
    *end = section.end;
    return true;
#endif
}

static uint8_t *FindUint32FromCode(uint8_t *start, uint8_t *end, uint32_t value)
{
    void *result = memmem(start, end - start, &value, sizeof(value));
    return static_cast<uint8_t *>(result);
}

// the server browser filters out servers with appid < 200 or > 900 unless it's garry's mod,
// so replace gmod appid (4000) with the requested one
bool UpdateServerBrowserAppId(uint32_t appId)
{
    uint8_t *codeStart, *codeEnd;

#if defined(__APPLE__)
    bool success = GetCodeSection("serverbrowser.dylib", &codeStart, &codeEnd);
#else
    bool success = GetCodeSection("serverbrowser_client.so", &codeStart, &codeEnd);
    if (!success)
    {
        success = GetCodeSection("serverbrowser.so", &codeStart, &codeEnd);
    }
#endif

    if (!success)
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

// The game names these modules per platform: panorama.dll on Windows,
// panorama_client.so on Linux and panorama.dylib on macOS.
static bool ResolveModuleNames(std::string_view moduleName, std::vector<std::string> &names)
{
    names.clear();

#if defined(__APPLE__)
    std::string dylib(moduleName);
    dylib.append(".dylib");
    names.push_back(std::move(dylib));
#else
    // client modules carry a _client suffix, server and tool modules do not
    std::string client(moduleName);
    client.append("_client.so");
    names.push_back(std::move(client));

    std::string plain(moduleName);
    plain.append(".so");
    names.push_back(std::move(plain));
#endif

    return !names.empty();
}

bool GetModuleCodeSection(std::string_view moduleName, uint8_t **start, uint8_t **end)
{
    std::vector<std::string> names;
    if (!ResolveModuleNames(moduleName, names))
    {
        return false;
    }

    for (const std::string &name : names)
    {
        if (GetCodeSection(name.c_str(), start, end))
        {
            return true;
        }
    }

    return false;
}

bool GetModuleReadableRanges(std::string_view moduleName, std::vector<std::pair<uint8_t *, uint8_t *>> &ranges)
{
    std::vector<std::string> names;
    if (!ResolveModuleNames(moduleName, names))
    {
        return false;
    }

    std::string needle;

    for (const std::string &name : names)
    {
        needle.assign("/");
        needle.append(name);

#if defined(__APPLE__)
        const uint32_t imageCount = _dyld_image_count();
        for (uint32_t i = 0; i < imageCount; i++)
        {
            const char *fullName = _dyld_get_image_name(i);
            if (!fullName || !strstr(fullName, needle.c_str()))
            {
                continue;
            }

            mach_header_64 *header = reinterpret_cast<mach_header_64 *>(
                const_cast<mach_header *>(_dyld_get_image_header(i)));
            if (!header || header->magic != MH_MAGIC_64)
            {
                return false;
            }

            const intptr_t slide = _dyld_get_image_vmaddr_slide(i);
            load_command *loadCommand = reinterpret_cast<load_command *>(header + 1);

            for (uint32_t c = 0; c < header->ncmds; c++)
            {
                if (loadCommand->cmd == LC_SEGMENT_64)
                {
                    const segment_command_64 *segment = reinterpret_cast<const segment_command_64 *>(loadCommand);

                    if (segment->vmsize != 0 && strcmp(segment->segname, SEG_PAGEZERO) != 0)
                    {
                        uint8_t *low = reinterpret_cast<uint8_t *>(segment->vmaddr + slide);
                        ranges.emplace_back(low, low + segment->vmsize);
                    }
                }

                loadCommand = reinterpret_cast<load_command *>(
                    reinterpret_cast<uint8_t *>(loadCommand) + loadCommand->cmdsize);
            }

            return !ranges.empty();
        }
#else
        struct Collector
        {
            const char *needle;
            std::vector<std::pair<uint8_t *, uint8_t *>> *ranges;
            bool found;
        };

        Collector collector{};
        collector.needle = needle.c_str();
        collector.ranges = &ranges;

        auto callback = [](dl_phdr_info *info, size_t, void *data)
        {
            Collector *out = static_cast<Collector *>(data);

            if (!strstr(info->dlpi_name, out->needle))
            {
                return 0;
            }

            for (int i = 0; i < info->dlpi_phnum; i++)
            {
                const ElfW(Phdr) &phdr = info->dlpi_phdr[i];

                // Only loaded segments are mapped; the padding between two PT_LOAD
                // entries is a real hole, and scanning it would fault.
                if (phdr.p_type != PT_LOAD || phdr.p_memsz == 0)
                {
                    continue;
                }

                uint8_t *low = reinterpret_cast<uint8_t *>(info->dlpi_addr + phdr.p_vaddr);
                out->ranges->emplace_back(low, low + phdr.p_memsz);
            }

            out->found = true;
            return 1;
        };

        if (dl_iterate_phdr(callback, &collector) && collector.found && !ranges.empty())
        {
            return true;
        }

        ranges.clear();
#endif
    }

    return false;
}

int GetModuleBitness(std::string_view moduleName)
{
    std::vector<std::string> names;
    if (!ResolveModuleNames(moduleName, names))
    {
        return 0;
    }

    std::string needle;
    needle.assign("/");

    for (const std::string &name : names)
    {
        needle.assign("/");
        needle.append(name);

#if defined(__APPLE__)
        const uint32_t imageCount = _dyld_image_count();
        for (uint32_t i = 0; i < imageCount; i++)
        {
            const char *fullName = _dyld_get_image_name(i);
            if (!fullName || !strstr(fullName, needle.c_str()))
            {
                continue;
            }

            const mach_header *header = _dyld_get_image_header(i);
            if (!header)
            {
                return 0;
            }

            // The magic distinguishes the two Mach-O widths on 32-bit hosts too, so
            // read it rather than trusting the host's pointer size.
            switch (header->magic)
            {
            case MH_MAGIC:
            case MH_CIGAM:
                return 32;
            case MH_MAGIC_64:
            case MH_CIGAM_64:
                return 64;
            default:
                return 0;
            }
        }
#else
        struct Bit { const char *needle; int bits; };

        Bit out{};
        out.needle = needle.c_str();

        auto callback = [](dl_phdr_info *info, size_t, void *data)
        {
            Bit *bit = static_cast<Bit *>(data);

            if (!strstr(info->dlpi_name, bit->needle))
            {
                return 0;
            }

            // ELF class lives in the header, which is mapped at the module base.
            const ElfW(Ehdr) *header = reinterpret_cast<const ElfW(Ehdr) *>(info->dlpi_addr);

            if (header->e_ident[EI_CLASS] == ELFCLASS32)
            {
                bit->bits = 32;
            }
            else if (header->e_ident[EI_CLASS] == ELFCLASS64)
            {
                bit->bits = 64;
            }

            return 1;
        };

        if (dl_iterate_phdr(callback, &out) && out.bits != 0)
        {
            return out.bits;
        }
#endif
    }

    return 0;
}

// Binds to the SDL2 the game already loaded (RTLD_NOLOAD) so we never pull in a
// second copy of the library, which would have its own, unrelated window state.
static void *FindLoadedSDL2()
{
#if defined(__APPLE__)
    static const char *const names[] = { "libSDL2-2.0.0.dylib", "libSDL2.dylib", "@rpath/libSDL2-2.0.0.dylib" };
#else
    static const char *const names[] = { "libSDL2-2.0.so.0", "libSDL2.so" };
#endif

    for (const char *name : names)
    {
        void *handle = dlopen(name, RTLD_LAZY | RTLD_NOLOAD);
        if (handle)
        {
            return handle;
        }
    }

    return nullptr;
}

void RestoreMouseCursor()
{
    using SDL_ShowCursor_t = int (*)(int);
    using SDL_SetRelativeMouseMode_t = int (*)(int);
    using SDL_GetKeyboardFocus_t = void *(*)();
    using SDL_SetWindowGrab_t = void (*)(void *, int);
    using SDL_GetWindowID_t = uint32_t (*)(void *);
    using SDL_PushEvent_t = int (*)(void *);

    void *sdl = FindLoadedSDL2();
    if (!sdl)
    {
        Print("RestoreMouseCursor: SDL2 is not loaded, nothing to do\n");
        return;
    }

    auto showCursor = reinterpret_cast<SDL_ShowCursor_t>(dlsym(sdl, "SDL_ShowCursor"));
    auto setRelativeMouseMode = reinterpret_cast<SDL_SetRelativeMouseMode_t>(dlsym(sdl, "SDL_SetRelativeMouseMode"));
    auto getKeyboardFocus = reinterpret_cast<SDL_GetKeyboardFocus_t>(dlsym(sdl, "SDL_GetKeyboardFocus"));
    auto setWindowGrab = reinterpret_cast<SDL_SetWindowGrab_t>(dlsym(sdl, "SDL_SetWindowGrab"));
    auto getWindowId = reinterpret_cast<SDL_GetWindowID_t>(dlsym(sdl, "SDL_GetWindowID"));
    auto pushEvent = reinterpret_cast<SDL_PushEvent_t>(dlsym(sdl, "SDL_PushEvent"));

    // SDL_ShowCursor(1) is "enable", and SDL_SetRelativeMouseMode(0) also restores
    // the cursor position/visibility that relative mode changed
    if (setRelativeMouseMode)
    {
        setRelativeMouseMode(0);
    }

    void *window = getKeyboardFocus ? getKeyboardFocus() : nullptr;
    if (window && setWindowGrab)
    {
        setWindowGrab(window, 0);
    }

    if (showCursor)
    {
        showCursor(1);
    }

    // Alt-tabbing away and back fixes the cursor completely (including its position),
    // because the game re-applies its own mouse state when it sees the focus change.
    // Queue the same two window events so it does that without the player having to.
    // These are only queued for the game's event loop; SDL's own focus is untouched.
    if (window && getWindowId && pushEvent)
    {
        // matches SDL_WindowEvent, padded out to the size of SDL_Event (56 bytes)
        struct alignas(8) WindowEvent
        {
            uint32_t type;
            uint32_t timestamp;
            uint32_t windowID;
            uint8_t event;
            uint8_t padding[3];
            int32_t data1;
            int32_t data2;
            uint8_t pad[32];
        };
        static_assert(sizeof(WindowEvent) == 56, "SDL_Event is 56 bytes");

        constexpr uint32_t SDL_WINDOWEVENT = 0x200;
        constexpr uint8_t SDL_WINDOWEVENT_FOCUS_GAINED = 12;
        constexpr uint8_t SDL_WINDOWEVENT_FOCUS_LOST = 13;

        const uint32_t windowId = getWindowId(window);
        const uint8_t eventTypes[] = { SDL_WINDOWEVENT_FOCUS_LOST, SDL_WINDOWEVENT_FOCUS_GAINED };
        for (uint8_t eventType : eventTypes)
        {
            WindowEvent event{};
            event.type = SDL_WINDOWEVENT;
            event.windowID = windowId;
            event.event = eventType;
            pushEvent(&event);
        }
    }

    Print("Restored mouse cursor after store purchase\n");
    dlclose(sdl);
}

} // namespace Platform
