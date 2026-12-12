# Check actual imports, not strings: the VS 2022 STL probes for newer APIs
# by name and uses them when available. Only a hard dependency breaks Win7.
cmake_minimum_required(VERSION 3.20)
set(ENV{VSLANG} 1033)
execute_process(COMMAND "${LINKER}" /dump /nologo /headers /imports "${IMAGE}"
    OUTPUT_VARIABLE dump COMMAND_ERROR_IS_FATAL ANY)

if (NOT dump MATCHES "14C machine \\(x86\\)" OR NOT dump MATCHES "KERNEL32\\.dll")
    message(FATAL_ERROR "${IMAGE}: expected an x86 PE with a readable import table")
endif()
foreach(field IN ITEMS "operating system" "subsystem")
    if (NOT dump MATCHES "([0-9]+\\.[0-9]+) ${field} version")
        message(FATAL_ERROR "${IMAGE}: missing ${field} version")
    endif()
    if (CMAKE_MATCH_1 VERSION_GREATER "6.1")
        message(FATAL_ERROR "${IMAGE}: ${field} version ${CMAKE_MATCH_1} exceeds Windows 7")
    endif()
endforeach()

# Regression checks for known post-Win7 imports from the STL and SDK.
# This is not a substitute for running the package on a patched Win7 SP1.
foreach(api IN ITEMS GetSystemTimePreciseAsFileTime WaitOnAddress WakeByAddressSingle
        WakeByAddressAll GetThreadDescription SetThreadDescription GetSystemCpuSetInformation
        GetTempPath2A GetTempPath2W CreateFile2 GetOverlappedResultEx IsWow64Process2)
    if (dump MATCHES "[ \t]${api}[ \t\r]*\n")
        message(FATAL_ERROR "${IMAGE}: imports ${api}, unavailable on Windows 7")
    endif()
endforeach()

string(TOLOWER "${dump}" lower)
if (lower MATCHES "[ \t]((vcruntime|msvcp|concrt|ucrtbase|api-ms-win-crt-)[^ \t\r\n]*\\.dll)[ \t\r]*\n")
    message(FATAL_ERROR "${IMAGE}: unexpected dynamic runtime ${CMAKE_MATCH_1}")
endif()
