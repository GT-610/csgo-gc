project(csgo_gc)

find_package(MbedTLS CONFIG REQUIRED)
find_package(Protobuf CONFIG REQUIRED)

# Funchook and its dependencies are pulled in via FetchContent. Consider a
# maintained alternative if reliable x86_64 macOS hooking becomes necessary.
include(FetchContent)
set(FETCHCONTENT_QUIET FALSE)

option(FUNCHOOK_BUILD_SHARED "build shared library" OFF)
option(FUNCHOOK_BUILD_TESTS "Build tests" OFF)
option(FUNCHOOK_INSTALL "Install Funchook" OFF)

FetchContent_Declare(funchook
	GIT_REPOSITORY https://github.com/kubo/funchook
	GIT_TAG v1.1.3
	GIT_SHALLOW TRUE)

FetchContent_MakeAvailable(funchook)

add_library(csgo_gc SHARED
    appid.cpp
    case_opening.cpp
    config.cpp
    game_types.cpp
    gc_client.cpp
    gcmm_client.cpp
    gcmm_reservation.cpp
    mm_probe.cpp
    gcmm_native.cpp
    gc_message.cpp
    gc_server.cpp
    gc_shared.cpp
    graffiti.cpp
    inventory.cpp
    item_schema.cpp
    item_utils.cpp
    keyvalue.cpp
    local_user_stats.cpp
    main.cpp
    music_kit.cpp
    networking_client.cpp
    networking_server.cpp
    networking_sockets_probe.cpp
    panorama.cpp

    rcon_server.cpp
    saved_item_shuffles.cpp
    service_http.cpp
    souvenir.cpp
    update_check.cpp
    steam_hook.cpp
    voice_init_guard.cpp
    voice_init_guard_patch.cpp
    watch_passthrough.cpp)

if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
    target_sources(csgo_gc PRIVATE platform_windows.cpp)
else()
    target_sources(csgo_gc PRIVATE platform_unix.cpp)
endif()

target_precompile_headers(csgo_gc PRIVATE stdafx.h)

set_target_properties(csgo_gc PROPERTIES PREFIX "")

