cmake_minimum_required(VERSION 3.20)
project(GTraderPlatform VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
include(CTest)
find_package(Threads REQUIRED)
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
    #include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
    int main() {
      using namespace gtrader::runtime;
      const BoundedSpscQueueV1<int> queue(1);
      FixedIndexV1<1> index(1);
      return queue.peek(0).value || !index.insert({1},0);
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
    message(FATAL_ERROR "Rebuild and install a Runtime SDK with FixedIndexV1 and BoundedSpscQueueV1::peek")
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
# all callers, including the retained reference path, on the same kernels.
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
# Cold receiver admission is separate from the memory-only execution target.
add_library(gtrader_leased_counter_sim STATIC
  applications/execution_projection/src/leased_counter_v1.cpp)
target_link_libraries(gtrader_leased_counter_sim PUBLIC
  gtrader_receiver_fence_sim gtrader_memory_execution_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_leased_counter_sim PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
add_library(gtrader_memory_sidecar_sim STATIC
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
if(BUILD_TESTING)
  foreach(item IN ITEMS memory_generation memory_order_carry memory_reports memory_sidecar protected_backlog simulated_counter fenced_counter leased_counter
      memory_reports_stall memory_sidecar_flow memory_gateway memory_gateway_restart memory_inner_index
      counter_recovery counter_trade_id counter_strategy_directory counter_dense_recovery counter_parent_allocation counter_parent_resume
      memory_index memory_scale compact_quote_history quote_capacity system_config)
    add_executable(gtrader_${item}_v1_test tests/${item}_v1_test.cpp)
    if(item STREQUAL "memory_generation" OR item STREQUAL "memory_order_carry")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_receiver_fence_sim)
    endif()
    if(item STREQUAL "system_config" OR item STREQUAL "memory_generation")
      target_compile_definitions(gtrader_${item}_v1_test PRIVATE
        GTRADER_SYSTEM_CONFIG="${CMAKE_CURRENT_SOURCE_DIR}/config/system.conf")
    endif()
    if(item STREQUAL "leased_counter")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_leased_counter_sim)
    elseif(item MATCHES "^(memory_gateway_restart|counter_recovery|counter_dense_recovery|counter_parent_resume)$")
      target_link_libraries(gtrader_${item}_v1_test PRIVATE gtrader_counter_recovery_sim)
    elseif(item MATCHES "^(memory_reports(_stall)?|memory_sidecar(_flow)?|memory_generation|memory_order_carry)$")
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
    if(item MATCHES "^(counter_strategy_directory|compact_quote_history|quote_capacity|counter_parent_resume)$" OR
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
    if(NOT GTRADER_MEMORY_SIM_ONLY)
      add_test(NAME gro2_incremental_contract COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/gro2_incremental_contract_test.py")
    endif()
    add_test(NAME daily_soak_guard COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/daily_soak_guard_test.py")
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
  add_test(NAME in_memory_execution_dependencies_v1
    COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
      "-DLIBRARY=$<TARGET_FILE:gtrader_memory_execution_sim>"
      "-DPROGRAM=$<TARGET_FILE:gtrader_in_memory_execution_v1_test>"
      "-DCORE_LINKS=$<TARGET_PROPERTY:gtrader_memory_execution_sim,LINK_LIBRARIES>"
      "-DCORE_INTERFACE=$<TARGET_PROPERTY:gtrader_memory_execution_sim,INTERFACE_LINK_LIBRARIES>"
      "-DPROGRAM_LINKS=$<TARGET_PROPERTY:gtrader_in_memory_execution_v1_test,LINK_LIBRARIES>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/in_memory_execution_dependencies.cmake")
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

add_library(gtrader_crossing STATIC applications/crossing/src/crossing.cpp)
target_include_directories(gtrader_crossing PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/crossing/include")
target_link_libraries(gtrader_crossing PUBLIC gtrader_contracts)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_crossing PRIVATE -Wall -Wextra -Wpedantic -Werror)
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
  applications/execution_ingress/src/trade_report_message_v1.cpp
  applications/execution_ingress/src/durable_correction_journal_v2.cpp
  applications/execution_ingress/src/async_ingress_worker_v1.cpp)
target_include_directories(gtrader_execution_ingress PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_ingress/include")
target_link_libraries(gtrader_execution_ingress PUBLIC
  gtrader_execution_fact_ledger PRIVATE GTraderRuntime::runtime)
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
  applications/settlement_handoff/src/durable_settlement_inbox_v1.cpp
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
  gtrader_risk_sim gtrader_settlement_handoff gtrader_ems_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_crossing_recovery PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_risk_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_ems_sim STATIC
  applications/ems/src/async_grc1_outbox_worker_v1.cpp
  applications/ems/src/route_planner_v1.cpp
  applications/ems/src/durable_route_outbox_v1.cpp
  applications/ems/src/crossing_route_owner_v1.cpp
  applications/ems/src/crossing_hold_handoff_v1.cpp
  applications/ems/src/crossing_pair_evidence.cpp
  applications/ems/src/crossing_gro2_route_outbox_v1.cpp
  applications/ems/src/gro2_packed_history_v1.cpp
  applications/ems/src/gro2_frame_v1.cpp
  applications/ems/src/gro2_sealed_store_v1.cpp
  applications/ems/src/gro2_history_reader_v1.cpp
  applications/ems/src/gro2_history_verifier_v1.cpp
  applications/ems/src/gro2_wal_v1.cpp
  applications/ems/src/gro2_process_store_v1.cpp
  applications/ems/src/gro2_quorum_head_v1.cpp
  applications/ems/src/durable_grc1_route_outbox_v1.cpp
  applications/ems/src/gateway_claim_queue_v1.cpp)
target_include_directories(gtrader_ems_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/ems/include")
target_link_libraries(gtrader_ems_sim PUBLIC
  gtrader_risk_sim gtrader_oms_durable gtrader_execution_flow
  gtrader_market_reference gtrader_strategy_sim gtrader_trading_sim)
target_link_libraries(gtrader_ems_sim PRIVATE gtrader_fencing_sim)
option(GTRADER_GRO2_PARALLEL_ACTIVE
  "Experiment with parallel full reads of G2W6 active WAL blocks" OFF)
if(GTRADER_GRO2_PARALLEL_ACTIVE)
  target_compile_definitions(gtrader_ems_sim PRIVATE GTRADER_GRO2_PARALLEL_ACTIVE)
endif()
if(BUILD_TESTING)
  target_compile_definitions(gtrader_ems_sim PRIVATE
    GTRADER_GRO2_IO_METRICS_TESTING)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_ems_sim PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(gtrader_gateway_sim STATIC
  applications/gateway_sim/src/async_simulated_gateway_v1.cpp
  applications/gateway_sim/src/simulated_gateway_v1.cpp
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
  applications/execution_projection/src/owner_causal_execution_loop_v1.cpp
  applications/execution_projection/src/owner_durable_simulation_loop_v1.cpp
  applications/execution_projection/src/owned_ingress_bridge_v1.cpp
  applications/execution_projection/src/grc2_commit_gate_v1.cpp
  applications/execution_projection/src/grc2_route_outbox_v1.cpp
  applications/execution_projection/src/grc2_trade_stream_ingress_v1.cpp
  applications/execution_projection/src/causal_recovery_v1.cpp
  applications/execution_projection/src/partition_storage_owner_v1.cpp
  applications/execution_projection/src/route_storage_monitor_v1.cpp
  applications/execution_projection/src/durable_cancel_verifier_factory_v1.cpp)
target_include_directories(gtrader_execution_projection_sim PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/applications/execution_projection/include")
target_link_libraries(gtrader_execution_projection_sim PUBLIC
  gtrader_memory_execution_sim
  gtrader_gateway_sim gtrader_execution_ingress gtrader_execution_flow
  gtrader_trading_sim)
if(APPLE)
  option(GTRADER_GRO2_PARALLEL_EVIDENCE
    "Experiment with parallel full reads of local evidence on macOS G2W6 owners" OFF)
  if(GTRADER_GRO2_PARALLEL_EVIDENCE)
    target_compile_definitions(gtrader_execution_projection_sim PRIVATE
      GTRADER_GRO2_PARALLEL_EVIDENCE)
  endif()
endif()
if(BUILD_TESTING)
  target_compile_definitions(gtrader_execution_projection_sim PRIVATE
    GTRADER_GRO2_IO_METRICS_TESTING)
endif()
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

if(BUILD_TESTING)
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
  add_executable(gtrader_partition_storage_owner_v1_test
    tests/partition_storage_owner_v1_test.cpp)
  target_link_libraries(gtrader_partition_storage_owner_v1_test PRIVATE
    gtrader_execution_projection_sim ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_partition_storage_owner_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME partition_storage_owner_v1
    COMMAND gtrader_partition_storage_owner_v1_test)
  add_executable(gtrader_grc2_commit_gate_v1_test
    tests/grc2_commit_gate_v1_test.cpp)
  target_link_libraries(gtrader_grc2_commit_gate_v1_test PRIVATE
    gtrader_execution_projection_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_grc2_commit_gate_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME grc2_commit_gate_v1
    COMMAND gtrader_grc2_commit_gate_v1_test)

  add_executable(gtrader_grc2_route_outbox_v1_test
    tests/grc2_route_outbox_v1_test.cpp
    tests/grc2_owner_allocation_probe.cpp)
  target_link_libraries(gtrader_grc2_route_outbox_v1_test PRIVATE
    gtrader_execution_projection_sim gtrader_gateway_sim gtrader_settlement_handoff)
  target_compile_definitions(gtrader_grc2_route_outbox_v1_test PRIVATE
    GTRADER_GRO2_IO_METRICS_TESTING)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_grc2_route_outbox_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME gro2_packed_archive_corruption_v1
    COMMAND gtrader_grc2_route_outbox_v1_test packed-archive-corruption)
  add_test(NAME gro2_large_archive_corruption_v1
    COMMAND gtrader_grc2_route_outbox_v1_test large-archive-corruption)
  set_tests_properties(gro2_packed_archive_corruption_v1 gro2_large_archive_corruption_v1
    PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME grc2_route_outbox_v1
    COMMAND gtrader_grc2_route_outbox_v1_test)
  foreach(transport IN ITEMS unix tcp authenticated-tcp)
    add_test(NAME "grc2_trade_stream_${transport}_v1"
      COMMAND gtrader_grc2_route_outbox_v1_test "${transport}")
  endforeach()
  add_test(NAME owner_causal_execution_loop_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop)
  add_test(NAME in_memory_execution_comparison_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-memory-sidecar)
  add_test(NAME owner_causal_execution_loop_batched_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-batched)
  add_test(NAME trading_application_host_cross_domain_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-hosted)
  add_test(NAME trading_application_host_group_cross_domain_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group)
  add_test(NAME trading_application_host_group_restart_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-restart)
  add_test(NAME trading_application_host_group_execution_recovery_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-execution-recovery)
  add_test(NAME trading_application_host_group_dual_execution_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-dual-execution)
  add_test(NAME trading_application_host_group_dual_recovered_fill_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-dual-recovered-fill)
  add_test(NAME trading_application_host_group_dual_execution_fault_recovery_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-dual-execution-fault-recovery)
  add_test(NAME trading_application_host_group_retained_gro2_recovery_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-retained-gro2-recovery)
  add_test(NAME trading_application_host_group_load_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-load-paused)
  add_test(NAME trading_application_host_group_parallel_execution_load_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-parallel-execution-load)
  add_test(NAME trading_application_host_group_retained_gro2_backpressure_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-retained-gro2-backpressure)
  add_test(NAME trading_application_host_group_process_crash_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-process-crash)
  add_test(NAME trading_application_host_group_rotation_crash_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-rotation-crash)
  set_tests_properties(trading_application_host_group_rotation_crash_v1 PROPERTIES TIMEOUT 120)
  add_test(NAME trading_application_host_group_process_crash_under_load_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-group-process-crash-under-load)
  set_tests_properties(trading_application_host_group_process_crash_v1
    trading_application_host_group_restart_v1
    trading_application_host_group_execution_recovery_v1
    trading_application_host_group_dual_execution_v1
    trading_application_host_group_retained_gro2_backpressure_v1
    trading_application_host_group_retained_gro2_recovery_v1 PROPERTIES TIMEOUT 30)
  add_test(NAME trading_application_host_early_producer_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-hosted-early-producer)
  add_test(NAME trading_application_host_backpressure_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-hosted-backpressure)
  add_test(NAME trading_application_host_execution_fault_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-hosted-execution-fault)
  add_test(NAME owner_causal_execution_loop_revoked_ingress_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-revoked-handoff)
  add_test(NAME owner_causal_execution_loop_recovery_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-recovery)
  if(Python3_Interpreter_FOUND)
    add_test(NAME gro2_owner_reads_v1 COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/gro2_owner_reads_v1_test.py"
      "$<TARGET_FILE:gtrader_grc2_route_outbox_v1_test>")
    set_tests_properties(gro2_owner_reads_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200)
  endif()
  add_test(NAME gro2_worker_auto_rotation_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-auto-rotation)
  add_test(NAME gro2_worker_crash_before_gateway_publish_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-retained-crash-before-gateway)
  set_tests_properties(gro2_worker_crash_before_gateway_publish_v1 PROPERTIES TIMEOUT 30)
  add_test(NAME gro2_tip_crash_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-tip-crash)
  set_tests_properties(gro2_tip_crash_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  foreach(scenario IN ITEMS report loss recovery completion stall)
    add_test(NAME gro2_monitor_${scenario}_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-monitor-${scenario})
    set_tests_properties(gro2_monitor_${scenario}_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  endforeach()
  add_test(NAME gro2_readers_crash_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-readers-crash)
  set_tests_properties(gro2_readers_crash_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  add_test(NAME gro2_local_storage_fault_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-local-storage-fault)
  set_tests_properties(gro2_local_storage_fault_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  if(APPLE)
    add_test(NAME gro2_monitor_checked_rotations_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-soak 2 20 32 41527 packed-varied-checked-monitor)
    set_tests_properties(gro2_monitor_checked_rotations_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    foreach(payload IN ITEMS source replica seal mirror)
      add_test(NAME gro2_monitor_queued_${payload}_v1
        COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-monitor-queued-${payload})
      set_tests_properties(gro2_monitor_queued_${payload}_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    endforeach()
    add_test(NAME gro2_monitor_revoke_offer_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-monitor-revoke-offer)
    set_tests_properties(gro2_monitor_revoke_offer_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME gro2_monitor_check_timeout_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-monitor-check-timeout)
    set_tests_properties(gro2_monitor_check_timeout_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME gro2_monitor_seal_timeout_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-monitor-seal-timeout)
    set_tests_properties(gro2_monitor_seal_timeout_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME gro2_monitor_seal_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-monitor-seal)
    set_tests_properties(gro2_monitor_seal_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME gro2_monitor_event_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-monitor-event)
    set_tests_properties(gro2_monitor_event_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME gro2_tip_event_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-tip-event)
    set_tests_properties(gro2_tip_event_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME gro2_readers_event_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-readers-event)
    set_tests_properties(gro2_readers_event_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME gro2_sealed_event_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-sealed-event)
    set_tests_properties(gro2_sealed_event_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME gro2_protected_payload_fault_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-protected-fault)
    set_tests_properties(gro2_protected_payload_fault_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  endif()
  add_test(NAME gro2_local_owner_crash_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-local-owner-crash)
  set_tests_properties(gro2_local_owner_crash_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  add_test(NAME gro2_process_witness_before_gateway_publish_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-process-witness-before-gateway)
  set_tests_properties(gro2_process_witness_before_gateway_publish_v1
    PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  add_test(NAME causal_settlement_wrong_session_v1
    COMMAND gtrader_grc2_route_outbox_v1_test causal-settlement-wrong-session)
  add_test(NAME causal_settlement_live_qd1_v1
    COMMAND gtrader_grc2_route_outbox_v1_test causal-settlement-live)
  add_test(NAME causal_settlement_live_qd1_restart_v1
    COMMAND gtrader_grc2_route_outbox_v1_test causal-settlement-live-restart)
  add_test(NAME owner_causal_execution_loop_live_qd1_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-live)
  add_test(NAME owner_causal_execution_loop_live_qd1_recovery_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-live-recovery)
  add_test(NAME owner_causal_execution_loop_live_qd1_recovery_replaced_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-live-recovery-replaced)
  add_test(NAME owner_causal_execution_loop_wrong_live_scope_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-wrong-live-scope)
  add_test(NAME owner_causal_execution_loop_wrong_candidate_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-wrong-candidate)
  add_test(NAME owner_causal_execution_loop_wrong_binding_v1
    COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-wrong-binding)
  add_test(NAME live_qd1_grc2_route_v1
    COMMAND gtrader_grc2_route_outbox_v1_test live-candidate)
  add_test(NAME live_qd1_wrong_quote_epoch_v1
    COMMAND gtrader_grc2_route_outbox_v1_test live-candidate-wrong-epoch)
  add_test(NAME live_qd1_replaced_before_claim_v1
    COMMAND gtrader_grc2_route_outbox_v1_test live-candidate-replaced-before-claim)
  add_test(NAME live_qd1_replaced_before_ingress_v1
    COMMAND gtrader_grc2_route_outbox_v1_test live-candidate-replaced-before-ingress)
  add_test(NAME live_qd1_restart_before_claim_v1
    COMMAND gtrader_grc2_route_outbox_v1_test live-candidate-restart-before-claim)
  add_test(NAME live_qd1_restart_after_claim_v1
    COMMAND gtrader_grc2_route_outbox_v1_test live-candidate-restart-after-claim)
  add_test(NAME live_qd1_resume_before_claim_v1
    COMMAND gtrader_grc2_route_outbox_v1_test live-candidate-resume-before-claim)
  add_test(NAME live_qd1_resume_after_claim_v1
    COMMAND gtrader_grc2_route_outbox_v1_test live-candidate-resume-after-claim)
  add_executable(gtrader_causal_recovery_v1_test
    tests/causal_recovery_v1_test.cpp)
  target_link_libraries(gtrader_causal_recovery_v1_test PRIVATE
    gtrader_execution_projection_sim gtrader_settlement_handoff)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_causal_recovery_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME causal_recovery_v1
    COMMAND gtrader_causal_recovery_v1_test)
  add_test(NAME causal_recovery_pending_cancel_v1
    COMMAND gtrader_causal_recovery_v1_test pending-cancel)
  add_test(NAME causal_recovery_cancel_then_fill_v1
    COMMAND gtrader_causal_recovery_v1_test pending-cancel-fill)
  add_test(NAME causal_recovery_correction_then_cancel_v1
    COMMAND gtrader_causal_recovery_v1_test correction-then-cancel)
  add_test(NAME causal_recovery_correction_then_durable_cancel_v1
    COMMAND gtrader_causal_recovery_v1_test correction-then-durable-cancel)
  add_executable(gtrader_grc2_causal_flow_v1_test
    tests/grc2_causal_flow_v1_test.cpp)
  target_link_libraries(gtrader_grc2_causal_flow_v1_test PRIVATE
    gtrader_execution_projection_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_grc2_causal_flow_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME grc2_causal_flow_v1
    COMMAND gtrader_grc2_causal_flow_v1_test)
  foreach(delivery IN ITEMS bus unix tcp)
    add_test(NAME "grc2_causal_flow_quote_${delivery}_v1"
      COMMAND gtrader_grc2_causal_flow_v1_test "${delivery}")
  endforeach()
  add_executable(gtrader_ingress_projection_bridge_v1_test
    tests/ingress_projection_bridge_v1_test.cpp)
  target_link_libraries(gtrader_ingress_projection_bridge_v1_test PRIVATE
    gtrader_execution_projection_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_ingress_projection_bridge_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror)
  endif()
  add_test(NAME ingress_projection_bridge_v1
    COMMAND gtrader_ingress_projection_bridge_v1_test)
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
  if(Python3_Interpreter_FOUND)
    add_test(NAME gro2_refresh_admission_v1 COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/gro2_refresh_admission_v1_test.py"
      "$<TARGET_FILE:gtrader_cumulative_baseline_format_v2_test>"
      "$<TARGET_FILE:gtrader_grc2_route_outbox_v1_test>")
    set_tests_properties(gro2_refresh_admission_v1 PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)
  endif()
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

  add_executable(gtrader_crossing_route_owner_v1_test
    tests/crossing_route_owner_v1_test.cpp)
  target_link_libraries(gtrader_crossing_route_owner_v1_test PRIVATE
    gtrader_ems_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_crossing_route_owner_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME crossing_route_owner_v1
    COMMAND gtrader_crossing_route_owner_v1_test)

  add_executable(gtrader_crossing_gro2_route_outbox_v1_test
    tests/crossing_gro2_route_outbox_v1_test.cpp)
  target_link_libraries(gtrader_crossing_gro2_route_outbox_v1_test PRIVATE
    gtrader_crossing_recovery gtrader_gateway_sim)
  target_compile_definitions(gtrader_crossing_gro2_route_outbox_v1_test PRIVATE
    GTRADER_GRO2_IO_METRICS_TESTING)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_crossing_gro2_route_outbox_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME crossing_gro2_route_outbox_v1
    COMMAND gtrader_crossing_gro2_route_outbox_v1_test)
  add_test(NAME crossing_gro2_migrated_residual_v1
    COMMAND gtrader_crossing_gro2_route_outbox_v1_test migrated)
  add_test(NAME crossing_gro2_migrated_shared_residual_v1
    COMMAND gtrader_crossing_gro2_route_outbox_v1_test migrated-shared-source)
  add_executable(gtrader_crossing_hold_handoff_v1_test
    tests/crossing_hold_handoff_v1_test.cpp)
  target_link_libraries(gtrader_crossing_hold_handoff_v1_test PRIVATE
    gtrader_ems_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_crossing_hold_handoff_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME crossing_hold_handoff_v1
    COMMAND gtrader_crossing_hold_handoff_v1_test)
  add_executable(gtrader_durable_route_outbox_v1_test
    tests/durable_route_outbox_v1_test.cpp)
  add_executable(gtrader_gro2_packed_history_v1_test tests/gro2_packed_history_v1_test.cpp)
  target_link_libraries(gtrader_gro2_packed_history_v1_test PRIVATE gtrader_ems_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gro2_packed_history_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gro2_packed_history_v1 COMMAND gtrader_gro2_packed_history_v1_test)
  add_executable(gtrader_gro2_frame_v1_test
    tests/gro2_frame_v1_test.cpp)
  target_link_libraries(gtrader_gro2_frame_v1_test PRIVATE gtrader_ems_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gro2_frame_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gro2_frame_v1 COMMAND gtrader_gro2_frame_v1_test)
  add_executable(gtrader_journal_image_compare_v1_test tests/journal_image_compare_v1_test.cpp)
  target_link_libraries(gtrader_journal_image_compare_v1_test PRIVATE gtrader_contracts ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_journal_image_compare_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME journal_image_compare_v1 COMMAND gtrader_journal_image_compare_v1_test)
  set_tests_properties(journal_image_compare_v1 PROPERTIES TIMEOUT 30)
  add_executable(gtrader_gro2_publication_gate_v1_test tests/gro2_publication_gate_v1_test.cpp)
  target_include_directories(gtrader_gro2_publication_gate_v1_test PRIVATE applications/execution_projection/src)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gro2_publication_gate_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gro2_publication_gate_v1 COMMAND gtrader_gro2_publication_gate_v1_test)
  set_tests_properties(gro2_publication_gate_v1 PROPERTIES TIMEOUT 30)
  add_executable(gtrader_gro2_history_reader_v1_test tests/gro2_history_reader_v1_test.cpp)
  target_include_directories(gtrader_gro2_history_reader_v1_test PRIVATE applications/ems/src)
  target_link_libraries(gtrader_gro2_history_reader_v1_test PRIVATE gtrader_ems_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gro2_history_reader_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gro2_history_reader_v1 COMMAND gtrader_gro2_history_reader_v1_test)
  set_tests_properties(gro2_history_reader_v1 PROPERTIES TIMEOUT 30)
  add_executable(gtrader_gro2_history_verifier_v1_test
    tests/gro2_history_verifier_v1_test.cpp
    applications/ems/src/gro2_history_verifier_v1.cpp)
  target_include_directories(gtrader_gro2_history_verifier_v1_test PRIVATE applications/ems/src)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gro2_history_verifier_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gro2_history_verifier_v1 COMMAND gtrader_gro2_history_verifier_v1_test)
  add_executable(gtrader_gro2_wal_v1_test tests/gro2_wal_v1_test.cpp)
  target_compile_definitions(gtrader_gro2_wal_v1_test PRIVATE GTRADER_GRO2_IO_METRICS_TESTING)
  target_link_libraries(gtrader_gro2_wal_v1_test PRIVATE gtrader_ems_sim ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gro2_wal_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gro2_wal_v1 COMMAND gtrader_gro2_wal_v1_test)
  add_executable(gtrader_manual_gro2_quorum_store_v1 tests/manual_gro2_quorum_store_v1.cpp)
  target_link_libraries(gtrader_manual_gro2_quorum_store_v1 PRIVATE gtrader_ems_sim)
  add_executable(gtrader_gro2_quorum_head_v1_test tests/gro2_quorum_head_v1_test.cpp)
  target_link_libraries(gtrader_gro2_quorum_head_v1_test PRIVATE gtrader_ems_sim gtrader_fencing_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    foreach(t gtrader_manual_gro2_quorum_store_v1 gtrader_gro2_quorum_head_v1_test)
      target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
    endforeach()
  endif()
  add_test(NAME gro2_quorum_head_v1 COMMAND gtrader_gro2_quorum_head_v1_test)
  set_tests_properties(gro2_quorum_head_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  add_executable(gtrader_gro2_process_store_v1_test tests/gro2_process_store_v1_test.cpp)
  target_compile_definitions(gtrader_gro2_process_store_v1_test PRIVATE
    GTRADER_GRO2_IO_METRICS_TESTING)
  target_link_libraries(gtrader_gro2_process_store_v1_test PRIVATE gtrader_ems_sim ${CMAKE_DL_LIBS})
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gro2_process_store_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gro2_process_store_v1 COMMAND gtrader_gro2_process_store_v1_test)
  set_tests_properties(gro2_process_store_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  add_test(NAME gro2_loaded_rotation_crash_v1
    COMMAND gtrader_gro2_wal_v1_test loaded-rotation-crash)
  set_tests_properties(gro2_loaded_rotation_crash_v1 PROPERTIES TIMEOUT 120)
  add_test(NAME gro2_active_reads_v1 COMMAND gtrader_gro2_wal_v1_test active-reads)
  set_tests_properties(gro2_active_reads_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  add_test(NAME gro2_retained_seal_budget_v1
    COMMAND gtrader_gro2_wal_v1_test retained-seal-budget)
  set_tests_properties(gro2_retained_seal_budget_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  add_test(NAME gro2_witness_budget_v1 COMMAND gtrader_gro2_wal_v1_test witness-budget)
  set_tests_properties(gro2_witness_budget_v1 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
  add_executable(gtrader_gro2_prefix_cost tools/gro2_prefix_cost.cpp)
  target_link_libraries(gtrader_gro2_prefix_cost PRIVATE gtrader_ems_sim)
  target_compile_definitions(gtrader_gro2_prefix_cost PRIVATE
    GTRADER_GRO2_IO_METRICS_TESTING)
  add_executable(gtrader_durable_grc1_route_outbox_v1_test
    tests/durable_grc1_route_outbox_v1_test.cpp)
  target_link_libraries(gtrader_durable_grc1_route_outbox_v1_test PRIVATE
    gtrader_gateway_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_durable_grc1_route_outbox_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME durable_grc1_route_outbox_v1
    COMMAND gtrader_durable_grc1_route_outbox_v1_test)
  add_executable(gtrader_gateway_claim_queue_v1_test
    tests/gateway_claim_queue_v1_test.cpp)
  target_link_libraries(gtrader_gateway_claim_queue_v1_test PRIVATE
    gtrader_ems_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_gateway_claim_queue_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME gateway_claim_queue_v1 COMMAND gtrader_gateway_claim_queue_v1_test)
  add_executable(gtrader_async_grc1_outbox_gateway_v1_test
    tests/async_grc1_outbox_gateway_v1_test.cpp)
  target_link_libraries(gtrader_async_grc1_outbox_gateway_v1_test PRIVATE
    gtrader_gateway_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_async_grc1_outbox_gateway_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME async_grc1_outbox_gateway_v1
    COMMAND gtrader_async_grc1_outbox_gateway_v1_test)
  add_executable(gtrader_owner_durable_boundary_v1_test
    tests/owner_durable_boundary_v1_test.cpp
    tests/owner_tick_allocation_probe.cpp)
  target_link_libraries(gtrader_owner_durable_boundary_v1_test PRIVATE
    gtrader_gateway_sim gtrader_execution_projection_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_owner_durable_boundary_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME owner_durable_boundary_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  add_test(NAME owner_durable_replay_during_retirement_v1
    COMMAND ${CMAKE_COMMAND} -E env GTRADER_TEST_REPLAY_DURING_RETIREMENT=1
      $<TARGET_FILE:gtrader_owner_durable_boundary_v1_test>)
  add_test(NAME owner_durable_quiesce_pending_v1
    COMMAND ${CMAKE_COMMAND} -E env GTRADER_TEST_QUIESCE_PENDING=1
      $<TARGET_FILE:gtrader_owner_durable_boundary_v1_test>)
  add_test(NAME owner_durable_gateway_stop_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_gateway_stop_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_GATEWAY_STOP=1")
  add_test(NAME owner_durable_grc1_stop_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_grc1_stop_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_GRC1_STOP=1")
  add_test(NAME owner_durable_outbox_stop_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_outbox_stop_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_OUTBOX_STOP=1")
  add_test(NAME owner_durable_grc1_sync_fault_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_grc1_sync_fault_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_GRC1_SYNC=1")
  add_test(NAME owner_durable_grc1_short_write_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_grc1_short_write_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_GRC1_WRITE=1")
  add_test(NAME owner_durable_grc1_ack_lost_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_grc1_ack_lost_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_GRC1_ACK_LOST=1")
  add_test(NAME owner_durable_ready_recover_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_ready_recover_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_READY_RECOVER=1")
  add_test(NAME owner_durable_quiesce_inflight_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_quiesce_inflight_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_QUIESCE_INFLIGHT=1" TIMEOUT 10)
  add_test(NAME owner_durable_wrong_session_new_sequence_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_wrong_session_new_sequence_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_WRONG_SESSION_NEW_SEQUENCE=1")
  add_test(NAME owner_durable_recoverable_raw_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_recoverable_raw_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_RECOVERABLE_RAW=1")
  add_test(NAME owner_durable_wrong_price_raw_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_wrong_price_raw_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_WRONG_PRICE_RAW=1")
  add_test(NAME owner_durable_invalid_execution_raw_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_invalid_execution_raw_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_INVALID_EXECUTION_RAW=1")
  add_test(NAME owner_durable_reconciled_raw_v1
    COMMAND gtrader_owner_durable_boundary_v1_test)
  set_tests_properties(owner_durable_reconciled_raw_v1 PROPERTIES
    ENVIRONMENT "GTRADER_TEST_RECONCILED_RAW=1")
  target_link_libraries(gtrader_durable_route_outbox_v1_test PRIVATE
    gtrader_gateway_sim gtrader_position_projection)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gtrader_durable_route_outbox_v1_test PRIVATE
      -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
  endif()
  add_test(NAME durable_route_outbox_v1
    COMMAND gtrader_durable_route_outbox_v1_test)

  add_executable(gtrader_crossing_external_residual_test
    tests/crossing_external_residual_test.cpp)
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
  add_test(NAME crossing_migrated_truncated_attachment_v1
    COMMAND gtrader_crossing_external_residual_test migrated-truncated-attachment)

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
    tests/settlement_inbox_v1_test.cpp)
  target_link_libraries(gtrader_settlement_inbox_v1_test PRIVATE
    gtrader_settlement_handoff)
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
      PRIVATE gtrader_strategy_sim gtrader_quote_plugin_sha256)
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
  target_link_libraries(gtrader_grc2_route_outbox_v1_test PRIVATE
    gtrader_quote_plugin_sha256)
  if(GTRADER_PLUGIN_SHA256_AVAILABLE)
    add_dependencies(gtrader_grc2_route_outbox_v1_test
      gtrader_quote_plugin_matching gtrader_quote_plugin_helper_v1)
    add_test(NAME owner_causal_execution_loop_governed_qd1_recovery_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-governed-recovery
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_causal_execution_loop_durable_fill_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-durable-fill
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_causal_execution_loop_full_execution_capacity_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-full-execution-capacity
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_causal_execution_loop_revoked_durable_fill_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-revoked-durable-fill
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_causal_execution_loop_missing_fill_hold_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-missing-fill-hold
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_causal_execution_loop_interrupted_durable_fill_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-interrupted-durable-fill
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_causal_execution_loop_interrupted_fill_intent_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-loop-interrupted-fill-intent
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_ready_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-ready
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_grouped_recovery_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-grouped-recovery
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_active_correction_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-active-correction
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_active_replace_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-active-replace
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_successive_corrections_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-successive-corrections
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_successive_correction_recovery_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-successive-correction-recovery
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_correction_capacity_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-correction-capacity
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_correction_revoked_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-correction-revoked
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_correction_route_revoked_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-correction-route-revoked
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_correction_anchor_revoked_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-correction-anchor-revoked
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_correction_witness_revoked_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-correction-witness-revoked
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_ingress_tamper_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-ingress-tamper
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_over_limit_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-over-limit
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
    add_test(NAME owner_promoted_gro2_wrong_session_v1
      COMMAND gtrader_grc2_route_outbox_v1_test owner-promoted-wrong-session
        $<TARGET_FILE:gtrader_quote_plugin_matching>
        $<TARGET_FILE:gtrader_quote_plugin_helper_v1>)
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
