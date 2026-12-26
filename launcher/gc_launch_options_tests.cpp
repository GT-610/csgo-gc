#include "gc_launch_options.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{

int failures = 0;

void Check(bool condition, const char *message)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

void WriteConfig(const char *path, const char *contents)
{
    FILE *file = std::fopen(path, "wb");
    Check(file != nullptr, "create config file");
    if (file)
    {
        std::fwrite(contents, 1, std::strlen(contents), file);
        std::fclose(file);
    }
}

void TestWindowsFlags()
{
    std::string command = "/gc -insecure +map \"de_dust2\" /nogc +connect 1.2.3.4";
    const GCLaunch::Options options = GCLaunch::ParseWindowsCommandLine(command);
    Check(options.gcOverride == 0, "last flag wins");
    Check(command == "-insecure +map \"de_dust2\" +connect 1.2.3.4", "flags removed, quoted arg preserved");

    command = "  --GC  +game_type 0  ";
    const GCLaunch::Options gc = GCLaunch::ParseWindowsCommandLine(command);
    Check(gc.gcOverride == 1, "case-insensitive --gc");
    Check(command == "+game_type 0", "leading whitespace trimmed with flag");
}

void TestUnixFlags()
{
    char arg0[] = "csgo";
    char arg1[] = "-insecure";
    char arg2[] = "/nogc";
    char arg3[] = "+map";
    char arg4[] = "de_dust2";
    char arg5[] = "--gc";
    char *argv[] = { arg0, arg1, arg2, arg3, arg4, arg5 };

    std::vector<std::string> filtered;
    const GCLaunch::Options options = GCLaunch::ParseArguments(6, argv, filtered);
    Check(options.gcOverride == 1, "unix last flag wins");
    Check(filtered.size() == 4, "unix flag count");
    Check(filtered[0] == "csgo" && filtered[1] == "-insecure"
        && filtered[2] == "+map" && filtered[3] == "de_dust2", "unix args preserved");
}

void TestConfigDefault()
{
    constexpr const char *path = "launch_test_config.txt";
    std::remove(path);
    Check(GCLaunch::ReadEnableCsgoGcDefault(path) == 1, "missing config defaults to gc enabled");

    WriteConfig(path, "// \"enable_csgo_gc\" \"0\"\n\"ranks\" { \"enable_csgo_gc\" \"0\" }\n"
                      "\"enable_csgo_gc\" \"0\"\n");
    Check(GCLaunch::ReadEnableCsgoGcDefault(path) == 0, "top-level key read, comments and nested keys ignored");

    WriteConfig(path, "\"enable_csgo_gc\" \"1\"\n");
    Check(GCLaunch::ReadEnableCsgoGcDefault(path) == 1, "explicitly enabled");

    WriteConfig(path, "\"enable_csgo_gc\" \"yes\"\n");
    Check(GCLaunch::ReadEnableCsgoGcDefault(path) == 1, "invalid value falls back to enabled");

    char arg0[] = "csgo";
    char arg1[] = "/gc";
    char *argvOff[] = { arg0, arg1 };
    Check(GCLaunch::ShouldLoadGc(2, argvOff, path), "/gc overrides disabled config");

    char arg2[] = "/nogc";
    char *argvOn[] = { arg0, arg2 };
    Check(!GCLaunch::ShouldLoadGc(2, argvOn, path), "/nogc overrides enabled config");

    WriteConfig(path, "\"enable_csgo_gc\" \"0\"\n");
    Check(!GCLaunch::ShouldLoadGc(std::string{ "+map de_dust2" }, path), "windows no-flag respects config");

    std::remove(path);
}

} // namespace

int main()
{
    TestWindowsFlags();
    TestUnixFlags();
    TestConfigDefault();
    return failures ? 1 : 0;
}
