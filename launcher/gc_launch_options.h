#pragma once

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Minimal launcher-side option parsing. This must stay independent of csgo_gc
// because the launcher decides whether to load csgo_gc.dll at all.
namespace GCLaunch
{

struct Options
{
    // -1 = not specified on the command line, 0 = /nogc, 1 = /gc
    int gcOverride{ -1 };
};

inline std::string Lower(std::string_view text)
{
    std::string result{ text };
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch)
    {
        return static_cast<char>(std::tolower(ch));
    });
    return result;
}

inline bool IsGcFlag(std::string_view token, int &gcOverride)
{
    if (token.starts_with("--"))
    {
        token.remove_prefix(2);
    }
    else if (token.starts_with('/') || token.starts_with('-'))
    {
        token.remove_prefix(1);
    }
    else
    {
        return false;
    }

    const std::string lower = Lower(token);
    if (lower == "gc")
    {
        gcOverride = 1;
        return true;
    }
    if (lower == "nogc")
    {
        gcOverride = 0;
        return true;
    }
    return false;
}

// Removes recognized flags from a Windows command line (which does not include
// the executable name) and preserves the remaining tokens in order.
inline Options ParseWindowsCommandLine(std::string &commandLine)
{
    struct Token
    {
        std::string leading;
        std::string text;
    };

    Options options;
    std::vector<Token> tokens;
    size_t i = 0;
    while (i < commandLine.size())
    {
        std::string leading;
        while (i < commandLine.size() && (commandLine[i] == ' ' || commandLine[i] == '\t'))
        {
            leading.push_back(commandLine[i++]);
        }
        if (i >= commandLine.size())
        {
            break;
        }

        std::string text;
        bool inQuotes = false;
        while (i < commandLine.size())
        {
            const char ch = commandLine[i];
            if (!inQuotes && (ch == ' ' || ch == '\t'))
            {
                break;
            }
            if (ch == '"')
            {
                inQuotes = !inQuotes;
                ++i;
                continue;
            }
            text.push_back(ch);
            ++i;
        }

        int overrideValue = -1;
        if (IsGcFlag(text, overrideValue))
        {
            options.gcOverride = overrideValue;
            continue;
        }

        tokens.push_back({ std::move(leading), std::move(text) });
    }

    std::string result;
    for (const Token &token : tokens)
    {
        result.append(token.leading);
        if (token.text.find_first_of(" \t") != std::string::npos)
        {
            result.push_back('"');
            result.append(token.text);
            result.push_back('"');
        }
        else
        {
            result.append(token.text);
        }
    }
    commandLine = std::move(result);
    return options;
}

// Removes recognized flags from argv, keeping argv[0] untouched.
inline Options ParseArguments(int argc, char **argv, std::vector<std::string> &filtered)
{
    Options options;
    filtered.clear();
    if (argc > 0 && argv && argv[0])
    {
        filtered.emplace_back(argv[0]);
    }
    for (int i = 1; i < argc; i++)
    {
        int overrideValue = -1;
        if (argv[i] && IsGcFlag(argv[i], overrideValue))
        {
            options.gcOverride = overrideValue;
            continue;
        }
        filtered.emplace_back(argv[i] ? argv[i] : "");
    }
    return options;
}

// Reads the top-level "enable_csgo_gc" key from csgo_gc/config.txt.
// Returns 1 when the file or key is missing, preserving existing behavior.
inline int ReadEnableCsgoGcDefault(const char *path)
{
    FILE *file = std::fopen(path, "rb");
    if (!file)
    {
        return 1;
    }

    constexpr size_t MaxConfigSize = 1024 * 1024;
    std::string data;
    char chunk[4096];
    while (size_t read = std::fread(chunk, 1, sizeof(chunk), file))
    {
        if (data.size() + read > MaxConfigSize)
        {
            std::fclose(file);
            return 1;
        }
        data.append(chunk, read);
    }
    std::fclose(file);

    // Strip // comments outside of quoted strings.
    std::string stripped;
    stripped.reserve(data.size());
    bool inQuotes = false;
    for (size_t i = 0; i < data.size(); i++)
    {
        const char ch = data[i];
        if (ch == '"')
        {
            inQuotes = !inQuotes;
            stripped.push_back(ch);
        }
        else if (!inQuotes && ch == '/' && i + 1 < data.size() && data[i + 1] == '/')
        {
            while (i < data.size() && data[i] != '\n')
            {
                ++i;
            }
            if (i < data.size())
            {
                stripped.push_back('\n');
            }
        }
        else
        {
            stripped.push_back(ch);
        }
    }

    struct Token
    {
        std::string text;
        bool isBrace;
    };
    std::vector<Token> tokens;
    for (size_t i = 0; i < stripped.size();)
    {
        const char ch = stripped[i];
        if (ch == '{' || ch == '}')
        {
            tokens.push_back({ std::string{ ch }, true });
            ++i;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
        {
            ++i;
            continue;
        }
        std::string text;
        if (ch == '"')
        {
            ++i;
            while (i < stripped.size() && stripped[i] != '"')
            {
                text.push_back(stripped[i++]);
            }
            if (i < stripped.size())
            {
                ++i;
            }
        }
        else
        {
            while (i < stripped.size() && !std::isspace(static_cast<unsigned char>(stripped[i]))
                && stripped[i] != '{' && stripped[i] != '}' && stripped[i] != '"')
            {
                text.push_back(stripped[i++]);
            }
        }
        tokens.push_back({ std::move(text), false });
    }

    int depth = 0;
    for (size_t i = 0; i + 1 < tokens.size(); i++)
    {
        if (tokens[i].isBrace)
        {
            depth += tokens[i].text[0] == '{' ? 1 : -1;
            continue;
        }
        if (depth == 0 && Lower(tokens[i].text) == "enable_csgo_gc" && !tokens[i + 1].isBrace)
        {
            int value = 1;
            const std::string &next = tokens[i + 1].text;
            auto result = std::from_chars(next.data(), next.data() + next.size(), value);
            if (result.ec == std::errc{} && result.ptr == next.data() + next.size()
                && (value == 0 || value == 1))
            {
                return value;
            }
            return 1;
        }
    }

    return 1;
}

inline bool ShouldLoadGc(int argc, char **argv, const char *configPath = "csgo_gc/config.txt")
{
    std::vector<std::string> filtered;
    const Options options = ParseArguments(argc, argv, filtered);
    if (options.gcOverride >= 0)
    {
        return options.gcOverride != 0;
    }
    return ReadEnableCsgoGcDefault(configPath) != 0;
}

inline bool ShouldLoadGc(const std::string &commandLine, const char *configPath = "csgo_gc/config.txt")
{
    std::string filtered = commandLine;
    const Options options = ParseWindowsCommandLine(filtered);
    if (options.gcOverride >= 0)
    {
        return options.gcOverride != 0;
    }
    return ReadEnableCsgoGcDefault(configPath) != 0;
}

} // namespace GCLaunch
