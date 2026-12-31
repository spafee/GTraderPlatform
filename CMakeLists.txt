cmake_minimum_required(VERSION 3.20)
project(GTraderPlatform VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
include(CTest)
find_package(Threads REQUIRED)
option(GTRADER_CTP_CLIENT_ONLY "Build only the offline CTP Trader and MD client libraries" OFF)
option(GTRADER_ORDER_CLIENT "Build the Qt 6 offline Trading API order client" OFF)
if(GTRADER_CTP_CLIENT_ONLY)
  include(cmake/ctp_client.cmake)
  add_subdirectory(applications/client_gateway)
  if(GTRADER_ORDER_CLIENT)
    add_subdirectory(applications/order_client)
  endif()
  return()
endif()
option(GTRADER_MEMORY_SIM_ONLY
  "Build only the offline in-memory execution, local receiver and recovery simulations" OFF)
option(GTRADER_ENABLE_PLUGIN_SHA256 "Enable system SHA-256 for native plugin verification" ON)
set(GTRADER_PLUGIN_SHA256_AVAILABLE OFF)
if(GTRADER_ENABLE_PLUGIN_SHA256)
  if(APPLE)
    include(CheckIncludeFileCXX)
    check_include_file_cxx("CommonCrypto/CommonDigest.h" GTRADER_HAVE_COMMONCRYPTO)
    if(GTRADER_HAVE_COMMONCRYPTO)
      set(GTRADER_PLUGIN_SHA256_AVAILABLE ON)
    endif()
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(OpenSSL QUIET COMPONENTS Crypto)
    if(OpenSSL_Crypto_FOUND)
      set(GTRADER_PLUGIN_SHA256_AVAILABLE ON)
    endif()
  endif()
endif()

option(GTRADER_USE_INSTALLED_RUNTIME
  "Build the platform against an installed Trading Runtime SDK" OFF)
if(GTRADER_USE_INSTALLED_RUNTIME)
  find_package(GTraderRuntime 0.1.0 EXACT CONFIG REQUIRED)
  # Early 0.1.0 previews predate these headers. Never combine an older
  # installed SDK with in-tree Runtime headers to make the build appear valid.
  include(CheckCXXSourceCompiles)
  include(CMakePushCheckState)
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_LIBRARIES GTraderRuntime::runtime)
  unset(GTRADER_INSTALLED_MEMORY_API CACHE)
  check_cxx_source_compiles([=[
    #include <gtrader/runtime/fixed_index_v1.hpp>
    #include <gtrader/runtime/owner_archive_v1.hpp>
    #include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
    int main() {
      using namespace gtrader::runtime;
      const BoundedSpscQueueV1<int> queue(1);
      FixedIndexV1<1> index(1);
      index.warm_next();
      FixedIndexV1<7,true> references(1);
      references.warm_next();
      AsyncArchiveWorkerV1 worker;
      worker.request_stop();
      ArchiveDiagnosticV1 diagnostic;
      // Link the exact SDK overload, including the progress cursor.
      const auto probe=detail::write_archive_v1({}, {}, 0, {}, {}, diagnostic, &worker, ArchiveBatchV1::Snapshot);
      JournalCrc32V1 cumulative;
      VerifiedFileCutV1 prefix{};
      const auto scan=detail::read_confirmed_range_v1({}, {}, 0, 0, 0, {}, diagnostic, cumulative, prefix);
      return scan || queue.peek(0).value || !index.insert({1},0) || probe.seal.has_value();
    }
  ]=] GTRADER_INSTALLED_MEMORY_API)
  if(NOT GTRADER_MEMORY_SIM_ONLY)
    unset(GTRADER_INSTALLED_JOURNAL_COMPARE CACHE)
    check_cxx_source_compiles([=[
      #include <gtrader/runtime/journal_file_io_v1.hpp>
      int main() {
        using namespace gtrader::runtime;
        return journal_compare_range_v1(-1,0,{},{}).status==JournalCompareStatusV1::Equal;
      }
    ]=] GTRADER_INSTALLED_JOURNAL_COMPARE)
  endif()
  cmake_pop_check_state()
  if(NOT GTRADER_INSTALLED_MEMORY_API)
    message(FATAL_ERROR "Rebuild and install a Runtime SDK with scan_confirmed_ordinal_range_v1, ArchiveBatchV1::Burst and Snapshot, async archive progress, FixedIndexV1::warm_next, strided FixedIndexV1 and BoundedSpscQueueV1::peek")
  endif()
  if(NOT GTRADER_MEMORY_SIM_ONLY AND NOT GTRADER_INSTALLED_JOURNAL_COMPARE)
    message(FATAL_ERROR "Rebuild and install a Runtime SDK with journal_compare_range_v1")
  endif()
else()
  set(GTRADER_RUNTIME_BUILD_TESTS "${BUILD_TESTING}")
  add_subdirectory(runtime)
endif()

# The offline receiver owns its local lease. The remote quorum adapter
# depends on this layer, never the other way around.
add_library(gtrader_receiver_fence_sim STATIC
  runtime/src/simulated_epoch_fence_v1.cpp
  runtime/src/simulated_receiver_prefix_file_v1.cpp)
