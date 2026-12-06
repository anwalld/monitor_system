add_executable(lm-bench lm_bench.cpp)
target_link_libraries(lm-bench PRIVATE lm_common lm_proto OpenSSL::Crypto)

add_executable(lm-edge-telemetry-bench lm_edge_telemetry_bench.cpp)
target_link_libraries(lm-edge-telemetry-bench PRIVATE lm_common)
