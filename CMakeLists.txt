cmake_minimum_required(VERSION 3.16)
project(Mac9Tube C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

if(CMAKE_SYSTEM_NAME MATCHES "Retro")
    set(AURA_MACOS9 ON)
    set(AURA_UA_KIND 0)
else()
    set(AURA_MACOS9 OFF)
    set(AURA_UA_KIND 2)
endif()

file(GLOB AURA_ENGINE_SOURCES CONFIGURE_DEPENDS
    src/core/*.c
    src/url/*.c
    src/codec/*.c
    src/net/*.c
    src/media/*.c)
add_library(aura_engine STATIC ${AURA_ENGINE_SOURCES})
target_include_directories(aura_engine PUBLIC src)
target_compile_definitions(aura_engine PUBLIC AU_UA_KIND=${AURA_UA_KIND})
set_property(SOURCE ${AURA_ENGINE_SOURCES} APPEND PROPERTY COMPILE_DEFINITIONS AU_HEAP_ZONE=1)

include(third_party/mbedtls.cmake)
include(third_party/faad2.cmake)
include(third_party/h264bsd.cmake)
include(third_party/opus.cmake)
target_link_libraries(aura_engine PUBLIC rec_faad2 rec_h264bsd rec_opus)
if(AURA_MACOS9)
    target_compile_definitions(aura_engine PUBLIC RECORDILLA_MACOS9=1)
    set_source_files_properties(${CMAKE_SOURCE_DIR}/src/media/vid_blit.c PROPERTIES
        COMPILE_OPTIONS "-O3;-funroll-loops;-mtune=750")
endif()

if(AURA_MACOS9)
    file(STRINGS ${CMAKE_SOURCE_DIR}/src/app/version.h m9t_ver_line REGEX "^#define MAC9TUBE_VERSION ")
    string(REGEX REPLACE "^#define MAC9TUBE_VERSION \"([^\"]*)\".*$" "\\1" M9T_VERSION "${m9t_ver_line}")
    if(NOT M9T_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
        message(FATAL_ERROR "MAC9TUBE_VERSION \"${M9T_VERSION}\" is not MAJOR.MINOR.FIX")
    endif()
    set(M9T_VERS_MAJOR ${CMAKE_MATCH_1})
    set(m9t_minor ${CMAKE_MATCH_2})
    set(m9t_fix ${CMAKE_MATCH_3})
    if(m9t_minor GREATER 9)
        set(m9t_minor 9)
        set(m9t_fix 9)
    elseif(m9t_fix GREATER 9)
        set(m9t_fix 9)
    endif()
    set(M9T_VERS_MINOR ${m9t_minor}${m9t_fix})
    if(M9T_VERS_MAJOR LESS 10)
        set(M9T_VERS_MAJOR 0${M9T_VERS_MAJOR})
    endif()
    if(M9T_VERSION MATCHES "^0\\.")
        set(M9T_VERS_STAGE development)
    else()
        set(M9T_VERS_STAGE release)
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/app/version.h)
    configure_file(src/app/mac9tube_vers.r.in ${CMAKE_CURRENT_BINARY_DIR}/mac9tube_vers.r @ONLY)

    add_library(m9t_fastmem OBJECT src/platform/macos9/fastmem.c)
    target_compile_options(m9t_fastmem PRIVATE -O2 -fno-builtin -fno-tree-loop-distribute-patterns)

    add_application(Mac9Tube
        src/app/main.c
        src/app/debug_log.c
        src/app/debug_http.c
        src/app/prefs.c
        src/app/local_proxy_parse.c
        src/app/local_proxy.c
        src/app/yt_innertube.c
        src/app/qt_stream.c
        src/app/rec_ipc.c
        src/app/rec_player.c
        src/app/thumb_cache.c
        src/app/updater_parse.c
        src/app/updater_mac.c
        src/platform/macos9/net_ot.c
        src/platform/macos9/entropy.c
        src/platform/macos9/clock_mac.c
        src/app/mac9tube.r
        ${CMAKE_CURRENT_BINARY_DIR}/mac9tube_vers.r
        CREATOR M9TB)
    target_sources(Mac9Tube PRIVATE $<TARGET_OBJECTS:m9t_fastmem>)
    target_include_directories(Mac9Tube PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/third_party)
    target_compile_options(Mac9Tube PRIVATE -O2)
    option(MAC9TUBE_DEBUG_BUILD "Enable debug build (auto-start live HTTP logs on port 8099 + verbose logging)" OFF)
    target_compile_definitions(Mac9Tube PRIVATE AU_HEAP_ZONE=1 MAC9TUBE_MACOS9=1)
    if(MAC9TUBE_DEBUG_BUILD)
        target_compile_definitions(Mac9Tube PRIVATE MAC9TUBE_DEBUG=1)
    endif()
    set_source_files_properties(${CMAKE_SOURCE_DIR}/src/app/main.c PROPERTIES
        OBJECT_DEPENDS ${CMAKE_SOURCE_DIR}/assets/aura-roots.bin)
    target_link_libraries(Mac9Tube aura_engine AppearanceLib OpenTransportLib OpenTptInternetLib m)
else()
    add_executable(test_mac9tube tests/test_mac9tube.c src/app/yt_innertube.c src/app/updater_parse.c
                                 src/app/local_proxy_parse.c)
    target_include_directories(test_mac9tube PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_mac9tube aura_engine m)
endif()