target_include_directories(gtrader_receiver_fence_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/runtime/internal/include")
target_link_libraries(gtrader_receiver_fence_sim PUBLIC GTraderRuntime::runtime Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_receiver_fence_sim PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

# The quote-to-fill target has no dependency on a storage adapter. Keep
# all callers on the same kernels.
add_library(gtrader_memory_execution_sim STATIC
  applications/strategy_sim/src/in_memory_quote_evaluator_v1.cpp
  applications/strategy_sim/src/quote_message_v1.cpp
  applications/trading_sim/src/preallocated_risk_oms_v1.cpp
  applications/gateway_sim/src/simulated_fill_v1.cpp
  applications/execution_projection/src/in_memory_execution_v1.cpp
  applications/execution_projection/src/memory_reports_v1.cpp
  applications/execution_projection/src/memory_gateway_v1.cpp
  applications/execution_projection/src/counter_strategy_directory_v1.cpp
  applications/execution_projection/src/counter_parent_allocation_v1.cpp
  applications/execution_projection/src/fenced_counter_v1.cpp
  applications/execution_projection/src/simulated_counter_v1.cpp)
target_link_libraries(gtrader_memory_execution_sim PUBLIC
  GTraderRuntime::runtime Threads::Threads)
target_include_directories(gtrader_memory_execution_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/schemas/include")
foreach(domain IN ITEMS execution_projection strategy_sim trading_sim gateway_sim
    execution_ingress execution_facts ems oms risk)
  target_include_directories(gtrader_memory_execution_sim PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/applications/${domain}/include")
endforeach()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_memory_execution_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
if(NOT GTRADER_MEMORY_SIM_ONLY)
  add_subdirectory(applications/trading_api)
  add_subdirectory(applications/market_data_api)
  if(TARGET GTrader::TradingApi AND TARGET GTrader::MdApi)
    add_subdirectory(applications/client_gateway)
  endif()
endif()
if(GTRADER_ORDER_CLIENT)
  add_subdirectory(applications/order_client)
endif()
# Cold receiver admission is separate from the memory-only execution target.
add_library(gtrader_leased_counter_sim STATIC
  applications/execution_projection/src/leased_counter_v1.cpp)
target_link_libraries(gtrader_leased_counter_sim PUBLIC
  gtrader_receiver_fence_sim gtrader_memory_execution_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_leased_counter_sim PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
add_library(gtrader_crossing STATIC applications/crossing/src/crossing.cpp)
target_include_directories(gtrader_crossing PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/crossing/include")
target_include_directories(gtrader_crossing PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/schemas/include")
target_link_libraries(gtrader_crossing PUBLIC GTraderRuntime::runtime)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_crossing PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_trade_report_codec STATIC
  applications/execution_ingress/src/trade_report_message_v1.cpp)
target_include_directories(gtrader_trade_report_codec PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_ingress/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_facts/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/schemas/include")
target_link_libraries(gtrader_trade_report_codec PUBLIC GTraderRuntime::runtime)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_trade_report_codec PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_memory_business_sim STATIC
  applications/execution_projection/src/continuous_trading_v1.cpp
  applications/execution_projection/src/memory_settlement_delivery_v1.cpp
  applications/execution_projection/src/memory_archive_relay_v1.cpp
  applications/execution_projection/src/memory_business_group_v1.cpp
  applications/execution_projection/src/memory_business_history_v1.cpp
  applications/execution_projection/src/memory_business_reports_v1.cpp
  applications/execution_projection/src/memory_business_replay_v1.cpp
  applications/execution_projection/src/memory_business_archive_v1.cpp)
target_link_libraries(gtrader_memory_business_sim PUBLIC gtrader_memory_execution_sim gtrader_crossing gtrader_trade_report_codec)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_memory_business_sim PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

if(NOT GTRADER_MEMORY_SIM_ONLY)
  add_executable(gtrader_continuous_sim applications/continuous_sim/main.cpp)
  target_link_libraries(gtrader_continuous_sim PRIVATE gtrader_memory_business_sim)
  add_subdirectory(management/platform)
  if(BUILD_TESTING)
    foreach(item IN ITEMS lifecycle recovery telemetry)
      add_executable(gtrader_${item}_v2_test tests/${item}_v2_test.cpp)
      target_link_libraries(gtrader_${item}_v2_test PRIVATE gtrader_memory_business_sim)
      if(item STREQUAL "telemetry")
        target_sources(gtrader_telemetry_v2_test PRIVATE tests/grc2_owner_allocation_probe.cpp)
      endif()
      if(item STREQUAL "recovery")
        add_dependencies(gtrader_recovery_v2_test gtrader_continuous_sim)
        add_test(NAME recovery_v2 COMMAND gtrader_recovery_v2_test $<TARGET_FILE:gtrader_continuous_sim>)
      else()
        add_test(NAME ${item}_v2 COMMAND gtrader_${item}_v2_test)
      endif()
    endforeach()
    add_test(NAME continuous_service COMMAND gtrader_continuous_sim --run-self-test)
    foreach(item IN ITEMS supervisor storage settlement_continuity daily_restart daily_process_restart counter_budget)
      add_executable(gtrader_${item}_v1_test tests/${item}_v1_test.cpp)
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_memory_business_sim)
      add_test(NAME ${item}_v1 COMMAND gtrader_${item}_v1_test)
    endforeach()
    set_tests_properties(daily_process_restart_v1 PROPERTIES TIMEOUT 60)
    add_executable(gtrader_placement_v1_test tests/placement_v1_test.cpp)
    target_link_libraries(gtrader_placement_v1_test PRIVATE Threads::Threads)
    add_test(NAME placement_v1 COMMAND gtrader_placement_v1_test)
    add_test(NAME continuous_sim COMMAND gtrader_continuous_sim --self-test)
  endif()
endif()
add_library(gtrader_memory_sidecar_sim STATIC
  applications/execution_projection/src/async_memory_writer_v1.cpp
  applications/execution_projection/src/memory_sidecar_v1.cpp)
target_link_libraries(gtrader_memory_sidecar_sim PUBLIC gtrader_memory_execution_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_memory_sidecar_sim PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
# Only cold takeover needs to reconcile local evidence with receiver authority.
add_library(gtrader_counter_recovery_sim STATIC
  applications/execution_projection/src/counter_recovery_v1.cpp)
target_link_libraries(gtrader_counter_recovery_sim PUBLIC gtrader_memory_sidecar_sim
  PRIVATE gtrader_leased_counter_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_counter_recovery_sim PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
# Header-only offline gateways are usable by simulation consumers even
# without tests. Never link a vendor API or load credentials.
foreach(sdk IN ITEMS CTP TAP)
  set(GTRADER_${sdk}_INCLUDE "" CACHE PATH "Directory containing ${sdk} data headers")
  if(GTRADER_${sdk}_INCLUDE)
    add_library(gtrader_${sdk}_counter_sim INTERFACE)
    target_link_libraries(gtrader_${sdk}_counter_sim INTERFACE gtrader_memory_business_sim)
    target_include_directories(gtrader_${sdk}_counter_sim SYSTEM INTERFACE "${GTRADER_${sdk}_INCLUDE}")
    if(BUILD_TESTING)
      set(target gtrader_${sdk}_offline_test)
      add_executable(${target} tests/counter_sdk_v1_test.cpp)
      target_compile_definitions(${target} PRIVATE TEST_${sdk})
      target_link_libraries(${target} PRIVATE gtrader_${sdk}_counter_sim)
      if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
      endif()
      add_test(NAME ${sdk}_offline COMMAND ${target})
    endif()
  endif()
endforeach()
option(GTRADER_TAP_TERMINAL "Build the Qt 6 offline TAP trading terminal" OFF)
if(GTRADER_TAP_TERMINAL)
  if(NOT TARGET gtrader_TAP_counter_sim)
    message(FATAL_ERROR "GTRADER_TAP_TERMINAL needs GTRADER_TAP_INCLUDE")
  endif()
  add_subdirectory(applications/tap_terminal)
endif()
if(BUILD_TESTING)
  if(GTRADER_CTP_INCLUDE)
    add_executable(gtrader_counter_shared_close_v1_test tests/counter_shared_close_v1_test.cpp)
    target_link_libraries(gtrader_counter_shared_close_v1_test PRIVATE gtrader_CTP_counter_sim)
    add_test(NAME counter_shared_close_v1 COMMAND gtrader_counter_shared_close_v1_test)
  endif()
  if(GTRADER_CTP_INCLUDE AND GTRADER_TAP_INCLUDE)
    add_executable(gtrader_five_counters_v1_test tests/counter_routes_v1_test.cpp)
    target_compile_definitions(gtrader_five_counters_v1_test PRIVATE GTRADER_COUNTER_ALL_NATIVE)
    target_link_libraries(gtrader_five_counters_v1_test PRIVATE gtrader_CTP_counter_sim gtrader_TAP_counter_sim)
    add_test(NAME five_counters_v1 COMMAND gtrader_five_counters_v1_test)
    if(TARGET thosttraderapi_se AND GTRADER_TRADER_API_INCLUDE STREQUAL GTRADER_CTP_INCLUDE)
      add_library(uat_client OBJECT tests/uat/client.cpp tests/uat/interactive.cpp)
      set_target_properties(uat_client PROPERTIES CXX_STANDARD 17)
      target_link_libraries(uat_client PRIVATE GTrader::TradingApi)
      add_executable(uat_orders tests/uat/session.cpp)
      target_link_libraries(uat_orders PRIVATE uat_client GTrader::TradingApi
        gtrader_CTP_counter_sim gtrader_TAP_counter_sim)
      add_test(NAME uat_orders COMMAND "${CMAKE_COMMAND}" "-Ddriver=$<TARGET_FILE:uat_orders>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/uat/check.cmake")
      set_tests_properties(uat_orders PROPERTIES TIMEOUT 60)
      if(GTRADER_TAP_TERMINAL)
        add_subdirectory(applications/uat_qt)
      endif()
    endif()
  endif()
  if(NOT GTRADER_MEMORY_SIM_ONLY)
    add_executable(gtrader_counter_clock_v1_test tests/counter_clock_v1_test.cpp)
    target_link_libraries(gtrader_counter_clock_v1_test PRIVATE gtrader_memory_business_sim)
    add_test(NAME counter_clock_v1 COMMAND gtrader_counter_clock_v1_test)
    add_executable(gtrader_counter_routes_load_v1 tests/counter_routes_load_v1.cpp)
    target_link_libraries(gtrader_counter_routes_load_v1 PRIVATE gtrader_memory_business_sim)
    if(GTRADER_CTP_INCLUDE AND GTRADER_TAP_INCLUDE)
      target_compile_definitions(gtrader_counter_routes_load_v1 PRIVATE GTRADER_COUNTER_ALL_NATIVE)
      target_link_libraries(gtrader_counter_routes_load_v1 PRIVATE gtrader_CTP_counter_sim gtrader_TAP_counter_sim)
    endif()
    add_test(NAME counter_routes_load_v1 COMMAND gtrader_counter_routes_load_v1)
    add_test(NAME counter_mixed_load_v1 COMMAND gtrader_counter_routes_load_v1 --mixed)
    add_test(NAME counter_joint_v1 COMMAND gtrader_counter_routes_load_v1 --joint)
    add_test(NAME counter_retention_v1 COMMAND gtrader_counter_routes_load_v1 --retention)
    add_test(NAME counter_amend_load_v1 COMMAND gtrader_counter_routes_load_v1 --amend)
  endif()
  # Optional verification using the locally installed TWS headers and
  # the official CQG descriptor. Neither dependency is in the default build.
  set(GTRADER_IBKR_INCLUDE "" CACHE PATH "IBKR TWS C++ client include directory")
  set(GTRADER_CQG_DESCRIPTOR "" CACHE FILEPATH "CQG WebAPI FileDescriptorSet with imports")
  if(GTRADER_IBKR_INCLUDE)
    add_executable(gtrader_ibkr_tws_v1_test tests/ibkr_tws_v1_test.cpp)
    target_include_directories(gtrader_ibkr_tws_v1_test SYSTEM PRIVATE "${GTRADER_IBKR_INCLUDE}")
    target_link_libraries(gtrader_ibkr_tws_v1_test PRIVATE gtrader_memory_business_sim)
    option(GTRADER_TEST_IBKR_ORDER "Compile the SDK SoftDollarTier.cpp for a local Order preview" OFF)
    if(GTRADER_TEST_IBKR_ORDER)
      target_sources(gtrader_ibkr_tws_v1_test PRIVATE "${GTRADER_IBKR_INCLUDE}/SoftDollarTier.cpp")
      target_compile_definitions(gtrader_ibkr_tws_v1_test PRIVATE GTRADER_TEST_IBKR_ORDER)
    endif()
    add_test(NAME ibkr_tws_v1 COMMAND gtrader_ibkr_tws_v1_test)
  endif()
  if(GTRADER_CQG_DESCRIPTOR)
    find_package(Protobuf CONFIG REQUIRED)
    add_executable(gtrader_CQG_schema_test tests/cqg_webapi_v1_test.cpp)
    target_link_libraries(gtrader_CQG_schema_test PRIVATE gtrader_memory_business_sim protobuf::libprotobuf)
    add_test(NAME CQG_schema COMMAND gtrader_CQG_schema_test "${GTRADER_CQG_DESCRIPTOR}")
  endif()
  foreach(item IN ITEMS counter_contention counter_account_cut counter_amend fix_amend fix_amend_route native_amend counter_journal counter_replay counter_cut counter_routes counter_rotation counter_position_risk counter_guard counter_isolation ibkr_counter cqg_counter fix_frame fix_counter fix_query
      offline_order unified_counter rolling_accounts memory_parallel memory_depth continuous_trading memory_business_group memory_business_trace async_memory_writer memory_generation memory_order_carry memory_reports memory_sidecar protected_backlog simulated_counter fenced_counter leased_counter
      memory_reports_stall memory_sidecar_flow memory_gateway memory_gateway_restart memory_inner_index
      counter_recovery counter_trade_id counter_strategy_directory counter_dense_recovery counter_parent_allocation counter_parent_resume
      memory_index memory_scale compact_quote_history quote_capacity system_config)
    add_executable(gtrader_${item}_v1_test tests/${item}_v1_test.cpp)
    if(item STREQUAL "memory_generation" OR item STREQUAL "memory_order_carry")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_receiver_fence_sim)
    endif()
    if(item MATCHES "^(system_config|memory_generation|memory_business_group)$")
      target_compile_definitions(gtrader_${item}_v1_test PRIVATE
        GTRADER_SYSTEM_CONFIG="${CMAKE_CURRENT_SOURCE_DIR}/config/system.conf")
    endif()
    if(item STREQUAL "counter_contention" AND NOT GTRADER_MEMORY_SIM_ONLY)
      target_compile_definitions(gtrader_counter_contention_v1_test PRIVATE GTRADER_COUNTER_CONTENTION_LOAD)
    endif()
    if(item STREQUAL "native_amend" AND GTRADER_CTP_INCLUDE AND GTRADER_TAP_INCLUDE)
      target_compile_definitions(gtrader_native_amend_v1_test PRIVATE GTRADER_COUNTER_ALL_NATIVE)
      target_link_libraries(gtrader_native_amend_v1_test PRIVATE gtrader_CTP_counter_sim gtrader_TAP_counter_sim)
    elseif(item MATCHES "^(counter_contention|counter_account_cut|counter_amend|fix_amend|fix_amend_route|native_amend|counter_journal|counter_replay|counter_cut|counter_routes|counter_rotation|counter_guard|ibkr_counter|cqg_counter|fix_counter|unified_counter|rolling_accounts|memory_parallel|memory_depth|continuous_trading|memory_business_group|memory_business_trace)$")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_memory_business_sim)
    elseif(item STREQUAL "leased_counter")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_leased_counter_sim)
    elseif(item MATCHES "^(memory_gateway_restart|counter_recovery|counter_dense_recovery|counter_parent_resume)$")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_counter_recovery_sim)
    elseif(item MATCHES "^(async_memory_writer|memory_reports(_stall)?|memory_sidecar(_flow)?|memory_generation|memory_order_carry)$")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_memory_sidecar_sim)
    else()
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_memory_execution_sim)
    endif()
    if(item MATCHES "^(memory_reports_stall|counter_dense_recovery)$")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_leased_counter_sim)
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(gtrader_${item}_v1_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    if(item MATCHES "^(continuous_trading|memory_business_group|memory_business_trace|async_memory_writer|counter_strategy_directory|compact_quote_history|quote_capacity|counter_parent_resume)$" OR
       item MATCHES "^memory_(inner_index|index|scale|reports_stall|sidecar|sidecar_flow)$")
      target_sources(gtrader_${item}_v1_test PRIVATE tests/grc2_owner_allocation_probe.cpp)
    endif()
    add_test(NAME ${item}_v1 COMMAND gtrader_${item}_v1_test)
  endforeach()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Only the offline test observes the real witness and data fsync calls.
    target_compile_definitions(gtrader_memory_sidecar_flow_v1_test PRIVATE GTRADER_TRACE_SIDECAR_SYNC)
    target_link_options(gtrader_memory_sidecar_flow_v1_test PRIVATE "LINKER:--wrap=fsync")
  endif()
  add_executable(gtrader_memory_slot_handoff_v1_test tests/memory_slot_handoff_v1_test.cpp)
  target_link_libraries(gtrader_memory_slot_handoff_v1_test PRIVATE gtrader_counter_recovery_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_memory_slot_handoff_v1_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME memory_slot_handoff_v1 COMMAND gtrader_memory_slot_handoff_v1_test)
  add_test(NAME memory_pooled_scale_v1 COMMAND gtrader_memory_scale_v1_test --pooled)
  add_test(NAME memory_bounded_scale_v1 COMMAND gtrader_memory_scale_v1_test --bounded)
  set_tests_properties(memory_bounded_scale_v1 memory_pooled_scale_v1 memory_reports_stall_v1 memory_gateway_v1 memory_gateway_restart_v1
    memory_scale_v1 counter_recovery_v1 memory_sidecar_flow_v1 PROPERTIES TIMEOUT 30)
  add_executable(gtrader_counter_cold_takeover_v1 tests/counter_cold_takeover_v1.cpp)
  target_link_libraries(gtrader_counter_cold_takeover_v1 PRIVATE gtrader_counter_recovery_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_counter_cold_takeover_v1 PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()
  if(GTRADER_MEMORY_SIM_ONLY)
    # Never report a complete simulation suite after silently omitting takeover.
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
  else()
    find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
  endif()
  if(Python3_Interpreter_FOUND)
    if(TARGET gtrader_continuous_sim)
      add_test(NAME daily_controller COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/daily_controller_test.py" $<TARGET_FILE:gtrader_continuous_sim>)
      foreach(item IN ITEMS daily_groups daily_rolling daily_failover)
        add_test(NAME ${item} COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/${item}_test.py" $<TARGET_FILE:gtrader_continuous_sim>)
      endforeach()
      set_tests_properties(daily_controller daily_groups daily_rolling daily_failover PROPERTIES TIMEOUT 90)
      add_test(NAME daily_rolling_history COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/daily_rolling_test.py" $<TARGET_FILE:gtrader_continuous_sim> --history)
      set_tests_properties(daily_rolling_history PROPERTIES TIMEOUT 240)
    endif()
    if(TARGET gtrader_counter_clock_v1_test)
      add_test(NAME counter_amend_trace_v1 COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_amend_trace_v1_test.py"
        "$<TARGET_FILE:gtrader_counter_routes_load_v1>")
      add_test(NAME counter_mixed_trace_v1 COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_mixed_trace_v1_test.py"
        "$<TARGET_FILE:gtrader_counter_routes_load_v1>")
      add_test(NAME counter_clock_comparison COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_clock_comparison_test.py")
      add_test(NAME counter_acceptance_evidence COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_counter_acceptance_test.py")
    endif()
    add_test(NAME daily_soak_guard COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/daily_soak_guard_test.py")
    # Only the repository includes archived drills and their independent readers.
    if(NOT GTRADER_MEMORY_SIM_ONLY)
      add_test(NAME recorded_host_loss COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/recorded_host_loss_test.py")
    endif()
    add_test(NAME host_loss_evidence COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/host_loss_evidence_test.py")
    add_test(NAME offline_sidecar_limits COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/offline_sidecar_limits_test.py")
    add_test(NAME sidecar_sync_parser COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/sidecar_sync_parser_test.py"
      "$<TARGET_FILE:gtrader_memory_sidecar_flow_v1_test>")
    set_tests_properties(sidecar_sync_parser PROPERTIES TIMEOUT 30)
    add_test(NAME counter_host_loss_v1
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_host_loss_v1_test.py"
              "$<TARGET_FILE:gtrader_counter_cold_takeover_v1>" "$<TARGET_FILE:gtrader_fenced_counter_v1_test>")
    set_tests_properties(counter_host_loss_v1 PROPERTIES TIMEOUT 60)
    add_test(NAME counter_live_takeover_v1
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_live_takeover_v1_test.py"
              "$<TARGET_FILE:gtrader_counter_cold_takeover_v1>" "$<TARGET_FILE:gtrader_fenced_counter_v1_test>")
    set_tests_properties(counter_live_takeover_v1 PROPERTIES TIMEOUT 60)
    add_test(NAME counter_cold_takeover_v1
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_cold_takeover_v1_test.py"
              "$<TARGET_FILE:gtrader_counter_cold_takeover_v1>")
    add_test(NAME counter_decimal_takeover_v1
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_cold_takeover_v1_test.py"
              "$<TARGET_FILE:gtrader_counter_cold_takeover_v1>" --decimal)
    add_test(NAME counter_strategy_takeover_v1
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_strategy_takeover_v1_test.py"
              "$<TARGET_FILE:gtrader_counter_cold_takeover_v1>")
    add_test(NAME counter_allocation_takeover_v1
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_allocation_takeover_v1_test.py"
              "$<TARGET_FILE:gtrader_counter_cold_takeover_v1>")
    add_test(NAME counter_dense_allocation_takeover_v1
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/counter_allocation_takeover_v1_test.py"
              "$<TARGET_FILE:gtrader_counter_cold_takeover_v1>" --dense)
    set_tests_properties(counter_cold_takeover_v1 counter_decimal_takeover_v1 counter_strategy_takeover_v1
      counter_allocation_takeover_v1 counter_dense_allocation_takeover_v1 PROPERTIES TIMEOUT 60)
  endif()
  add_executable(gtrader_in_memory_execution_v1_test tests/in_memory_execution_v1_test.cpp)
  target_link_libraries(gtrader_in_memory_execution_v1_test PRIVATE gtrader_memory_execution_sim)
  add_test(NAME in_memory_execution_v1 COMMAND gtrader_in_memory_execution_v1_test)
  add_test(NAME memory_business_dependencies_v1
    COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
      "-DLIBRARY=$<TARGET_FILE:gtrader_memory_business_sim>"
      "-DPROGRAM=$<TARGET_FILE:gtrader_memory_business_group_v1_test>"
      "-DLINKS=$<TARGET_PROPERTY:gtrader_memory_business_sim,LINK_LIBRARIES>"
      "-DINTERFACE=$<TARGET_PROPERTY:gtrader_memory_business_sim,INTERFACE_LINK_LIBRARIES>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/memory_business_dependencies.cmake")
  add_test(NAME in_memory_execution_dependencies_v1
    COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
      "-DLIBRARY=$<TARGET_FILE:gtrader_memory_execution_sim>"
      "-DPROGRAM=$<TARGET_FILE:gtrader_in_memory_execution_v1_test>"
      "-DCORE_LINKS=$<TARGET_PROPERTY:gtrader_memory_execution_sim,LINK_LIBRARIES>"
      "-DCORE_INTERFACE=$<TARGET_PROPERTY:gtrader_memory_execution_sim,INTERFACE_LINK_LIBRARIES>"
      "-DPROGRAM_LINKS=$<TARGET_PROPERTY:gtrader_in_memory_execution_v1_test,LINK_LIBRARIES>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/in_memory_execution_dependencies.cmake")
  foreach(scenario IN ITEMS slot-crash slot-crash-unwritten slot-crash-twice)
    add_test(NAME recovery_${scenario} COMMAND gtrader_memory_sidecar_flow_v1_test --${scenario})
    set_tests_properties(recovery_${scenario} PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
  endforeach()
  add_test(NAME memory_sidecar_dependencies_v1
    COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
      "-DLIBRARY=$<TARGET_FILE:gtrader_memory_sidecar_sim>"
      "-DPROGRAM=$<TARGET_FILE:gtrader_memory_sidecar_flow_v1_test>"
      "-DWRITER_LINKS=$<TARGET_PROPERTY:gtrader_memory_sidecar_sim,LINK_LIBRARIES>"
      "-DWRITER_INTERFACE=$<TARGET_PROPERTY:gtrader_memory_sidecar_sim,INTERFACE_LINK_LIBRARIES>"
      "-DPROGRAM_LINKS=$<TARGET_PROPERTY:gtrader_memory_sidecar_flow_v1_test,LINK_LIBRARIES>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/memory_sidecar_dependencies.cmake")

  foreach(item IN ITEMS simulated_receiver_lease simulated_epoch_fence)
    add_executable(gtrader_${item}_v1_test tests/${item}_v1_test.cpp)
    target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_receiver_fence_sim)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(gtrader_${item}_v1_test PRIVATE -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
    endif()
    add_test(NAME ${item}_v1 COMMAND gtrader_${item}_v1_test)
  endforeach()
endif()

# Enable the cross-domain test once the source Runtime provides replay.
# Isolated consumers must explicitly opt in with a compatible installed SDK.
set(owner_replay_default OFF)
if(NOT GTRADER_USE_INSTALLED_RUNTIME AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include/gtrader/runtime/owner_replay_v1.hpp")
  set(owner_replay_default ON)
endif()
option(GTRADER_TEST_OWNER_REPLAY "Exercise the optional owner replay SDK with memory execution" "${owner_replay_default}")
if(BUILD_TESTING AND GTRADER_TEST_OWNER_REPLAY)
  add_executable(gtrader_memory_owner_replay_v1_test tests/memory_owner_replay_v1_test.cpp)
  target_link_libraries(gtrader_memory_owner_replay_v1_test PRIVATE gtrader_memory_sidecar_sim)
  add_test(NAME memory_owner_replay_v1 COMMAND gtrader_memory_owner_replay_v1_test)
endif()

if(GTRADER_MEMORY_SIM_ONLY)
  return()
endif()

find_package(CURL REQUIRED)
add_library(gtrader_contracts INTERFACE)
target_include_directories(gtrader_contracts INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/schemas/include")
target_link_libraries(gtrader_contracts INTERFACE GTraderRuntime::runtime)

add_library(gtrader_runtime_fence STATIC
  runtime/src/retirement_publication_fence.cpp)
target_include_directories(gtrader_runtime_fence PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/runtime/internal/include")
target_link_libraries(gtrader_runtime_fence PUBLIC Threads::Threads)
target_link_libraries(gtrader_contracts INTERFACE gtrader_runtime_fence)

add_library(gtrader_fencing_sim STATIC
  runtime/src/simulated_quorum_fence_v1.cpp
  runtime/src/simulated_quorum_identity_file_v1.cpp
  runtime/src/simulated_etcd_gateway_txn_v1.cpp)
target_include_directories(gtrader_fencing_sim PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
target_link_libraries(gtrader_fencing_sim PUBLIC gtrader_receiver_fence_sim)
target_link_libraries(gtrader_fencing_sim PRIVATE CURL::libcurl)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_fencing_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
add_subdirectory(examples/remote_fencing_sim)

add_library(gtrader_trading_sim STATIC
  applications/trading_sim/src/async_risk_oms_journal_v1.cpp
  applications/trading_sim/src/async_risk_oms_journal_worker_v1.cpp
  applications/trading_sim/src/grc2_causal_frame_v1.cpp
  applications/trading_sim/src/grc2_causal_journal_v1.cpp
  applications/trading_sim/src/grc2_source_witness_v1.cpp
  applications/trading_sim/src/grc2_transition_anchor_v1.cpp
  applications/trading_sim/src/commit_gate_v1.cpp)
target_include_directories(gtrader_trading_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/trading_sim/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/risk/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/oms/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_facts/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_ingress/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_flow/include")
target_link_libraries(gtrader_trading_sim PUBLIC
  gtrader_memory_execution_sim
  gtrader_contracts Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_trading_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_market_reference STATIC
  applications/market_reference/src/durable_market_reference_v1.cpp
  applications/market_reference/src/advisory_plugin_v1.cpp)
target_include_directories(gtrader_market_reference PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/market_reference/include")
target_link_libraries(gtrader_market_reference PUBLIC gtrader_contracts)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_market_reference PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_execution_fact_ledger STATIC
  applications/execution_facts/src/fact_ledger.cpp)
target_include_directories(gtrader_execution_fact_ledger PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_facts/include")
target_link_libraries(gtrader_execution_fact_ledger PUBLIC
  gtrader_contracts Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_execution_fact_ledger PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_execution_ingress STATIC
  applications/execution_ingress/src/ingress_journal.cpp
  applications/execution_ingress/src/durable_correction_journal_v2.cpp
  applications/execution_ingress/src/async_ingress_worker_v1.cpp)
target_include_directories(gtrader_execution_ingress PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_ingress/include")
target_link_libraries(gtrader_execution_ingress PUBLIC
  gtrader_trade_report_codec gtrader_execution_fact_ledger PRIVATE GTraderRuntime::runtime)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_execution_ingress PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_fenced_ingress_sim STATIC
  applications/ingress_fencing_sim/src/fenced_ingress_simulation_v1.cpp)
target_include_directories(gtrader_fenced_ingress_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/ingress_fencing_sim/include")
target_link_libraries(gtrader_fenced_ingress_sim PUBLIC
  gtrader_fencing_sim gtrader_execution_ingress)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_fenced_ingress_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_execution_flow STATIC
  applications/execution_flow/src/confirmed_pair.cpp
  applications/execution_flow/src/durable_correction_recovery_v2.cpp
  applications/execution_flow/src/durable_pair_recovery.cpp
  applications/execution_flow/src/internal_pair_route_v1.cpp
  applications/execution_flow/src/source_registry.cpp)
target_sources(gtrader_execution_flow PRIVATE
  applications/execution_flow/src/source_manifest.cpp
  applications/execution_flow/src/active_source_prefix_cut_v1.cpp
  applications/execution_flow/src/historical_fact_archive_v1.cpp)
target_sources(gtrader_execution_flow PRIVATE
  applications/execution_flow/src/legacy_pair_quarantine_v1.cpp
  applications/execution_flow/src/legacy_pair_migration_v1.cpp)
target_sources(gtrader_execution_flow PRIVATE
  applications/execution_flow/src/retired_lineage_proof_v1.cpp)
target_sources(gtrader_execution_flow PRIVATE
  applications/execution_flow/src/materialized_baseline_format_v1.cpp)
target_sources(gtrader_execution_flow PRIVATE
  applications/execution_flow/src/cumulative_baseline_format_v2.cpp)
target_include_directories(gtrader_execution_flow PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_flow/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/oms/include")
target_link_libraries(gtrader_execution_flow PUBLIC
  gtrader_crossing gtrader_execution_ingress)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_execution_flow PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_oms_durable STATIC
  applications/oms/src/durable_reservation_ledger.cpp)
target_include_directories(gtrader_oms_durable PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/oms/include")
target_include_directories(gtrader_oms_durable PRIVATE applications/legacy_archive/oms/include)
target_link_libraries(gtrader_oms_durable PUBLIC gtrader_contracts
  PRIVATE GTraderRuntime::runtime)
target_link_libraries(gtrader_execution_flow PUBLIC gtrader_oms_durable)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_oms_durable PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_position_projection STATIC
  applications/position_projection/src/position_delta_projection.cpp
  applications/position_projection/src/position_delta_projection_v2.cpp
  applications/position_projection/src/durable_position_checkpoint_v1.cpp)
target_sources(gtrader_position_projection PRIVATE
  applications/position_projection/src/durable_position_checkpoint_v2.cpp)
target_include_directories(gtrader_position_projection PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/position_projection/include")
target_link_libraries(gtrader_position_projection PUBLIC
  gtrader_execution_ingress gtrader_execution_flow)
add_library(gtrader_settlement_handoff STATIC
  applications/settlement_handoff/src/settlement_handoff_v1.cpp)
target_include_directories(gtrader_settlement_handoff PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/settlement_handoff/include")
target_link_libraries(gtrader_settlement_handoff PUBLIC
  gtrader_position_projection gtrader_trading_sim PRIVATE
  gtrader_execution_projection_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_settlement_handoff PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_position_projection PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_risk_sim STATIC
  applications/risk/src/quantity_risk_ledger_v1.cpp
  applications/risk/src/durable_quantity_risk_ledger_v1.cpp
  applications/risk/src/external_fill_reconciler_v1.cpp
  applications/risk/src/external_cancel_reconciler_v1.cpp
  applications/risk/src/external_correction_reconciler_v1.cpp
  applications/risk/src/durable_risk_consumer_checkpoint_v1.cpp)
target_include_directories(gtrader_risk_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/risk/include")
target_link_libraries(gtrader_risk_sim PUBLIC
  gtrader_contracts gtrader_execution_flow)
add_library(gtrader_crossing_recovery STATIC
  applications/crossing_recovery/src/joint_economic_handoff_v1.cpp)
target_include_directories(gtrader_crossing_recovery PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/crossing_recovery/include")
target_link_libraries(gtrader_crossing_recovery PUBLIC
  gtrader_risk_sim gtrader_settlement_handoff)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_crossing_recovery PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_risk_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_ems_sim STATIC
  applications/ems/src/route_planner_v1.cpp
  applications/ems/src/gateway_claim_queue_v1.cpp)
target_include_directories(gtrader_ems_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/ems/include")
target_link_libraries(gtrader_ems_sim PUBLIC
  gtrader_risk_sim gtrader_oms_durable gtrader_execution_flow
  gtrader_market_reference gtrader_strategy_sim gtrader_trading_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_ems_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_gateway_sim STATIC
  applications/gateway_sim/src/async_simulated_gateway_v1.cpp
  applications/gateway_sim/src/simulated_terminal_candidate_v1.cpp
  applications/gateway_sim/src/simulated_producer_epoch_v1.cpp)
target_include_directories(gtrader_gateway_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/gateway_sim/include")
target_link_libraries(gtrader_gateway_sim PUBLIC
  gtrader_memory_execution_sim
  gtrader_ems_sim gtrader_execution_ingress)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_gateway_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_execution_projection_sim STATIC
  applications/execution_projection/src/ingress_projection_bridge_v1.cpp
  applications/execution_projection/src/owned_ingress_bridge_v1.cpp
  applications/execution_projection/src/durable_cancel_verifier_factory_v1.cpp)
target_include_directories(gtrader_execution_projection_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_projection/include")
target_link_libraries(gtrader_execution_projection_sim PUBLIC
  gtrader_memory_execution_sim
  gtrader_gateway_sim gtrader_execution_ingress gtrader_execution_flow
  gtrader_trading_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_execution_projection_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_source_retirement_sim STATIC
  applications/source_retirement/src/retirement_readiness_v1.cpp
  applications/source_retirement/src/retirement_transition_v1.cpp
  applications/source_retirement/src/retirement_history_v1.cpp
  applications/source_retirement/src/successor_manifest_v1.cpp
  applications/source_retirement/src/current_retirement_view_v1.cpp)
target_sources(gtrader_source_retirement_sim PRIVATE
  applications/source_retirement/src/materialized_baseline_v1.cpp)
target_sources(gtrader_source_retirement_sim PRIVATE
  applications/source_retirement/src/cumulative_materialized_baseline_v2.cpp)
target_include_directories(gtrader_source_retirement_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/source_retirement/include")
target_link_libraries(gtrader_source_retirement_sim PUBLIC
  gtrader_gateway_sim gtrader_position_projection gtrader_risk_sim)
add_library(gtrader_strategy_sim STATIC
  applications/strategy_sim/src/quote_intent_v1.cpp
  applications/strategy_sim/src/quote_signal_plugin_v1.cpp
  applications/strategy_sim/src/common_quote_signal_plugin_v1.cpp
  applications/strategy_sim/src/durable_common_plugin_decision_v1.cpp
  applications/strategy_sim/src/common_plugin_route_evidence_v1.cpp
  applications/strategy_sim/src/common_plugin_rollback_fence_v1.cpp
  applications/strategy_sim/src/durable_quote_decision_v1.cpp
  applications/strategy_sim/src/promoted_decision_pair_v1.cpp
  applications/strategy_sim/src/strategy_quote_event_loop_v1.cpp)
target_include_directories(gtrader_strategy_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
target_link_libraries(gtrader_strategy_sim PUBLIC
  gtrader_memory_execution_sim
  gtrader_contracts gtrader_market_reference
  PRIVATE ${CMAKE_DL_LIBS})
if(GTRADER_PLUGIN_SHA256_AVAILABLE)
  target_compile_definitions(gtrader_strategy_sim PRIVATE
    GTRADER_PLUGIN_SHA256_AVAILABLE)
endif()
add_library(gtrader_strategy_rollout_ledger STATIC
  applications/strategy_sim/src/durable_rollout_policy_v1.cpp
  applications/strategy_sim/src/durable_rollout_approval_v1.cpp
  applications/strategy_sim/src/durable_plugin_decision_v1.cpp
  applications/strategy_sim/src/common_plugin_decision_format_v1.cpp)
target_include_directories(gtrader_strategy_rollout_ledger PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
target_link_libraries(gtrader_strategy_rollout_ledger PUBLIC
  GTraderRuntime::runtime gtrader_contracts)
target_link_libraries(gtrader_strategy_sim PRIVATE gtrader_strategy_rollout_ledger)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_strategy_rollout_ledger PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
add_executable(gtrader_quote_plugin_helper_v1
  applications/strategy_sim/src/quote_signal_plugin_helper_v1.cpp)
add_library(gtrader_quote_plugin_sha256 STATIC
  applications/strategy_sim/src/quote_signal_sha256_v1.cpp)
target_include_directories(gtrader_quote_plugin_sha256 PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
if(GTRADER_PLUGIN_SHA256_AVAILABLE)
  target_compile_definitions(gtrader_quote_plugin_sha256 PRIVATE
    GTRADER_PLUGIN_SHA256_AVAILABLE)
  target_compile_definitions(gtrader_quote_plugin_helper_v1 PRIVATE
    GTRADER_PLUGIN_SHA256_AVAILABLE)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(gtrader_quote_plugin_sha256 PRIVATE OpenSSL::Crypto)
  endif()
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_quote_plugin_sha256 PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
target_include_directories(gtrader_quote_plugin_helper_v1 PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
target_compile_features(gtrader_quote_plugin_helper_v1 PRIVATE cxx_std_20)
target_link_libraries(gtrader_quote_plugin_helper_v1 PRIVATE
  gtrader_quote_plugin_sha256 ${CMAKE_DL_LIBS})
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_quote_plugin_helper_v1 PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_strategy_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_source_retirement_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

# Keep archive and historical simulation adapters out of the trading build.
# Independent business libraries remain available to SDK consumers.
if(NOT BUILD_TESTING)
  set_target_properties(gtrader_trading_sim gtrader_ems_sim gtrader_gateway_sim
    gtrader_execution_projection_sim gtrader_settlement_handoff
    gtrader_crossing_recovery gtrader_source_retirement_sim
    gtrader_risk_sim gtrader_oms_durable gtrader_execution_ingress gtrader_execution_flow
    gtrader_position_projection gtrader_fenced_ingress_sim gtrader_execution_fact_ledger
    gtrader_strategy_sim gtrader_market_reference gtrader_strategy_rollout_ledger
    PROPERTIES EXCLUDE_FROM_ALL TRUE)
endif()
if(BUILD_TESTING)
  add_executable(gtrader_trade_report_wire_test tests/trade_report_wire_test.cpp)
  target_link_libraries(gtrader_trade_report_wire_test PRIVATE gtrader_execution_ingress)
  add_test(NAME trade_report_wire COMMAND gtrader_trade_report_wire_test)
  # Compile-check only. No probe workload or host configuration in CI.
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_test(NAME offline_wake_observer_syntax COMMAND "${CMAKE_CXX_COMPILER}"
      -std=c++20 -fsyntax-only "${CMAKE_CURRENT_SOURCE_DIR}/tools/offline_wake_observer.cpp")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      foreach(probe IN ITEMS cpu_share kernel_pacing mirror_pacer mirror_sink scheduler sink_pressure)
        add_test(NAME offline_${probe}_syntax COMMAND "${CMAKE_CXX_COMPILER}"
          -x c -std=gnu99 -fsyntax-only "${CMAKE_CURRENT_SOURCE_DIR}/tools/offline_${probe}.c")
      endforeach()
    endif()
  endif()
  add_executable(gtrader_grc2_causal_frame_v1_test
    tests/grc2_causal_frame_v1_test.cpp)
  target_link_libraries(gtrader_grc2_causal_frame_v1_test PRIVATE
    gtrader_trading_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_grc2_causal_frame_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME grc2_causal_frame_v1
    COMMAND gtrader_grc2_causal_frame_v1_test)
  add_executable(gtrader_grc2_causal_journal_v1_test
    tests/grc2_causal_journal_v1_test.cpp)
  target_link_libraries(gtrader_grc2_causal_journal_v1_test PRIVATE
    gtrader_trading_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_grc2_causal_journal_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME grc2_causal_journal_v1
    COMMAND gtrader_grc2_causal_journal_v1_test)
  add_executable(gtrader_grc2_transition_anchor_v1_test
    tests/grc2_transition_anchor_v1_test.cpp)
  target_link_libraries(gtrader_grc2_transition_anchor_v1_test PRIVATE
    gtrader_trading_sim ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_grc2_transition_anchor_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME grc2_transition_anchor_v1
    COMMAND gtrader_grc2_transition_anchor_v1_test)
  add_executable(gtrader_cancel_owner_credential_v1_test
    tests/cancel_owner_credential_v1_test.cpp)
  target_link_libraries(gtrader_cancel_owner_credential_v1_test PRIVATE
    gtrader_execution_projection_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_cancel_owner_credential_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME cancel_owner_credential_v1
    COMMAND gtrader_cancel_owner_credential_v1_test)
  add_test(NAME cancel_owner_durable_credential_v1
    COMMAND gtrader_cancel_owner_credential_v1_test --durable)
  add_test(NAME cancel_owner_durable_resume_v1
    COMMAND gtrader_cancel_owner_credential_v1_test --durable-resume)
  add_test(NAME cancel_owner_unauthorized_v1
    COMMAND gtrader_cancel_owner_credential_v1_test --unauthorized)
  add_test(NAME cancel_owner_wrong_order_scope_v1
    COMMAND gtrader_cancel_owner_credential_v1_test --wrong-order-scope)
  add_executable(gtrader_owned_ingress_bridge_v1_test
    tests/owned_ingress_bridge_v1_test.cpp)
  target_link_libraries(gtrader_owned_ingress_bridge_v1_test PRIVATE
    gtrader_execution_projection_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_owned_ingress_bridge_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME owned_ingress_bridge_v1
    COMMAND gtrader_owned_ingress_bridge_v1_test)
  add_library(gtrader_market_reference_small_capacity STATIC
    applications/market_reference/src/durable_market_reference_v1.cpp)
  target_include_directories(gtrader_market_reference_small_capacity PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/applications/market_reference/include")
  target_link_libraries(gtrader_market_reference_small_capacity PUBLIC
    gtrader_contracts)
  target_compile_definitions(gtrader_market_reference_small_capacity PRIVATE
    GTRADER_MARKET_REFERENCE_TEST_MAX_BYTES=1024)
  add_executable(gtrader_market_reference_capacity_test
    tests/market_reference_capacity_test.cpp)
  target_link_libraries(gtrader_market_reference_capacity_test PRIVATE
    gtrader_market_reference_small_capacity)
  add_test(NAME market_reference_capacity_v1
    COMMAND gtrader_market_reference_capacity_test)

  add_executable(gtrader_durable_market_reference_v1_test
    tests/durable_market_reference_v1_test.cpp)
  target_link_libraries(gtrader_durable_market_reference_v1_test PRIVATE
    gtrader_market_reference)
  add_test(NAME durable_market_reference_v1
    COMMAND gtrader_durable_market_reference_v1_test)

  add_executable(gtrader_source_retirement_transition_test
    tests/source_retirement_transition_test.cpp)
  target_link_libraries(gtrader_source_retirement_transition_test PRIVATE
    gtrader_source_retirement_sim)
  add_test(NAME source_retirement_transition_v1
    COMMAND gtrader_source_retirement_transition_test)
  add_executable(gtrader_source_retirement_readiness_test
    tests/source_retirement_readiness_test.cpp)
  target_link_libraries(gtrader_source_retirement_readiness_test PRIVATE
    gtrader_source_retirement_sim)
  add_test(NAME source_retirement_readiness_v1
    COMMAND gtrader_source_retirement_readiness_test)
  add_executable(gtrader_current_retirement_view_test
    tests/current_retirement_view_v1_test.cpp)
  target_link_libraries(gtrader_current_retirement_view_test PRIVATE
    gtrader_source_retirement_sim ${CMAKE_DL_LIBS})
  add_test(NAME current_retirement_view_v1
    COMMAND gtrader_current_retirement_view_test)
  add_test(NAME retirement_position_artifact_binding
    COMMAND gtrader_current_retirement_view_test --late-replacement)
  add_executable(gtrader_cumulative_baseline_format_v2_test
    tests/cumulative_baseline_format_v2_test.cpp)
  target_link_libraries(gtrader_cumulative_baseline_format_v2_test PRIVATE
    gtrader_source_retirement_sim ${CMAKE_DL_LIBS})
  add_executable(gtrader_baseline_refresh_window_v1_test
    tests/baseline_refresh_window_v1_test.cpp)
  target_link_libraries(gtrader_baseline_refresh_window_v1_test PRIVATE gtrader_runtime_fence)
  add_test(NAME baseline_refresh_window_v1 COMMAND gtrader_baseline_refresh_window_v1_test)
  # These tests deliberately request conflicting windows for this OS user.
  # Keep unrelated baseline fixtures outside the pair of coordinated processes.
  set_tests_properties(baseline_refresh_window_v1 PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
  add_test(NAME cumulative_baseline_format_v2
    COMMAND gtrader_cumulative_baseline_format_v2_test)
  add_test(NAME cumulative_baseline_v9_reservation
    COMMAND gtrader_cumulative_baseline_format_v2_test --v9)
  add_test(NAME cumulative_retirement_artifact_binding
    COMMAND gtrader_cumulative_baseline_format_v2_test --late-replacement)
endif()

if(BUILD_TESTING)
  add_executable(gtrader_risk_correction_liability_test
    tests/risk_correction_liability_test.cpp)
  target_link_libraries(gtrader_risk_correction_liability_test PRIVATE
    gtrader_risk_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_risk_correction_liability_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME risk_correction_liability_v1
    COMMAND gtrader_risk_correction_liability_test)

  add_executable(gtrader_simulated_producer_close_test
    tests/simulated_producer_close_test.cpp)
  target_link_libraries(gtrader_simulated_producer_close_test PRIVATE
    gtrader_gateway_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_simulated_producer_close_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME simulated_producer_close_v1
    COMMAND gtrader_simulated_producer_close_test)

  add_executable(gtrader_simulated_terminal_candidate_test
    tests/simulated_terminal_candidate_test.cpp)
  target_link_libraries(gtrader_simulated_terminal_candidate_test PRIVATE
    gtrader_gateway_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_simulated_terminal_candidate_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME simulated_terminal_candidate_v1
    COMMAND gtrader_simulated_terminal_candidate_test)

  add_executable(gtrader_cancel_reconciler_v1_test
    tests/cancel_reconciler_v1_test.cpp)
  target_link_libraries(gtrader_cancel_reconciler_v1_test PRIVATE
    gtrader_ems_sim gtrader_risk_sim gtrader_execution_flow)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_cancel_reconciler_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME cancel_reconciler_v1
    COMMAND gtrader_cancel_reconciler_v1_test)

  add_executable(gtrader_risk_cancel_liability_test
    tests/risk_cancel_liability_test.cpp)
  target_link_libraries(gtrader_risk_cancel_liability_test PRIVATE
    gtrader_risk_sim gtrader_execution_flow)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_risk_cancel_liability_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME risk_cancel_liability_v1
    COMMAND gtrader_risk_cancel_liability_test)

  add_executable(gtrader_execution_cancel_ingress_test
    tests/execution_cancel_ingress_test.cpp)
  target_link_libraries(gtrader_execution_cancel_ingress_test PRIVATE
    gtrader_execution_ingress)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_execution_cancel_ingress_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME execution_cancel_ingress_v1
    COMMAND gtrader_execution_cancel_ingress_test)

  add_executable(gtrader_offline_risk_route_test
    tests/offline_risk_route_test.cpp)
  target_link_libraries(gtrader_offline_risk_route_test PRIVATE
    gtrader_gateway_sim gtrader_position_projection)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_offline_risk_route_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME offline_risk_route_v1
    COMMAND gtrader_offline_risk_route_test)

  # Wire compatibility for archived settlement evidence only. No WAL or sender.
  add_library(gtrader_legacy_archive STATIC
    applications/legacy_archive/src/gro2_frame_v1.cpp
    applications/legacy_archive/src/crossing_route_owner_v1.cpp)
  target_link_libraries(gtrader_legacy_archive PUBLIC GTraderRuntime::runtime)
  target_include_directories(gtrader_legacy_archive PUBLIC applications/legacy_archive/include)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_legacy_archive PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_executable(gtrader_crossing_route_owner_v1_test
    tests/crossing_route_owner_v1_test.cpp)
  target_link_libraries(gtrader_crossing_route_owner_v1_test PRIVATE
    gtrader_legacy_archive)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_crossing_route_owner_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME crossing_route_owner_v1
    COMMAND gtrader_crossing_route_owner_v1_test)

  add_executable(gtrader_archive_frame_v1_test
    tests/gro2_frame_v1_test.cpp)
  target_link_libraries(gtrader_archive_frame_v1_test PRIVATE gtrader_legacy_archive)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_archive_frame_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME archive_frame_v1 COMMAND gtrader_archive_frame_v1_test)
  add_executable(gtrader_journal_image_compare_v1_test tests/journal_image_compare_v1_test.cpp)
  target_link_libraries(gtrader_journal_image_compare_v1_test PRIVATE gtrader_contracts ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_journal_image_compare_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME journal_image_compare_v1 COMMAND gtrader_journal_image_compare_v1_test)
  set_tests_properties(journal_image_compare_v1 PROPERTIES TIMEOUT 30)
  add_executable(gtrader_gateway_claim_queue_v1_test
    tests/gateway_claim_queue_v1_test.cpp)
  target_link_libraries(gtrader_gateway_claim_queue_v1_test PRIVATE
    gtrader_ems_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gateway_claim_queue_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gateway_claim_queue_v1 COMMAND gtrader_gateway_claim_queue_v1_test)
  add_executable(gtrader_crossing_external_residual_test
    tests/crossing_external_residual_test.cpp)
  target_include_directories(gtrader_crossing_external_residual_test PRIVATE applications/legacy_archive/oms/include)
  target_link_libraries(gtrader_crossing_external_residual_test PRIVATE
    gtrader_gateway_sim gtrader_position_projection
    gtrader_settlement_handoff gtrader_crossing_recovery)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_crossing_external_residual_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME crossing_external_residual_v1
    COMMAND gtrader_crossing_external_residual_test)
  add_test(NAME crossing_migrated_residual_v1
    COMMAND gtrader_crossing_external_residual_test migrated)
  add_test(NAME crossing_migrated_shared_residual_v1
    COMMAND gtrader_crossing_external_residual_test migrated-shared-source)

  add_executable(gtrader_durable_risk_journal_v1_test
    tests/durable_risk_journal_v1_test.cpp)
  target_link_libraries(gtrader_durable_risk_journal_v1_test PRIVATE
    gtrader_risk_sim gtrader_execution_flow gtrader_settlement_handoff)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_durable_risk_journal_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME durable_risk_journal_v1
    COMMAND gtrader_durable_risk_journal_v1_test)

  add_executable(gtrader_durable_risk_correction_test
    tests/durable_risk_correction_test.cpp)
  target_link_libraries(gtrader_durable_risk_correction_test PRIVATE
    gtrader_risk_sim gtrader_execution_flow ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_durable_risk_correction_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME durable_risk_correction_v1
    COMMAND gtrader_durable_risk_correction_test)

  add_executable(gtrader_external_correction_reconciler_test
    tests/external_correction_reconciler_test.cpp)
  target_link_libraries(gtrader_external_correction_reconciler_test PRIVATE
    gtrader_risk_sim gtrader_execution_flow)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_external_correction_reconciler_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME external_correction_reconciler_v1
    COMMAND gtrader_external_correction_reconciler_test)
  add_executable(gtrader_risk_consumer_checkpoint_test
    tests/risk_consumer_checkpoint_test.cpp)
  target_link_libraries(gtrader_risk_consumer_checkpoint_test PRIVATE
    gtrader_source_retirement_sim)
  add_test(NAME risk_consumer_checkpoint_v1
    COMMAND gtrader_risk_consumer_checkpoint_test)
  add_test(NAME verified_file_cut_cross_domain_contract_v1
    COMMAND gtrader_risk_consumer_checkpoint_test)
  add_executable(gtrader_risk_correction_combined_acceptance_test
    tests/risk_correction_combined_acceptance_test.cpp)
  target_link_libraries(gtrader_risk_correction_combined_acceptance_test PRIVATE
    gtrader_gateway_sim gtrader_ems_sim gtrader_settlement_handoff
    gtrader_risk_sim)

  add_test(NAME risk_correction_combined_acceptance_v1
    COMMAND gtrader_risk_correction_combined_acceptance_test)
  add_executable(gtrader_settlement_handoff_v1_test
    tests/settlement_handoff_v1_test.cpp)
  target_link_libraries(gtrader_settlement_handoff_v1_test PRIVATE
    gtrader_settlement_handoff)
  add_test(NAME settlement_handoff_v1
    COMMAND gtrader_settlement_handoff_v1_test)
  add_executable(gtrader_settlement_inbox_v1_test
    tests/settlement_inbox_v1_test.cpp
    applications/legacy_archive/src/durable_settlement_inbox_v1.cpp)
  target_link_libraries(gtrader_settlement_inbox_v1_test PRIVATE
    gtrader_settlement_handoff gtrader_execution_projection_sim gtrader_legacy_archive)
  add_test(NAME settlement_inbox_v1
    COMMAND gtrader_settlement_inbox_v1_test)
  add_executable(gtrader_strategy_intent_v1_test
    tests/strategy_intent_v1_test.cpp)
  target_link_libraries(gtrader_strategy_intent_v1_test PRIVATE
    gtrader_strategy_sim)
  add_test(NAME strategy_intent_v1
    COMMAND gtrader_strategy_intent_v1_test)
  add_executable(gtrader_strategy_quote_message_v1_test
    tests/strategy_quote_message_v1_test.cpp)
  target_link_libraries(gtrader_strategy_quote_message_v1_test PRIVATE
    gtrader_strategy_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_quote_message_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME strategy_quote_message_v1 COMMAND gtrader_strategy_quote_message_v1_test)
  add_executable(gtrader_market_reference_v1_test
    tests/market_reference_v1_test.cpp)
  target_link_libraries(gtrader_market_reference_v1_test PRIVATE
    gtrader_contracts)
  add_test(NAME market_reference_v1
    COMMAND gtrader_market_reference_v1_test)
  add_executable(gtrader_durable_quote_decision_v1_test
    tests/durable_quote_decision_v1_test.cpp)
  target_link_libraries(gtrader_durable_quote_decision_v1_test PRIVATE
    gtrader_strategy_sim ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_durable_quote_decision_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME durable_quote_decision_v1
    COMMAND gtrader_durable_quote_decision_v1_test)
  add_executable(gtrader_strategy_quote_event_loop_v1_test
    tests/strategy_quote_event_loop_v1_test.cpp)
  target_link_libraries(gtrader_strategy_quote_event_loop_v1_test PRIVATE
    gtrader_strategy_sim ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_quote_event_loop_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME strategy_quote_event_loop_v1
    COMMAND gtrader_strategy_quote_event_loop_v1_test)
  enable_language(C)
  foreach(variant IN ITEMS matching inverted wrong_abi short_table bad_signal no_symbol
      query_crash query_hang eval_crash eval_hang malformed_output early_close
      replace_self)
    if(variant STREQUAL "matching")
      set(plugin_library_type SHARED)
    else()
      set(plugin_library_type MODULE)
    endif()
    add_library(gtrader_quote_plugin_${variant} ${plugin_library_type}
      tests/fixtures/quote_signal_plugin.c)
    target_include_directories(gtrader_quote_plugin_${variant} PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
    target_compile_features(gtrader_quote_plugin_${variant} PRIVATE c_std_99)
    target_compile_definitions(gtrader_quote_plugin_${variant} PRIVATE "FIXTURE_${variant}")
    if(variant STREQUAL "replace_self")
      target_link_libraries(gtrader_quote_plugin_${variant} PRIVATE ${CMAKE_DL_LIBS})
    endif()
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(gtrader_quote_plugin_${variant} PRIVATE
        -Wall -Wextra -Wpedantic -Werror)
    endif()
  endforeach()
  add_library(gtrader_quote_plugin_inherited MODULE tests/fixtures/quote_signal_dependency.c)
  target_include_directories(gtrader_quote_plugin_inherited PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
  target_compile_features(gtrader_quote_plugin_inherited PRIVATE c_std_99)
  target_link_libraries(gtrader_quote_plugin_inherited PRIVATE gtrader_quote_plugin_matching)
  if(GTRADER_PLUGIN_SHA256_AVAILABLE)
    add_library(gtrader_common_quote_plugin_fixture MODULE
      tests/fixtures/common_quote_signal_plugin_v1.cpp)
    add_library(gtrader_common_quote_bad_signal_fixture MODULE
      tests/fixtures/common_quote_signal_plugin_v1.cpp)
    add_executable(gtrader_durable_common_plugin_deployment_v1_test
      tests/durable_common_plugin_deployment_v1_test.cpp)
    target_link_libraries(gtrader_durable_common_plugin_deployment_v1_test
      PRIVATE gtrader_strategy_sim gtrader_quote_plugin_sha256 gtrader_memory_business_sim)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(gtrader_durable_common_plugin_deployment_v1_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    target_compile_definitions(gtrader_common_quote_bad_signal_fixture PRIVATE
      COMMON_QUOTE_BAD_SIGNAL)
    target_include_directories(gtrader_common_quote_plugin_fixture PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
    target_include_directories(gtrader_common_quote_bad_signal_fixture PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
    target_link_libraries(gtrader_common_quote_plugin_fixture PRIVATE
      GTraderRuntime::runtime)
    target_link_libraries(gtrader_common_quote_bad_signal_fixture PRIVATE
      GTraderRuntime::runtime)
    if(TARGET gtrader_plugin_helper_v1)
      set(common_plugin_helper_path "$<TARGET_FILE:gtrader_plugin_helper_v1>")
    else()
      set(common_plugin_helper_path "${GTraderRuntime_PLUGIN_HELPER_V1}")
    endif()
    add_executable(gtrader_strategy_common_quote_plugin_v1_test
      tests/strategy_common_quote_plugin_v1_test.cpp)
    target_link_libraries(gtrader_strategy_common_quote_plugin_v1_test PRIVATE
      gtrader_strategy_sim gtrader_quote_plugin_sha256)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(gtrader_strategy_common_quote_plugin_v1_test PRIVATE
        -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
    endif()
    add_test(NAME strategy_common_quote_plugin_v1
      COMMAND gtrader_strategy_common_quote_plugin_v1_test
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>
        $<TARGET_FILE:gtrader_common_quote_plugin_fixture>
        "${common_plugin_helper_path}"
        $<TARGET_FILE:gtrader_common_quote_bad_signal_fixture>)
    add_library(gtrader_reference_advisory_fixture MODULE
      tests/fixtures/reference_advisory_plugin_v1.cpp)
    target_include_directories(gtrader_reference_advisory_fixture PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/applications/market_reference/include")
    target_link_libraries(gtrader_reference_advisory_fixture PRIVATE
      GTraderRuntime::runtime)
    add_executable(gtrader_market_reference_advisory_plugin_v1_test
      tests/market_reference_advisory_plugin_v1_test.cpp)
    target_link_libraries(gtrader_market_reference_advisory_plugin_v1_test PRIVATE
      gtrader_market_reference gtrader_quote_plugin_sha256)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(gtrader_market_reference_advisory_plugin_v1_test PRIVATE
        -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
    endif()
    add_test(NAME market_reference_advisory_plugin_v1
      COMMAND gtrader_market_reference_advisory_plugin_v1_test
        $<TARGET_FILE:gtrader_reference_advisory_fixture>
        "${common_plugin_helper_path}"
        $<TARGET_FILE:gtrader_common_quote_plugin_fixture>)
    if(APPLE)
      # Concurrent cold module loads can exhaust the bounded helper deadline
      # inside dyld. Run these success-path fixtures without other CTest jobs.
      set_tests_properties(strategy_common_quote_plugin_v1
        market_reference_advisory_plugin_v1 PROPERTIES RUN_SERIAL TRUE)
    endif()
  endif()
  add_executable(gtrader_strategy_quote_plugin_v1_test tests/strategy_quote_plugin_v1_test.cpp)
  target_link_libraries(gtrader_strategy_quote_plugin_v1_test PRIVATE
    gtrader_strategy_sim gtrader_quote_plugin_sha256)
  if(GTRADER_PLUGIN_SHA256_AVAILABLE)
    target_compile_definitions(gtrader_strategy_quote_plugin_v1_test PRIVATE
      GTRADER_PLUGIN_SHA256_AVAILABLE)
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_quote_plugin_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_dependencies(gtrader_strategy_quote_plugin_v1_test
    gtrader_quote_plugin_matching gtrader_quote_plugin_inverted
    gtrader_quote_plugin_wrong_abi gtrader_quote_plugin_short_table
    gtrader_quote_plugin_bad_signal gtrader_quote_plugin_no_symbol
    gtrader_quote_plugin_inherited gtrader_quote_plugin_helper_v1
    gtrader_quote_plugin_query_crash gtrader_quote_plugin_query_hang
    gtrader_quote_plugin_eval_crash gtrader_quote_plugin_eval_hang
    gtrader_quote_plugin_malformed_output gtrader_quote_plugin_early_close
    gtrader_quote_plugin_replace_self)
  add_test(NAME strategy_quote_plugin_v1
    COMMAND gtrader_strategy_quote_plugin_v1_test
      $<TARGET_FILE:gtrader_quote_plugin_matching>
      $<TARGET_FILE:gtrader_quote_plugin_inverted>
      $<TARGET_FILE:gtrader_quote_plugin_wrong_abi>
      $<TARGET_FILE:gtrader_quote_plugin_short_table>
      $<TARGET_FILE:gtrader_quote_plugin_bad_signal>
      $<TARGET_FILE:gtrader_quote_plugin_no_symbol>
      $<TARGET_FILE:gtrader_quote_plugin_inherited>
      $<TARGET_FILE:gtrader_quote_plugin_helper_v1>
      $<TARGET_FILE:gtrader_quote_plugin_query_crash>
      $<TARGET_FILE:gtrader_quote_plugin_query_hang>
      $<TARGET_FILE:gtrader_quote_plugin_eval_crash>
      $<TARGET_FILE:gtrader_quote_plugin_eval_hang>
      $<TARGET_FILE:gtrader_quote_plugin_malformed_output>
      $<TARGET_FILE:gtrader_quote_plugin_early_close>
      $<TARGET_FILE:gtrader_quote_plugin_replace_self>)
  # Successful helper invocations have a bounded runtime deadline; avoid
  # unrelated parallel CTest load making this integration test flaky.
  set_tests_properties(strategy_quote_plugin_v1 PROPERTIES RUN_SERIAL TRUE)
  add_executable(gtrader_strategy_rollout_ledger_v1_test
    tests/strategy_rollout_ledger_v1_test.cpp)
  target_link_libraries(gtrader_strategy_rollout_ledger_v1_test PRIVATE
    gtrader_strategy_rollout_ledger)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_rollout_ledger_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME strategy_rollout_ledger_v1
    COMMAND gtrader_strategy_rollout_ledger_v1_test)
  add_executable(gtrader_strategy_plugin_decision_journal_v1_test
    tests/strategy_plugin_decision_journal_v1_test.cpp)
  target_link_libraries(gtrader_strategy_plugin_decision_journal_v1_test PRIVATE
    gtrader_strategy_rollout_ledger)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_plugin_decision_journal_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME strategy_plugin_decision_journal_v1
    COMMAND gtrader_strategy_plugin_decision_journal_v1_test)
  add_executable(gtrader_common_plugin_decision_format_v1_test
    tests/common_plugin_decision_format_v1_test.cpp)
  target_link_libraries(gtrader_common_plugin_decision_format_v1_test PRIVATE
    gtrader_strategy_rollout_ledger)
  add_test(NAME common_plugin_decision_format_v1
    COMMAND gtrader_common_plugin_decision_format_v1_test)
  add_executable(gtrader_durable_common_plugin_decision_v1_test
    tests/durable_common_plugin_decision_v1_test.cpp)
  target_link_libraries(gtrader_durable_common_plugin_decision_v1_test PRIVATE
    gtrader_strategy_sim)
  add_test(NAME durable_common_plugin_decision_v1
    COMMAND gtrader_durable_common_plugin_decision_v1_test)
  add_executable(gtrader_common_plugin_rollback_fence_v1_test
    tests/common_plugin_rollback_fence_v1_test.cpp)
  target_link_libraries(gtrader_common_plugin_rollback_fence_v1_test PRIVATE
    gtrader_strategy_sim)
  add_test(NAME common_plugin_rollback_fence_v1
    COMMAND gtrader_common_plugin_rollback_fence_v1_test)
  add_executable(gtrader_strategy_plugin_decision_derivation_v1_test
    tests/strategy_plugin_decision_derivation_v1_test.cpp)
  target_link_libraries(gtrader_strategy_plugin_decision_derivation_v1_test PRIVATE
    gtrader_strategy_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_plugin_decision_derivation_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME strategy_plugin_decision_derivation_v1
    COMMAND gtrader_strategy_plugin_decision_derivation_v1_test)
  add_executable(gtrader_strategy_rollout_approval_v1_test
    tests/strategy_rollout_approval_v1_test.cpp)
  target_link_libraries(gtrader_strategy_rollout_approval_v1_test PRIVATE
    gtrader_strategy_rollout_ledger)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_rollout_approval_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME strategy_rollout_approval_v1
    COMMAND gtrader_strategy_rollout_approval_v1_test)
  add_executable(gtrader_strategy_quote_rollout_v1_test
    tests/strategy_quote_rollout_v1_test.cpp)
  target_link_libraries(gtrader_strategy_quote_rollout_v1_test PRIVATE
    gtrader_strategy_sim gtrader_strategy_rollout_ledger gtrader_quote_plugin_sha256)
  if(GTRADER_PLUGIN_SHA256_AVAILABLE)
    target_compile_definitions(gtrader_strategy_quote_rollout_v1_test PRIVATE
      GTRADER_PLUGIN_SHA256_AVAILABLE)
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_quote_rollout_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_dependencies(gtrader_strategy_quote_rollout_v1_test
    gtrader_quote_plugin_inverted gtrader_quote_plugin_helper_v1
    gtrader_quote_plugin_matching gtrader_quote_plugin_bad_signal)
  add_test(NAME strategy_quote_rollout_v1
    COMMAND gtrader_strategy_quote_rollout_v1_test
      $<TARGET_FILE:gtrader_quote_plugin_inverted>
      $<TARGET_FILE:gtrader_quote_plugin_helper_v1>
      $<TARGET_FILE:gtrader_quote_plugin_matching>
      $<TARGET_FILE:gtrader_quote_plugin_bad_signal>)
  if(APPLE)
    # Cold plugin loading can consume the helper deadline during parallel tests.
    set_tests_properties(strategy_quote_rollout_v1 PROPERTIES RUN_SERIAL TRUE)
  endif()
  add_executable(gtrader_spsc_migration_benchmark
    tests/spsc_migration_benchmark.cpp)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_spsc_migration_benchmark PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_library(gtrader_strategy_small_capacity STATIC
    applications/strategy_sim/src/quote_intent_v1.cpp
    applications/strategy_sim/src/durable_quote_decision_v1.cpp)
  target_include_directories(gtrader_strategy_small_capacity PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/applications/strategy_sim/include")
  target_link_libraries(gtrader_strategy_small_capacity PUBLIC
    gtrader_memory_execution_sim
    gtrader_contracts gtrader_market_reference)
  target_compile_definitions(gtrader_strategy_small_capacity PRIVATE
    GTRADER_GQD_MAX_BYTES=552)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_strategy_small_capacity PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_executable(gtrader_quote_decision_capacity_test
    tests/quote_decision_capacity_test.cpp)
  target_link_libraries(gtrader_quote_decision_capacity_test PRIVATE
    gtrader_strategy_small_capacity)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_quote_decision_capacity_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME quote_decision_capacity_v1
    COMMAND gtrader_quote_decision_capacity_test)

  add_executable(gtrader_durable_risk_fsync_fault_test
    tests/durable_risk_fsync_fault_test.cpp)
  target_link_libraries(gtrader_durable_risk_fsync_fault_test PRIVATE
    gtrader_risk_sim gtrader_execution_flow ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_durable_risk_fsync_fault_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME durable_risk_fsync_fault
    COMMAND gtrader_durable_risk_fsync_fault_test)

  add_executable(gtrader_crossing_test tests/crossing_test.cpp)
  target_link_libraries(gtrader_crossing_test PRIVATE gtrader_crossing)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_crossing_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    # Use asserts in Release too: the tests rely on runtime assertions.
    target_compile_options(gtrader_crossing_test PRIVATE -UNDEBUG)
  endif()
  add_test(NAME crossing_contract_v1 COMMAND gtrader_crossing_test)
endif()

# OMS reservation simulation: in-memory only; must not drive live exchange orders.
if(BUILD_TESTING)
  add_executable(gtrader_oms_reservation_test tests/oms_reservation_test.cpp)
  target_include_directories(gtrader_oms_reservation_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/applications/oms/include")
  target_link_libraries(gtrader_oms_reservation_test PRIVATE
    Threads::Threads gtrader_contracts)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_oms_reservation_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME oms_reservation_v1 COMMAND gtrader_oms_reservation_test)

  add_executable(gtrader_execution_fact_ledger_test
    tests/execution_fact_ledger_test.cpp)
  target_link_libraries(gtrader_execution_fact_ledger_test PRIVATE
    gtrader_execution_fact_ledger Threads::Threads)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_execution_fact_ledger_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME execution_fact_ledger_v1 COMMAND gtrader_execution_fact_ledger_test)

  add_executable(gtrader_execution_ingress_journal_test
    tests/execution_ingress_journal_test.cpp)
  add_executable(gtrader_ingress_classified_prefix_cut_v1_test
    tests/ingress_classified_prefix_cut_v1_test.cpp)
  target_link_libraries(gtrader_ingress_classified_prefix_cut_v1_test PRIVATE
    gtrader_execution_ingress ${CMAKE_DL_LIBS})
  add_test(NAME ingress_classified_prefix_cut_v1
    COMMAND gtrader_ingress_classified_prefix_cut_v1_test)
  target_link_libraries(gtrader_execution_ingress_journal_test PRIVATE
    gtrader_execution_ingress)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_execution_ingress_journal_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME execution_ingress_journal_v1
    COMMAND gtrader_execution_ingress_journal_test)

  add_executable(gtrader_execution_flow_test tests/execution_flow_test.cpp)
  add_executable(gtrader_historical_fact_archive_v1_test
    tests/historical_fact_archive_v1_test.cpp)
  target_link_libraries(gtrader_historical_fact_archive_v1_test PRIVATE
    gtrader_execution_flow)
  add_test(NAME historical_fact_archive_v1
    COMMAND gtrader_historical_fact_archive_v1_test)
  add_executable(gtrader_legacy_pair_quarantine_v1_test
    tests/legacy_pair_quarantine_v1_test.cpp)
  target_link_libraries(gtrader_legacy_pair_quarantine_v1_test PRIVATE
    gtrader_execution_flow)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_legacy_pair_quarantine_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME legacy_pair_quarantine_v1
    COMMAND gtrader_legacy_pair_quarantine_v1_test)
  add_executable(gtrader_active_source_prefix_cut_v1_test
    tests/active_source_prefix_cut_v1_test.cpp)
  target_link_libraries(gtrader_active_source_prefix_cut_v1_test PRIVATE
    gtrader_execution_flow)
  add_test(NAME active_source_prefix_cut_v1
    COMMAND gtrader_active_source_prefix_cut_v1_test)
  target_include_directories(gtrader_execution_flow_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/applications/oms/include")
  target_link_libraries(gtrader_execution_flow_test PRIVATE
    gtrader_ems_sim gtrader_crossing_recovery)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_execution_flow_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME simulated_execution_flow_v1 COMMAND gtrader_execution_flow_test)

  add_executable(gtrader_oms_durable_test tests/oms_durable_test.cpp)
  target_include_directories(gtrader_oms_durable_test PRIVATE applications/legacy_archive/oms/include)
  target_link_libraries(gtrader_oms_durable_test PRIVATE gtrader_execution_flow)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_oms_durable_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME oms_durable_commands_v1 COMMAND gtrader_oms_durable_test)

  add_executable(gtrader_oms_recovery_fsync_fault_test tests/oms_recovery_fsync_fault_test.cpp)
  target_link_libraries(gtrader_oms_recovery_fsync_fault_test PRIVATE
    gtrader_oms_durable ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_oms_recovery_fsync_fault_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME oms_recovery_fsync_fault_v1 COMMAND gtrader_oms_recovery_fsync_fault_test)

  add_executable(gtrader_oms_scoped_identity_compat_test
    tests/oms_scoped_identity_compat_test.cpp)
  target_link_libraries(gtrader_oms_scoped_identity_compat_test PRIVATE
    gtrader_oms_durable)
  target_compile_definitions(gtrader_oms_scoped_identity_compat_test PRIVATE
    "GTRADER_OMJ_OLD_CONFLICT_FIXTURE=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/omj1_scoped_internal_collision_v5.wal\"")
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_oms_scoped_identity_compat_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME oms_scoped_identity_compat_v1
    COMMAND gtrader_oms_scoped_identity_compat_test)

  add_executable(gtrader_cross_journal_recovery_test
    tests/cross_journal_recovery_test.cpp)
  target_link_libraries(gtrader_cross_journal_recovery_test PRIVATE
    gtrader_position_projection ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_cross_journal_recovery_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME cross_journal_recovery_v1
    COMMAND gtrader_cross_journal_recovery_test)
  if(GTRADER_TEST_OWNER_REPLAY)
    add_executable(gtrader_position_owner_replay_v1_test tests/position_owner_replay_v1_test.cpp)
    target_link_libraries(gtrader_position_owner_replay_v1_test PRIVATE gtrader_position_projection)
    add_test(NAME position_owner_replay_v1 COMMAND gtrader_position_owner_replay_v1_test)
  endif()
  add_executable(gtrader_position_delta_projection_test
    tests/position_delta_projection_test.cpp)
  target_link_libraries(gtrader_position_delta_projection_test PRIVATE
    gtrader_position_projection)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_position_delta_projection_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME position_delta_projection_v1
    COMMAND gtrader_position_delta_projection_test)

  add_executable(gtrader_execution_correction_v2_test
    tests/execution_correction_v2_test.cpp)
  target_link_libraries(gtrader_execution_correction_v2_test PRIVATE
    gtrader_position_projection ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_execution_correction_v2_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME execution_correction_v2
    COMMAND gtrader_execution_correction_v2_test)

  add_executable(gtrader_correction_recovery_v2_test
    tests/correction_recovery_v2_test.cpp)
  target_link_libraries(gtrader_correction_recovery_v2_test PRIVATE
    gtrader_position_projection ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_correction_recovery_v2_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME correction_recovery_v2
    COMMAND gtrader_correction_recovery_v2_test)

  add_executable(gtrader_multi_source_correction_projection_test
    tests/multi_source_correction_projection_test.cpp)
  target_link_libraries(gtrader_multi_source_correction_projection_test PRIVATE
    gtrader_position_projection)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_multi_source_correction_projection_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME multi_source_correction_projection_v2
    COMMAND gtrader_multi_source_correction_projection_test)

  add_executable(gtrader_position_checkpoint_v1_test
    tests/position_checkpoint_v1_test.cpp)
  target_link_libraries(gtrader_position_checkpoint_v1_test PRIVATE
    gtrader_position_projection)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_position_checkpoint_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME position_checkpoint_v1
    COMMAND gtrader_position_checkpoint_v1_test)

  add_executable(gtrader_position_checkpoint_fsync_fault_test
    tests/position_checkpoint_fsync_fault_test.cpp)
  target_link_libraries(gtrader_position_checkpoint_fsync_fault_test PRIVATE
    gtrader_position_projection ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_position_checkpoint_fsync_fault_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME position_checkpoint_fsync_fault
    COMMAND gtrader_position_checkpoint_fsync_fault_test)

  add_executable(gtrader_cross_partition_recovery_test
    tests/cross_partition_recovery_test.cpp)
  target_link_libraries(gtrader_cross_partition_recovery_test PRIVATE
    gtrader_position_projection)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_cross_partition_recovery_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME cross_partition_recovery_v2
    COMMAND gtrader_cross_partition_recovery_test)
  add_executable(gtrader_source_registry_fsync_test
    tests/source_registry_fsync_test.cpp)
  target_link_libraries(gtrader_source_registry_fsync_test PRIVATE
    gtrader_execution_flow ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_source_registry_fsync_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME source_registry_fsync_fault
    COMMAND gtrader_source_registry_fsync_test)
  add_executable(gtrader_source_registry_cut_test
    tests/source_registry_cut_test.cpp)
  target_link_libraries(gtrader_source_registry_cut_test PRIVATE
    gtrader_execution_flow)
  add_test(NAME source_registry_cut_v1
    COMMAND gtrader_source_registry_cut_test)
  add_executable(gtrader_ingress_correction_classification_test
    tests/ingress_correction_classification_test.cpp)
  target_link_libraries(gtrader_ingress_correction_classification_test PRIVATE
    gtrader_execution_ingress ${CMAKE_DL_LIBS})
  add_test(NAME ingress_correction_classification_v1
    COMMAND gtrader_ingress_correction_classification_test)

  add_executable(gtrader_position_cross_source_correction_test
    tests/position_cross_source_correction_test.cpp)
  target_link_libraries(gtrader_position_cross_source_correction_test PRIVATE
    gtrader_position_projection gtrader_execution_flow)
  add_test(NAME position_cross_source_correction_v2
    COMMAND gtrader_position_cross_source_correction_test)
  add_executable(gtrader_source_manifest_fsync_test
    tests/source_manifest_fsync_test.cpp)
  target_link_libraries(gtrader_source_manifest_fsync_test PRIVATE
    gtrader_execution_flow ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_source_manifest_fsync_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME source_manifest_fsync_fault
    COMMAND gtrader_source_manifest_fsync_test)
  add_executable(gtrader_source_generation_transition_test
    tests/source_generation_transition_test.cpp)
  target_link_libraries(gtrader_source_generation_transition_test PRIVATE
    gtrader_position_projection)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_source_generation_transition_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME source_generation_transition_v1
    COMMAND gtrader_source_generation_transition_test)
  add_executable(gtrader_ingress_fsync_fault_test
    tests/execution_ingress_fsync_fault_test.cpp)
  target_link_libraries(gtrader_ingress_fsync_fault_test PRIVATE
    gtrader_execution_ingress ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_ingress_fsync_fault_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME execution_ingress_fsync_fault
    COMMAND gtrader_ingress_fsync_fault_test)

  add_executable(gtrader_async_ingress_worker_v1_test
    tests/async_ingress_worker_v1_test.cpp)
  target_link_libraries(gtrader_async_ingress_worker_v1_test PRIVATE
    gtrader_execution_ingress)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_async_ingress_worker_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME async_ingress_worker_v1
    COMMAND gtrader_async_ingress_worker_v1_test)

  add_executable(gtrader_durable_cancel_worker_composition_test
    tests/durable_cancel_worker_composition_test.cpp)
  target_link_libraries(gtrader_durable_cancel_worker_composition_test PRIVATE
    gtrader_execution_projection_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_durable_cancel_worker_composition_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME durable_cancel_worker_composition_v1
    COMMAND gtrader_durable_cancel_worker_composition_test)

  add_executable(gtrader_preallocated_risk_oms_v1_test
    tests/preallocated_risk_oms_v1_test.cpp)
  target_link_libraries(gtrader_preallocated_risk_oms_v1_test PRIVATE
    gtrader_trading_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_preallocated_risk_oms_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME preallocated_risk_oms_v1
    COMMAND gtrader_preallocated_risk_oms_v1_test)

  add_executable(gtrader_async_risk_oms_journal_v1_test
    tests/async_risk_oms_journal_v1_test.cpp)
  target_link_libraries(gtrader_async_risk_oms_journal_v1_test PRIVATE
    gtrader_trading_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_async_risk_oms_journal_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME async_risk_oms_journal_v1
    COMMAND gtrader_async_risk_oms_journal_v1_test)

  add_executable(gtrader_commit_gate_v1_test
    tests/commit_gate_v1_test.cpp)
  target_link_libraries(gtrader_commit_gate_v1_test PRIVATE
    gtrader_trading_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_commit_gate_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME commit_gate_v1 COMMAND gtrader_commit_gate_v1_test)

  add_executable(gtrader_simulated_quorum_fence_v1_test
    tests/simulated_quorum_fence_v1_test.cpp)
  target_link_libraries(gtrader_simulated_quorum_fence_v1_test PRIVATE
    gtrader_fencing_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_simulated_quorum_fence_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME simulated_quorum_fence_v1
    COMMAND gtrader_simulated_quorum_fence_v1_test)
  set_tests_properties(simulated_quorum_fence_v1 PROPERTIES SKIP_RETURN_CODE 77)
  add_executable(gtrader_simulated_etcd_gateway_txn_v1_test
    tests/simulated_etcd_gateway_txn_v1_test.cpp)
  target_link_libraries(gtrader_simulated_etcd_gateway_txn_v1_test PRIVATE
    gtrader_fencing_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_simulated_etcd_gateway_txn_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME simulated_etcd_gateway_txn_v1
    COMMAND gtrader_simulated_etcd_gateway_txn_v1_test)
  add_executable(gtrader_manual_etcd_quorum_fence_v1
    tests/manual_etcd_quorum_fence_v1.cpp)
  target_link_libraries(gtrader_manual_etcd_quorum_fence_v1 PRIVATE
    gtrader_fencing_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_manual_etcd_quorum_fence_v1 PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()

  add_executable(gtrader_fenced_ingress_simulation_v1_test
    tests/fenced_ingress_simulation_v1_test.cpp)
  target_link_libraries(gtrader_fenced_ingress_simulation_v1_test PRIVATE
    gtrader_fenced_ingress_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_fenced_ingress_simulation_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME fenced_ingress_simulation_v1
    COMMAND gtrader_fenced_ingress_simulation_v1_test)

  # Run manually against a disposable, mounted filesystem with <=64 MiB capacity.
  add_executable(gtrader_ingress_diskfull_probe
    tests/manual_ingress_diskfull_probe.cpp)
  target_link_libraries(gtrader_ingress_diskfull_probe PRIVATE
    gtrader_execution_ingress)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_ingress_diskfull_probe PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
endif()
