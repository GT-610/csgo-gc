#include <windows.h>
#include <cstdio>

// Exercise the same loader steps as both launchers, without starting Steam
// or calling InstallGC. This can also run standalone on a Windows 7 host.
int wmain(int argc, wchar_t **argv)
{
    if (argc != 2)
    {
        std::fprintf(stderr, "Expected an absolute path to csgo_gc.dll\n");
        return 1;
    }

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    HMODULE module = LoadLibraryExW(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module)
    {
        std::fprintf(stderr, "LoadLibraryExW failed (Win32 %lu)\n", GetLastError());
        return 1;
    }

    bool found = GetProcAddress(module, "InstallGC") != nullptr;
    if (!found)
    {
        std::fprintf(stderr, "Missing InstallGC (Win32 %lu)\n", GetLastError());
    }
    FreeLibrary(module);
    return found ? 0 : 1;
}
