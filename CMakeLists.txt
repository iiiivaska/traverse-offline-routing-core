cmake_minimum_required(VERSION 3.22)

project(TraVerseOfflineRoutingCore
    VERSION 1.0.0
    DESCRIPTION "Autonomous C++20/C11 on-device Valhalla Actor and multi-pack tar assembler SDK"
    LANGUAGES C CXX
)

option(TRAVERSE_UNIFIED_BUILD "Build as OBJECT library for unified TraVerseNativeCore linking" OFF)
option(TV_ROUTE_BUILD_DEMO "Build standalone demo smoke application" ON)
option(TV_ROUTE_BUILD_TESTS "Build standalone C++20 unit and integration tests" ON)
option(TV_ROUTE_WITH_VALHALLA "Compile with real libvalhalla actor_t engine seam" OFF)
option(TV_ROUTE_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(TV_ROUTE_ENABLE_TSAN "Enable ThreadSanitizer (mutually exclusive with ASan)" OFF)

if(TV_ROUTE_ENABLE_ASAN AND TV_ROUTE_ENABLE_TSAN)
    message(FATAL_ERROR "TV_ROUTE_ENABLE_ASAN and TV_ROUTE_ENABLE_TSAN cannot both be ON")
endif()

find_package(Threads REQUIRED)

add_library(traverse_offline_routing_obj OBJECT
    src/route_core.cpp
    src/route_log.cpp
    src/multipack_assembler.cpp
    src/router_actor.cpp
    src/valhalla_json.cpp
)

target_include_directories(traverse_offline_routing_obj
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(traverse_offline_routing_obj
    PRIVATE
        Threads::Threads
)

if(TV_ROUTE_WITH_VALHALLA)
    find_package(Valhalla REQUIRED)
    target_compile_definitions(traverse_offline_routing_obj PRIVATE TV_ROUTE_WITH_VALHALLA=1)
    target_link_libraries(traverse_offline_routing_obj PRIVATE Valhalla::valhalla)
else()
    target_compile_definitions(traverse_offline_routing_obj PRIVATE TV_ROUTE_WITH_VALHALLA=0)
endif()

if(COMMAND traverse_apply_unified_cpp_options)
    traverse_apply_unified_cpp_options(traverse_offline_routing_obj)
else()
    target_compile_features(traverse_offline_routing_obj PRIVATE cxx_std_20)
    set_target_properties(traverse_offline_routing_obj PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
        target_compile_options(traverse_offline_routing_obj PRIVATE
            -fvisibility=hidden
            -fvisibility-inlines-hidden
            -fexceptions
            -frtti
            -Wall
            -Wextra
            -Wpedantic
        )
        if(NOT APPLE)
            target_compile_options(traverse_offline_routing_obj PRIVATE
                -ffunction-sections
                -fdata-sections
            )
        endif()
    endif()
endif()

if(NOT TRAVERSE_UNIFIED_BUILD AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    if(TV_ROUTE_ENABLE_ASAN)
        target_compile_options(traverse_offline_routing_obj PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    elseif(TV_ROUTE_ENABLE_TSAN)
        target_compile_options(traverse_offline_routing_obj PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    endif()
endif()

if(NOT TRAVERSE_UNIFIED_BUILD)
    add_library(traverse_offline_routing_core SHARED
        $<TARGET_OBJECTS:traverse_offline_routing_obj>
    )
    target_include_directories(traverse_offline_routing_core
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_link_libraries(traverse_offline_routing_core
        PRIVATE
            Threads::Threads
    )
    if(TV_ROUTE_WITH_VALHALLA)
        target_link_libraries(traverse_offline_routing_core PRIVATE Valhalla::valhalla)
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
        if(TV_ROUTE_ENABLE_ASAN)
            target_link_options(traverse_offline_routing_core PRIVATE -fsanitize=address,undefined)
        elseif(TV_ROUTE_ENABLE_TSAN)
            target_link_options(traverse_offline_routing_core PRIVATE -fsanitize=thread)
        endif()
    endif()

    if(APPLE AND NOT TV_ROUTE_ENABLE_ASAN AND NOT TV_ROUTE_ENABLE_TSAN)
        set(APPLE_EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/exports/apple_exports.txt")
        target_link_options(traverse_offline_routing_core PRIVATE
            "-Wl,-exported_symbols_list,${APPLE_EXPORTS}"
            "-Wl,-dead_strip"
        )
        set_target_properties(traverse_offline_routing_core PROPERTIES
            LINK_DEPENDS "${APPLE_EXPORTS}"
        )
    elseif(UNIX AND NOT APPLE AND NOT TV_ROUTE_ENABLE_ASAN AND NOT TV_ROUTE_ENABLE_TSAN)
        set(ELF_EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/exports/elf_exports.map")
        target_link_options(traverse_offline_routing_core PRIVATE
            "-Wl,--version-script=${ELF_EXPORTS}"
            "-Wl,--gc-sections"
            "-Wl,-z,max-page-size=16384"
        )
        set_target_properties(traverse_offline_routing_core PROPERTIES
            LINK_DEPENDS "${ELF_EXPORTS}"
        )
    endif()

    if(TV_ROUTE_BUILD_DEMO OR TV_ROUTE_BUILD_TESTS)
        enable_testing()
    endif()
    if(TV_ROUTE_BUILD_DEMO)
        add_subdirectory(examples/demo-app)
    endif()
    if(TV_ROUTE_BUILD_TESTS)
        add_subdirectory(tests)
    endif()
endif()
