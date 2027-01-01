cmake_minimum_required(VERSION 3.22)
project(hft_stack VERSION 1.0.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)
find_package(Threads REQUIRED)

# Real io_uring async logging (see include/hft/log_sink.hpp), not just
# vendored-but-unused third_party/io-uring-queue. Off by default so the
# stack keeps building with zero extra dependencies on any Linux box;
# turn it on explicitly once liburing-dev is available.
option(HFT_WITH_IOURING "Use io_uring (not blocking write()) for the execution-report log sink; requires liburing" OFF)
if(HFT_WITH_IOURING)
    find_library(URING_LIB uring)
    find_path(URING_INCLUDE liburing.h)
    if(NOT URING_LIB OR NOT URING_INCLUDE)
        message(FATAL_ERROR
            "HFT_WITH_IOURING=ON but liburing was not found. "
            "Install it (e.g. 'apt install liburing-dev') or configure with -DHFT_WITH_IOURING=OFF.")
    endif()
endif()

# Real NUMA-aware, explicitly hugepage-backed allocation for the feed
# path's GapBuffer (see include/hft/numa_support.hpp), not just the
# default heap allocation it's always used. Off by default, same reason
# as HFT_WITH_IOURING above: zero extra dependencies on any Linux box
# unless explicitly asked for.
option(HFT_WITH_NUMA "NUMA-aware, hugepage-backed GapBuffer allocation in run_live_pipeline; requires libnuma" OFF)
if(HFT_WITH_NUMA)
    find_library(NUMA_LIB numa)
    find_path(NUMA_INCLUDE numa.h)
    if(NOT NUMA_LIB OR NOT NUMA_INCLUDE)
        message(FATAL_ERROR
            "HFT_WITH_NUMA=ON but libnuma was not found. "
            "Install it (e.g. 'apt install libnuma-dev') or configure with -DHFT_WITH_NUMA=OFF.")
    endif()
endif()
set(OE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/options-engine)
set(UDP_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/udp-multicast-receiver)
add_library(engine_core STATIC
    ${OE_ROOT}/src/core/order_book.cpp
    ${OE_ROOT}/src/core/matching_engine.cpp
    ${OE_ROOT}/src/core/market_data.cpp
    ${OE_ROOT}/src/core/execution_layer.cpp
    ${OE_ROOT}/src/util/logger.cpp
    ${OE_ROOT}/src/util/allocator.cpp
)
target_include_directories(engine_core PUBLIC ${OE_ROOT}/include)
target_link_libraries(engine_core PUBLIC Threads::Threads)
add_library(hft_iface INTERFACE)
target_include_directories(hft_iface INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${OE_ROOT}/include
    ${UDP_ROOT}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mpsc-queue/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/io-uring-queue/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cpp26-alloc/include
)
target_link_libraries(hft_iface INTERFACE engine_core Threads::Threads)
if(HFT_WITH_IOURING)
    target_compile_definitions(hft_iface INTERFACE HFT_HAVE_IOURING=1)
    target_include_directories(hft_iface INTERFACE ${URING_INCLUDE})
    target_link_libraries(hft_iface INTERFACE ${URING_LIB})
endif()
if(HFT_WITH_NUMA)
    target_compile_definitions(hft_iface INTERFACE HFT_HAVE_NUMA=1)
    target_include_directories(hft_iface INTERFACE ${NUMA_INCLUDE})
    target_link_libraries(hft_iface INTERFACE ${NUMA_LIB})
endif()
add_executable(run_pipeline tools/run_pipeline.cpp)
target_link_libraries(run_pipeline PRIVATE hft_iface)
add_executable(run_feed_pipeline tools/run_feed_pipeline.cpp)
target_link_libraries(run_feed_pipeline PRIVATE hft_iface)
add_executable(run_market_maker_demo tools/run_market_maker_demo.cpp)
target_link_libraries(run_market_maker_demo PRIVATE hft_iface)
add_executable(run_live_pipeline tools/run_live_pipeline.cpp)
target_link_libraries(run_live_pipeline PRIVATE hft_iface)
add_executable(send_live_itch tools/send_live_itch.cpp)
target_link_libraries(send_live_itch PRIVATE hft_iface)
add_executable(bench_pipeline bench/bench_pipeline.cpp)
target_link_libraries(bench_pipeline PRIVATE hft_iface)
add_executable(run_strategy_pipeline tools/run_strategy_pipeline.cpp)
target_link_libraries(run_strategy_pipeline PRIVATE hft_iface)
add_executable(bench_ingress bench/bench_ingress.cpp)
target_link_libraries(bench_ingress PRIVATE hft_iface)
add_executable(bench_tick_to_trade bench/bench_tick_to_trade.cpp)
target_link_libraries(bench_tick_to_trade PRIVATE hft_iface)
add_executable(bench_gapbuffer_numa bench/bench_gapbuffer_numa.cpp)
target_link_libraries(bench_gapbuffer_numa PRIVATE hft_iface)
add_executable(bench_risk_gate bench/bench_risk_gate.cpp)
target_link_libraries(bench_risk_gate PRIVATE hft_iface)
enable_testing()
add_executable(test_pipeline_smoke tests/test_pipeline_smoke.cpp)
target_link_libraries(test_pipeline_smoke PRIVATE hft_iface)
add_test(NAME pipeline_smoke COMMAND test_pipeline_smoke)
add_executable(test_backpressure tests/test_backpressure.cpp)
target_link_libraries(test_backpressure PRIVATE hft_iface)
add_test(NAME backpressure COMMAND test_backpressure)
add_executable(test_conservation tests/test_conservation.cpp)
target_link_libraries(test_conservation PRIVATE hft_iface)
add_test(NAME conservation COMMAND test_conservation)

