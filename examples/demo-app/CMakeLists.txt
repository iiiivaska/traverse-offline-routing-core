add_executable(offline_routing_demo
    main.cpp
)

target_link_libraries(offline_routing_demo PRIVATE traverse_offline_routing_core)
target_compile_features(offline_routing_demo PRIVATE cxx_std_20)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    if(TV_ROUTE_ENABLE_ASAN)
        target_compile_options(offline_routing_demo PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(offline_routing_demo PRIVATE -fsanitize=address,undefined)
    elseif(TV_ROUTE_ENABLE_TSAN)
        target_compile_options(offline_routing_demo PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(offline_routing_demo PRIVATE -fsanitize=thread)
    endif()
endif()

add_test(
    NAME offline_routing_demo_smoke
    COMMAND offline_routing_demo "${CMAKE_SOURCE_DIR}/fixtures/synthetic_cross_border_request.json"
)
