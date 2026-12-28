cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(ManagerOfflineProjection LANGUAGES CXX)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  include(CTest)
  function(add_memory_core)
    set(BUILD_TESTING OFF)
    set(GTRADER_MEMORY_SIM_ONLY ON)
    add_subdirectory(../.. platform-core EXCLUDE_FROM_ALL)
  endfunction()
  add_memory_core()
  if(BUILD_TESTING)
    add_executable(manager_continuous_fixture ../../applications/continuous_sim/main.cpp)
    target_link_libraries(manager_continuous_fixture PRIVATE gtrader_memory_business_sim)
    set(fixture manager_continuous_fixture)
    # Only the standalone management tests can request an unresolved order.
    set(pending_fixture manager_market_pending_fixture)
    add_executable(${pending_fixture} EXCLUDE_FROM_ALL market_source.cpp)
    target_compile_definitions(${pending_fixture} PRIVATE MANAGER_PENDING_ORDER_FIXTURE)
  endif()
else()
  set(fixture gtrader_continuous_sim)
endif()

add_executable(manager_inspect inspect.cpp)
add_executable(manager_market_source market_source.cpp)
add_executable(manager_offline_source offline_source.cpp)
foreach(source IN ITEMS manager_inspect manager_market_source manager_offline_source ${pending_fixture})
  target_include_directories(${source} PRIVATE ../../applications/continuous_sim)
  target_link_libraries(${source} PRIVATE gtrader_memory_business_sim)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(${source} PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()
endforeach()

if(BUILD_TESTING)
  find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME manager_inspect COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/test_inspect.py"
      "$<TARGET_FILE:manager_inspect>" "$<TARGET_FILE:${fixture}>"
      "${CMAKE_CURRENT_SOURCE_DIR}/evidence.scenario")
    add_test(NAME manager_market_source_continuity COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/test_market_source.py"
      "$<TARGET_FILE:manager_market_source>")
    add_test(NAME manager_offline_receipt COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/test_offline_source.py"
      "$<TARGET_FILE:manager_offline_source>")
    set_tests_properties(manager_inspect manager_market_source_continuity manager_offline_receipt
      PROPERTIES TIMEOUT 60)
  endif()
endif()
