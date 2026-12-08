function(tv_route_apply_sanitizers target_name)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
        if(TV_ROUTE_ENABLE_ASAN)
            target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
        elseif(TV_ROUTE_ENABLE_TSAN)
            target_compile_options(${target_name} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
            target_link_options(${target_name} PRIVATE -fsanitize=thread)
        endif()
    endif()
endfunction()

add_executable(offline_routing_core_tests
    offline_routing_core_tests.cpp
)

target_link_libraries(offline_routing_core_tests
    PRIVATE
        traverse_offline_routing_core
        Threads::Threads
)
target_compile_features(offline_routing_core_tests PRIVATE cxx_std_20)
tv_route_apply_sanitizers(offline_routing_core_tests)

add_test(
    NAME offline_routing_core_unit_tests
    COMMAND offline_routing_core_tests
)

add_executable(offline_routing_valhalla_parser_tests
    valhalla_parser_tests.cpp
    $<TARGET_OBJECTS:traverse_offline_routing_obj>
)

target_include_directories(offline_routing_valhalla_parser_tests
    PRIVATE
        "${PROJECT_SOURCE_DIR}/include"
        "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(offline_routing_valhalla_parser_tests
    PRIVATE
        Threads::Threads
)
target_compile_features(offline_routing_valhalla_parser_tests PRIVATE cxx_std_20)
tv_route_apply_sanitizers(offline_routing_valhalla_parser_tests)

add_test(
    NAME offline_routing_valhalla_parser_tests
    COMMAND offline_routing_valhalla_parser_tests
)

add_executable(test_route_log
    test_route_log.cpp
)
target_link_libraries(test_route_log
    PRIVATE
        traverse_offline_routing_core
        Threads::Threads
)
target_compile_features(test_route_log PRIVATE cxx_std_20)
tv_route_apply_sanitizers(test_route_log)
add_test(NAME test_route_log COMMAND test_route_log)

add_executable(test_route_log_macro
    test_route_log_macro.cpp
    $<TARGET_OBJECTS:traverse_offline_routing_obj>
)
target_include_directories(test_route_log_macro
    PRIVATE
        "${PROJECT_SOURCE_DIR}/include"
        "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(test_route_log_macro PRIVATE Threads::Threads)
target_compile_features(test_route_log_macro PRIVATE cxx_std_20)
tv_route_apply_sanitizers(test_route_log_macro)
add_test(NAME test_route_log_macro COMMAND test_route_log_macro)
