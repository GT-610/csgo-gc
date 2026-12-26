project(launcher)

# messy
function(launcher_target NAME DEDICATED)
    if (WIN32)
        add_executable(${NAME} WIN32 launcher_win.cpp launcher.rc launcher.manifest)
    else()
        add_executable(${NAME} launcher_unix.cpp)
    endif()
    
    set_target_properties(${NAME} PROPERTIES OUTPUT_NAME ${NAME}${GC_EXE_SUFFIX})
    
    if (MSVC)
        # we need large address awareness and a larger stack to not crash
        target_link_options(${NAME} PRIVATE /LARGEADDRESSAWARE /STACK:1572864)
    endif()
    
    # apple message box
    if (APPLE)
        target_link_libraries(${NAME} PRIVATE "-framework Foundation")
    endif()

    if (DEDICATED)
        target_compile_definitions(${NAME} PRIVATE DEDICATED)
    endif()
    
    target_compile_definitions(${NAME} PRIVATE
        GC_LIB_DIR="${GC_LIB_DIR}"
        GC_LIB_SUFFIX="${GC_LIB_SUFFIX}"
        GC_LIB_EXTENSION="${CMAKE_SHARED_LIBRARY_SUFFIX}")
    
    if (OUTDIR)
        add_custom_command(TARGET ${NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE:${NAME}>
            ${OUTDIR}/$<TARGET_FILE_NAME:${NAME}>)
    endif()
endfunction()

launcher_target(csgo OFF)

if (WIN32 OR (IS_32BIT AND NOT APPLE))
    launcher_target(srcds ON)
endif()

if (BUILD_TESTING)
    add_executable(gc_launch_options_tests gc_launch_options_tests.cpp)
    target_compile_features(gc_launch_options_tests PRIVATE cxx_std_20)
    add_test(NAME gc_launch_options COMMAND gc_launch_options_tests)
    set_tests_properties(gc_launch_options PROPERTIES TIMEOUT 15)
endif()

if (WIN32 AND BUILD_TESTING)
    add_executable(windows_gc_load_test windows_gc_load_test.cpp)
    add_dependencies(windows_gc_load_test csgo_gc)
    add_test(NAME windows_gc_load COMMAND windows_gc_load_test "$<TARGET_FILE:csgo_gc>")
    set_tests_properties(windows_gc_load PROPERTIES TIMEOUT 15)
endif()
