#include "stdafx.h"
#include "keyvalue.h"
#include <cstdio>

namespace Platform
{

void Print(const char *, ...)
{
}

}

namespace
{

constexpr const char *MissingPath = "keyvalue_test_missing.txt";
constexpr const char *EmptyPath = "keyvalue_test_empty.txt";
constexpr const char *MalformedPath = "keyvalue_test_malformed.txt";
constexpr const char *BomPath = "keyvalue_test_bom.txt";
constexpr const char *OutputPath = "keyvalue_test_output.txt";

void RemoveTestFiles()
{
    remove(MissingPath);
    remove(EmptyPath);
    remove(MalformedPath);
    remove(BomPath);
    remove(OutputPath);
    remove("keyvalue_test_output.txt.tmp");
}

bool WriteBytes(const char *path, std::string_view data)
{
    FILE *f = fopen(path, "wb");
    if (!f)
    {
        return false;
    }

    bool success = fwrite(data.data(), 1, data.size(), f) == data.size();
    success &= fclose(f) == 0;
    return success;
}

bool DetailedFileResultsAreReported()
{
    KeyValue key{ "test" };
    if (key.ParseFromFileDetailed(MissingPath) != KeyValueFileResult::NotFound
        || key.ParseFromFileDetailed(".") != KeyValueFileResult::ReadError)
    {
        return false;
    }

    if (!WriteBytes(EmptyPath, {})
        || key.ParseFromFileDetailed(EmptyPath) != KeyValueFileResult::Empty)
    {
        return false;
    }

    key.AddNumber("preserved", 7);
    if (!WriteBytes(MalformedPath, "\"items\"\n{\n\"value\" \"42\"\n")
        || key.ParseFromFileDetailed(MalformedPath) != KeyValueFileResult::InvalidFormat
        || key.GetNumber<int>("preserved") != 7
        || key.GetSubkey("items"))
    {
        return false;
    }

    return true;
}

bool RawFileReadsPreserveBytes()
{
    constexpr std::string_view Bytes{ "A\0\r\nB", 5 };
    return WriteBytes(OutputPath, Bytes) && LoadFile(OutputPath) == Bytes
        && LoadFile(MissingPath).empty() && LoadFile(".").empty();
}

bool Utf8BomIsAccepted()
{
    constexpr std::string_view Contents{ "\xef\xbb\xbf\"value\" \"42\"\n" };
    if (!WriteBytes(BomPath, Contents))
    {
        return false;
    }

    KeyValue key{ "test" };
    key.AddNumber("old", 1);
    return key.ParseFromFileDetailed(BomPath) == KeyValueFileResult::Success
        && key.GetNumber<int>("value") == 42
        && !key.GetSubkey("old");
}

bool ExistingFileIsAtomicallyReplaced()
{
    if (!WriteBytes(OutputPath, "old contents"))
    {
        return false;
    }

    KeyValue output{ "test" };
    output.AddNumber("value", 1729);
    if (!output.WriteToFile(OutputPath))
    {
        return false;
    }

    KeyValue input{ "test" };
    return input.ParseFromFileDetailed(OutputPath) == KeyValueFileResult::Success
        && input.GetNumber<int>("value") == 1729;
}

bool SubkeysCanBeRemoved()
{
    KeyValue key{ "test" };
    key.AddNumber("first", 1);
    key.AddNumber("second", 2);

    return key.RemoveSubkey("first")
        && !key.RemoveSubkey("missing")
        && key.SubkeyCount() == 1
        && !key.GetSubkey("first")
        && key.GetNumber<int>("second") == 2;
}

} // namespace

int main()
{
    RemoveTestFiles();

    bool success = DetailedFileResultsAreReported()
        && RawFileReadsPreserveBytes()
        && Utf8BomIsAccepted()
        && ExistingFileIsAtomicallyReplaced()
        && SubkeysCanBeRemoved();

    RemoveTestFiles();
    return success ? 0 : 1;
}
