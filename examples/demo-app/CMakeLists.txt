add_executable(offline_routing_demo
    main.cpp
)

target_link_libraries(offline_routing_demo PRIVATE traverse_offline_routing_core)
target_compile_features(offline_routing_demo PRIVATE cxx_std_20)

add_test(
    NAME offline_routing_demo_smoke
    COMMAND offline_routing_demo "${CMAKE_SOURCE_DIR}/fixtures/synthetic_cross_border_request.json"
)