if (MSVC)
    target_compile_options(csgo_gc PRIVATE /W4 /wd4244 /wd4819 /Zc:preprocessor)
    target_compile_definitions(csgo_gc PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(csgo_gc PRIVATE -Wall -Wextra)
endif()

set(PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../protobufs)
file(GLOB PROTOS CONFIGURE_DEPENDS ${PROTO_DIR}/*.proto)
set(PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)

file(MAKE_DIRECTORY ${PROTOC_OUT_DIR})

add_library(csgo_gc_protobufs STATIC)
set_target_properties(csgo_gc_protobufs PROPERTIES POSITION_INDEPENDENT_CODE ON)

protobuf_generate(
    TARGET csgo_gc_protobufs
    PROTOS ${PROTOS}
    IMPORT_DIRS ${PROTO_DIR}
    PROTOC_OUT_DIR ${PROTOC_OUT_DIR})

source_group("Protobufs" REGULAR_EXPRESSION "\\.pb\\.(cc|h)$")

target_include_directories(csgo_gc_protobufs PUBLIC ${PROTOC_OUT_DIR})
target_link_libraries(csgo_gc_protobufs PUBLIC protobuf::libprotobuf-lite)

set(tournament_archive "${CMAKE_CURRENT_SOURCE_DIR}/data/legacy_tournaments.pb")
set(tournament_embed_script "${CMAKE_CURRENT_SOURCE_DIR}/data/embed_tournament_archive.cmake")
set(tournament_data_include "${PROTOC_OUT_DIR}/legacy_tournaments_data.inc")
add_custom_command(OUTPUT "${tournament_data_include}"
    COMMAND ${CMAKE_COMMAND} "-DINPUT_FILE=${tournament_archive}"
        "-DOUTPUT_FILE=${tournament_data_include}" -P "${tournament_embed_script}"
    DEPENDS "${tournament_archive}" "${tournament_embed_script}"
    VERBATIM)
add_library(legacy_tournaments STATIC legacy_tournaments.cpp "${tournament_data_include}")
set_target_properties(legacy_tournaments PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(legacy_tournaments PRIVATE csgo_gc_protobufs)

target_link_libraries(csgo_gc PRIVATE
    legacy_tournaments
    MbedTLS::mbedtls
    MbedTLS::mbedx509
    MbedTLS::mbedcrypto
    csgo_gc_protobufs
    funchook-static
    distorm
    steam_api
    Threads::Threads)

if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
    target_link_libraries(csgo_gc PRIVATE ws2_32)
endif()

# apple message box
if (APPLE)
    target_link_libraries(csgo_gc PRIVATE "-framework Foundation")
endif()

if (OUTDIR)
    add_custom_command(TARGET csgo_gc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy
        $<TARGET_FILE:csgo_gc>
        ${OUTDIR}/csgo_gc/${GC_LIB_DIR}/$<TARGET_FILE_NAME:csgo_gc>)
endif()

if (BUILD_TESTING)
    add_executable(gcmm_native_tests gcmm_native_tests.cpp gcmm_reservation.cpp config.cpp keyvalue.cpp)
    target_precompile_headers(gcmm_native_tests PRIVATE stdafx.h)
    target_link_libraries(gcmm_native_tests PRIVATE MbedTLS::mbedtls MbedTLS::mbedx509 MbedTLS::mbedcrypto csgo_gc_protobufs Threads::Threads)
    if (MSVC)
        target_compile_definitions(gcmm_native_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    set(gcmm_native_workdir "${CMAKE_CURRENT_BINARY_DIR}/gcmm_native_test")
    file(MAKE_DIRECTORY "${gcmm_native_workdir}/csgo_gc")
    file(WRITE "${gcmm_native_workdir}/csgo_gc/config.txt" "\"gcmm\" { \"enabled\" \"1\" }\n")
    add_test(NAME gcmm_native_tests COMMAND gcmm_native_tests)
    set_tests_properties(gcmm_native_tests PROPERTIES WORKING_DIRECTORY "${gcmm_native_workdir}" TIMEOUT 10)

    add_executable(gcmm_reservation_tests
        gcmm_reservation.cpp
        gcmm_reservation_tests.cpp)
    add_test(NAME gcmm_reservation_tests COMMAND gcmm_reservation_tests)

    add_executable(gc_message_tests
        appid.cpp
        case_opening.cpp
        config.cpp
        gc_client.cpp
        gcmm_client.cpp
        gcmm_reservation.cpp
        mm_probe.cpp
        gc_shared.cpp
        graffiti.cpp
        gc_message_tests.cpp
        gc_message_non_prime_tests.cpp
        overwatch_tests.cpp
        gc_server.cpp
        rcon_server.cpp
        gc_message.cpp
        inventory.cpp
        music_kit.cpp
        game_types.cpp
        item_schema.cpp
        item_utils.cpp
        keyvalue.cpp
        networking_client.cpp
        networking_server.cpp
        networking_sockets_probe.cpp
        service_http.cpp
        souvenir.cpp
        update_check.cpp)

    target_precompile_headers(gc_message_tests PRIVATE stdafx.h)
    target_link_libraries(gc_message_tests PRIVATE
        legacy_tournaments
        MbedTLS::mbedtls
        MbedTLS::mbedx509
        MbedTLS::mbedcrypto
        csgo_gc_protobufs
        steam_api
        Threads::Threads)

    if (MSVC)
        target_compile_options(gc_message_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(gc_message_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(gc_message_tests PRIVATE -Wall -Wextra)
    endif()

    if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
        target_link_libraries(gc_message_tests PRIVATE ws2_32)
    endif()

    add_test(NAME gc_message_tests COMMAND gc_message_tests)

    if (WIN32)
        add_executable(voice_init_guard_patch_tests
            voice_init_guard_patch.cpp
            voice_init_guard_patch_tests.cpp)
        target_compile_options(voice_init_guard_patch_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(voice_init_guard_patch_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
        add_test(NAME voice_init_guard_patch_tests COMMAND voice_init_guard_patch_tests)

        add_executable(voice_init_guard_runtime_tests
            voice_init_guard_patch.cpp
            voice_init_guard_runtime_tests.cpp)
        target_compile_options(voice_init_guard_runtime_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(voice_init_guard_runtime_tests PRIVATE _CRT_SECURE_NO_WARNINGS)

        # Opt-in: needs a real vaudio_celt.dll from a final CS:GO build, which
        # no CI runner has. Point this at one to run the in-process check.
        set(CSGO_GC_CELT_DLL "" CACHE FILEPATH
            "Path to a final-build vaudio_celt.dll for the voiceinit guard runtime test")
        if (CSGO_GC_CELT_DLL)
            add_test(NAME voice_init_guard_runtime_tests
                COMMAND voice_init_guard_runtime_tests "${CSGO_GC_CELT_DLL}")
        endif()
    endif()

    foreach(enabled IN ITEMS 0 1)
        if(enabled)
            set(gcmm_mode enabled)
        else()
            set(gcmm_mode disabled)
        endif()
        set(gcmm_workdir "${CMAKE_CURRENT_BINARY_DIR}/gcmm_client_test_${enabled}")
        file(MAKE_DIRECTORY "${gcmm_workdir}/csgo_gc")
        file(WRITE "${gcmm_workdir}/csgo_gc/config.txt" "\"gcmm\" { \"enabled\" \"${enabled}\" }\n")
        add_test(NAME gcmm_client_${enabled} COMMAND gc_message_tests --gcmm ${gcmm_mode})
        set_tests_properties(gcmm_client_${enabled} PROPERTIES WORKING_DIRECTORY "${gcmm_workdir}" TIMEOUT 20)
    endforeach()

    set(souvenir_workdir "${CMAKE_CURRENT_BINARY_DIR}/souvenir_keep_items_test")
    file(MAKE_DIRECTORY "${souvenir_workdir}/csgo_gc")
    file(WRITE "${souvenir_workdir}/csgo_gc/config.txt" "\"destroy_used_items\" \"0\"\n")
    add_test(NAME souvenir_keep_used_items COMMAND gc_message_tests --souvenir-output)
    set_tests_properties(souvenir_keep_used_items PROPERTIES
        WORKING_DIRECTORY "${souvenir_workdir}" TIMEOUT 10)

    add_executable(config_tests config_tests.cpp config.cpp keyvalue.cpp)
    target_precompile_headers(config_tests PRIVATE stdafx.h)
    target_link_libraries(config_tests PRIVATE csgo_gc_protobufs Threads::Threads)
    if (MSVC)
        target_compile_options(config_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(config_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(config_tests PRIVATE -Wall -Wextra)
    endif()
    foreach(mode IN ITEMS 0 1 2)
        set(config_workdir "${CMAKE_CURRENT_BINARY_DIR}/config_test_${mode}")
        file(MAKE_DIRECTORY "${config_workdir}/csgo_gc")
        file(WRITE "${config_workdir}/csgo_gc/config.txt"
            "\"music_kit_stattrak\" \"invalid\"\n\"log_output\" \"${mode}\"\n\"appid_override\" \"12345\"\n\"player_cur_xp\" \"987\"\n")
        add_test(NAME config_invalid_logging_${mode} COMMAND config_tests invalid)
        set_tests_properties(config_invalid_logging_${mode} PROPERTIES
            WORKING_DIRECTORY "${config_workdir}" TIMEOUT 10)
    endforeach()
    foreach(case IN ITEMS valid missing malformed)
        set(config_workdir "${CMAKE_CURRENT_BINARY_DIR}/config_test_${case}")
        file(MAKE_DIRECTORY "${config_workdir}/csgo_gc")
        if(case STREQUAL "valid")
            file(WRITE "${config_workdir}/csgo_gc/config.txt" "\"music_kit_stattrak\" \"competitive\"\n")
        elseif(case STREQUAL "malformed")
            file(WRITE "${config_workdir}/csgo_gc/config.txt" "\"unterminated")
        endif()
        add_test(NAME config_${case} COMMAND config_tests)
        set_tests_properties(config_${case} PROPERTIES
            WORKING_DIRECTORY "${config_workdir}" TIMEOUT 10)
    endforeach()

    set(OVERWATCH_TEST_WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/overwatch_test_workdir")
    file(MAKE_DIRECTORY "${OVERWATCH_TEST_WORKING_DIRECTORY}/csgo_gc")
    file(WRITE "${OVERWATCH_TEST_WORKING_DIRECTORY}/csgo_gc/config.txt"
        "\"overwatch_enabled\"\t\"1\"\n")
    add_test(NAME overwatch_tests COMMAND gc_message_tests --overwatch)
    set_tests_properties(overwatch_tests PROPERTIES
        WORKING_DIRECTORY "${OVERWATCH_TEST_WORKING_DIRECTORY}")

    set(NON_PRIME_TEST_WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/gc_message_non_prime_test_workdir")
    file(MAKE_DIRECTORY "${NON_PRIME_TEST_WORKING_DIRECTORY}/csgo_gc")
    file(WRITE "${NON_PRIME_TEST_WORKING_DIRECTORY}/csgo_gc/config.txt"
        "\"prime_status\"\t\t\"0\"\n")  # trailing newline required by the keyvalue parser
    add_test(NAME gc_message_non_prime_tests COMMAND gc_message_tests --non-prime)
    set_tests_properties(gc_message_non_prime_tests PROPERTIES
        WORKING_DIRECTORY "${NON_PRIME_TEST_WORKING_DIRECTORY}")

    add_executable(item_schema_tests
        item_schema_tests.cpp
        config.cpp
        item_schema.cpp
        keyvalue.cpp)

    target_precompile_headers(item_schema_tests PRIVATE stdafx.h)
    target_link_libraries(item_schema_tests PRIVATE csgo_gc_protobufs)

    if (MSVC)
        target_compile_options(item_schema_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(item_schema_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(item_schema_tests PRIVATE -Wall -Wextra)
    endif()

    add_test(NAME item_schema_tests COMMAND item_schema_tests)

    add_executable(souvenir_tests
        config.cpp
        item_schema.cpp
        keyvalue.cpp
        souvenir.cpp
        souvenir_tests.cpp)

    target_precompile_headers(souvenir_tests PRIVATE stdafx.h)
    target_link_libraries(souvenir_tests PRIVATE csgo_gc_protobufs)

    if (MSVC)
        target_compile_options(souvenir_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(souvenir_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(souvenir_tests PRIVATE -Wall -Wextra)
    endif()

    add_test(NAME souvenir_tests COMMAND souvenir_tests)

    add_executable(keyvalue_tests
        keyvalue_tests.cpp
        keyvalue.cpp)

    target_precompile_headers(keyvalue_tests PRIVATE stdafx.h)
    target_link_libraries(keyvalue_tests PRIVATE csgo_gc_protobufs)

    if (MSVC)
        target_compile_options(keyvalue_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(keyvalue_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(keyvalue_tests PRIVATE -Wall -Wextra)
    endif()

    add_test(NAME keyvalue_tests COMMAND keyvalue_tests)

    add_executable(rcon_server_tests
        config.cpp
        keyvalue.cpp
        rcon_server.cpp
        rcon_server_tests.cpp)

    target_precompile_headers(rcon_server_tests PRIVATE stdafx.h)
    target_link_libraries(rcon_server_tests PRIVATE
        csgo_gc_protobufs
        Threads::Threads)

    if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
        target_link_libraries(rcon_server_tests PRIVATE ws2_32)
    endif()

    if (MSVC)
        target_compile_options(rcon_server_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(rcon_server_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(rcon_server_tests PRIVATE -Wall -Wextra)
    endif()

    set(RCON_SERVER_TEST_WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/rcon_server_test_workdir")
    file(MAKE_DIRECTORY "${RCON_SERVER_TEST_WORKING_DIRECTORY}")
    add_test(NAME rcon_server_tests COMMAND rcon_server_tests)
    set_tests_properties(rcon_server_tests PROPERTIES
        WORKING_DIRECTORY "${RCON_SERVER_TEST_WORKING_DIRECTORY}")
    set(rcon_no_password_workdir "${CMAKE_CURRENT_BINARY_DIR}/rcon_no_password_test_workdir")
    file(MAKE_DIRECTORY "${rcon_no_password_workdir}")
    add_test(NAME rcon_non_loopback_requires_password COMMAND rcon_server_tests --no-password)
    set_tests_properties(rcon_non_loopback_requires_password PROPERTIES
        WORKING_DIRECTORY "${rcon_no_password_workdir}" TIMEOUT 15)
    set(rcon_auth_deadline_workdir "${CMAKE_CURRENT_BINARY_DIR}/rcon_auth_deadline_test_workdir")
    file(MAKE_DIRECTORY "${rcon_auth_deadline_workdir}")
    add_test(NAME rcon_auth_deadline COMMAND rcon_server_tests --auth-deadline)
    set_tests_properties(rcon_auth_deadline PROPERTIES
        WORKING_DIRECTORY "${rcon_auth_deadline_workdir}" TIMEOUT 20)

    add_executable(saved_item_shuffles_tests
        saved_item_shuffles.cpp
        saved_item_shuffles_tests.cpp)

    target_precompile_headers(saved_item_shuffles_tests PRIVATE stdafx.h)
    target_link_libraries(saved_item_shuffles_tests PRIVATE
        csgo_gc_protobufs
        steam_api)

    if (MSVC)
        target_compile_options(saved_item_shuffles_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(saved_item_shuffles_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(saved_item_shuffles_tests PRIVATE -Wall -Wextra)
    endif()

    set(SAVED_ITEM_SHUFFLES_TEST_WORKING_DIRECTORY
        "${CMAKE_CURRENT_BINARY_DIR}/saved_item_shuffles_test_workdir")
    file(MAKE_DIRECTORY
        "${SAVED_ITEM_SHUFFLES_TEST_WORKING_DIRECTORY}/csgo_gc")
    add_test(NAME saved_item_shuffles_tests COMMAND saved_item_shuffles_tests)
    set_tests_properties(saved_item_shuffles_tests PROPERTIES
        WORKING_DIRECTORY "${SAVED_ITEM_SHUFFLES_TEST_WORKING_DIRECTORY}")

    add_executable(local_user_stats_tests
        keyvalue.cpp
        local_user_stats.cpp
        local_user_stats_tests.cpp)

    target_precompile_headers(local_user_stats_tests PRIVATE stdafx.h)
    target_link_libraries(local_user_stats_tests PRIVATE csgo_gc_protobufs)

    if (MSVC)
        target_compile_options(local_user_stats_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(local_user_stats_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(local_user_stats_tests PRIVATE -Wall -Wextra)
    endif()

    set(LOCAL_USER_STATS_TEST_WORKING_DIRECTORY
        "${CMAKE_CURRENT_BINARY_DIR}/local_user_stats_test_workdir")
    file(MAKE_DIRECTORY "${LOCAL_USER_STATS_TEST_WORKING_DIRECTORY}")
    add_test(NAME local_user_stats_tests COMMAND local_user_stats_tests)
    set_tests_properties(local_user_stats_tests PROPERTIES
        WORKING_DIRECTORY "${LOCAL_USER_STATS_TEST_WORKING_DIRECTORY}")

    add_executable(game_types_tests
        game_types.cpp
        game_types_tests.cpp)

    target_link_libraries(game_types_tests PRIVATE Threads::Threads)

    if (MSVC)
        target_compile_options(game_types_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(game_types_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(game_types_tests PRIVATE -Wall -Wextra)
    endif()

    add_test(NAME game_types_tests COMMAND game_types_tests)

    add_executable(music_kit_tests
        game_types.cpp
        music_kit.cpp
        music_kit_tests.cpp)

    target_precompile_headers(music_kit_tests PRIVATE stdafx.h)
    target_link_libraries(music_kit_tests PRIVATE csgo_gc_protobufs)

    if (MSVC)
        target_compile_options(music_kit_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(music_kit_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(music_kit_tests PRIVATE -Wall -Wextra)
    endif()

    add_test(NAME music_kit_tests COMMAND music_kit_tests)

    # Watch page passthrough (issue #152). Config-driven, so each case gets its
    # own working directory with the config.txt it expects.
    add_executable(watch_passthrough_tests
        config.cpp
        keyvalue.cpp
        watch_passthrough.cpp
        watch_passthrough_tests.cpp)

    target_precompile_headers(watch_passthrough_tests PRIVATE stdafx.h)
    target_link_libraries(watch_passthrough_tests PRIVATE
        csgo_gc_protobufs
        Threads::Threads)

    if (MSVC)
        target_compile_options(watch_passthrough_tests PRIVATE /W4 /wd4244 /wd4819)
        target_compile_definitions(watch_passthrough_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(watch_passthrough_tests PRIVATE -Wall -Wextra)
    endif()

    set(WATCH_PASSTHROUGH_TEST_WORKING_DIRECTORY
        "${CMAKE_CURRENT_BINARY_DIR}/watch_passthrough_test_workdir")
    file(MAKE_DIRECTORY "${WATCH_PASSTHROUGH_TEST_WORKING_DIRECTORY}/csgo_gc")
    file(WRITE "${WATCH_PASSTHROUGH_TEST_WORKING_DIRECTORY}/csgo_gc/config.txt"
        "\"appid_override\" \"730\"\n\"watch_passthrough\" { \"enabled\" \"1\" \"hello_version\" \"9999\" }\n")
    add_test(NAME watch_passthrough_tests COMMAND watch_passthrough_tests)
    set_tests_properties(watch_passthrough_tests PROPERTIES
        WORKING_DIRECTORY "${WATCH_PASSTHROUGH_TEST_WORKING_DIRECTORY}" TIMEOUT 20)

    set(WATCH_PASSTHROUGH_DISABLED_WORKING_DIRECTORY
        "${CMAKE_CURRENT_BINARY_DIR}/watch_passthrough_disabled_workdir")
    file(MAKE_DIRECTORY "${WATCH_PASSTHROUGH_DISABLED_WORKING_DIRECTORY}/csgo_gc")
    add_test(NAME watch_passthrough_disabled COMMAND watch_passthrough_tests config)
    set_tests_properties(watch_passthrough_disabled PROPERTIES
        WORKING_DIRECTORY "${WATCH_PASSTHROUGH_DISABLED_WORKING_DIRECTORY}" TIMEOUT 10)

    set(watch_custom_app_workdir "${CMAKE_CURRENT_BINARY_DIR}/watch_custom_app_test")
    file(MAKE_DIRECTORY "${watch_custom_app_workdir}/csgo_gc")
    file(WRITE "${watch_custom_app_workdir}/csgo_gc/config.txt"
        "\"appid_override\" \"4465480\"\n\"watch_passthrough\" { \"enabled\" \"1\" }\n")
    add_test(NAME watch_passthrough_custom_app COMMAND watch_passthrough_tests config)
    set_tests_properties(watch_passthrough_custom_app PROPERTIES
        WORKING_DIRECTORY "${watch_custom_app_workdir}" TIMEOUT 10)

    # Keep each config mode in a separate process, and bound tests that do not
    # already specify their own deadline (including the integration suite).
    get_property(gc_tests DIRECTORY PROPERTY TESTS)
    foreach(test IN LISTS gc_tests)
        get_property(has_timeout TEST ${test} PROPERTY TIMEOUT SET)
        if(NOT has_timeout)
            set_tests_properties(${test} PROPERTIES TIMEOUT 60)
        endif()
    endforeach()
endif()
