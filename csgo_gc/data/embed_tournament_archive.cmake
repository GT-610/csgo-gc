# Convert the checked-in protobuf archive to a portable C++ initializer.
file(READ "${INPUT_FILE}" archive_hex HEX)
string(REPEAT "[0-9a-f]" 32 row)
string(REGEX REPLACE "(${row})" "\\1\n" archive_hex "${archive_hex}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," archive_bytes "${archive_hex}")
file(WRITE "${OUTPUT_FILE}" "${archive_bytes}\n")