add_executable(test_no_lost_fills tests/test_no_lost_fills.cpp)
target_link_libraries(test_no_lost_fills PRIVATE hft_iface)
add_test(NAME no_lost_fills COMMAND test_no_lost_fills)
set_tests_properties(no_lost_fills PROPERTIES TIMEOUT 120)

add_executable(test_ingress tests/test_ingress.cpp)
target_link_libraries(test_ingress PRIVATE hft_iface)
add_test(NAME ingress COMMAND test_ingress)
set_tests_properties(ingress PROPERTIES TIMEOUT 120)

add_executable(test_strategy_pipeline tests/test_strategy_pipeline.cpp)
target_link_libraries(test_strategy_pipeline PRIVATE hft_iface)
add_test(NAME strategy_pipeline COMMAND test_strategy_pipeline)
set_tests_properties(strategy_pipeline PROPERTIES TIMEOUT 180)

add_executable(test_risk_gate tests/test_risk_gate.cpp)
target_link_libraries(test_risk_gate PRIVATE hft_iface)
add_test(NAME risk_gate COMMAND test_risk_gate)
add_executable(test_kill_switch tests/test_kill_switch.cpp)
target_link_libraries(test_kill_switch PRIVATE hft_iface)
add_test(NAME kill_switch COMMAND test_kill_switch)
set_tests_properties(kill_switch PROPERTIES TIMEOUT 120)

add_executable(test_feed_adapter tests/test_feed_adapter.cpp)
target_link_libraries(test_feed_adapter PRIVATE hft_iface)
add_test(NAME feed_adapter COMMAND test_feed_adapter)
add_executable(test_gap_injection tests/test_gap_injection.cpp)
target_link_libraries(test_gap_injection PRIVATE hft_iface)
add_test(NAME gap_injection COMMAND test_gap_injection)

add_executable(test_market_maker tests/test_market_maker.cpp)
target_link_libraries(test_market_maker PRIVATE hft_iface)
add_test(NAME market_maker COMMAND test_market_maker)

add_executable(test_live_multicast tests/test_live_multicast.cpp)
target_link_libraries(test_live_multicast PRIVATE hft_iface)
add_test(NAME live_multicast COMMAND test_live_multicast)

add_executable(test_live_retransmit tests/test_live_retransmit.cpp)
target_link_libraries(test_live_retransmit PRIVATE hft_iface)
add_test(NAME live_retransmit COMMAND test_live_retransmit)

# Real NASDAQ ITCH 5.0 support: spec-accurate parser + reference book (see BUGS_FOUND.md #15, #16).
add_executable(replay_itch50 tools/replay_itch50.cpp)
target_link_libraries(replay_itch50 PRIVATE hft_iface)

add_executable(test_itch50_oracle tests/test_itch50_oracle.cpp)
target_link_libraries(test_itch50_oracle PRIVATE hft_iface)
target_compile_definitions(test_itch50_oracle PRIVATE
    ITCH50_ORACLE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/itch50_oracle.txt")
add_test(NAME itch50_oracle COMMAND test_itch50_oracle)

add_executable(replay_itch50_match tools/replay_itch50_match.cpp)
target_link_libraries(replay_itch50_match PRIVATE hft_iface)
add_executable(replay_itch50_strategy tools/replay_itch50_strategy.cpp)
target_link_libraries(replay_itch50_strategy PRIVATE hft_iface)
add_test(NAME itch50_strategy_smoke COMMAND replay_itch50_strategy
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/synth_day.itch SYNA)
set_tests_properties(itch50_strategy_smoke PROPERTIES TIMEOUT 60)
add_executable(load_test tools/load_test.cpp)
target_link_libraries(load_test PRIVATE hft_iface)
add_executable(mm_study tools/mm_study.cpp)
target_link_libraries(mm_study PRIVATE hft_iface)
add_test(NAME mm_study_smoke COMMAND mm_study
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/synth_day.itch SYNA)
add_executable(test_load_test tests/test_load_test.cpp)
target_link_libraries(test_load_test PRIVATE hft_iface)
add_test(NAME load_test COMMAND test_load_test)
add_executable(test_mm_study tests/test_mm_study.cpp)
target_link_libraries(test_mm_study PRIVATE hft_iface)
add_test(NAME mm_study COMMAND test_mm_study)
add_executable(test_itch50_match_replay tests/test_itch50_match_replay.cpp)
target_link_libraries(test_itch50_match_replay PRIVATE hft_iface)
add_test(NAME itch50_match_replay COMMAND test_itch50_match_replay)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME itch50_replay_e2e COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/scripts/e2e_itch50.py
        $<TARGET_FILE:replay_itch50> ${CMAKE_CURRENT_SOURCE_DIR}/tests/data)
    add_test(NAME load_test_e2e COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/scripts/e2e_load_test.py
        $<TARGET_FILE:load_test> ${CMAKE_CURRENT_SOURCE_DIR}/tests/data)
    set_tests_properties(load_test_e2e PROPERTIES TIMEOUT 300)
endif()

# Not in ctest — used by CI to prove CHECK is active under Release (-DNDEBUG).
add_executable(test_check_macro_fails tests/test_check_macro_fails.cpp)
target_link_libraries(test_check_macro_fails PRIVATE hft_iface)
