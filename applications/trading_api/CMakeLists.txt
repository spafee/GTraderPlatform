add_library(gtrader_offline_trader_core STATIC src/offline_trader_v1.cpp)
target_compile_features(gtrader_offline_trader_core PRIVATE cxx_std_20)
target_link_libraries(gtrader_offline_trader_core PRIVATE gtrader_memory_execution_sim)
if(NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_offline_trader_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
if(BUILD_TESTING)
  add_executable(gtrader_trading_api_test trading_api_test.cpp)
  set_target_properties(gtrader_trading_api_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(gtrader_trading_api_test PRIVATE gtrader_offline_trader_core)
  add_test(NAME gtrader_trading_api COMMAND gtrader_trading_api_test)
endif()
add_executable(gtrader_trading_api_example EXCLUDE_FROM_ALL example.cpp)
set_target_properties(gtrader_trading_api_example PROPERTIES CXX_STANDARD 17)
target_link_libraries(gtrader_trading_api_example PRIVATE gtrader_offline_trader_core)

# Use the exact client SDK declarations. Never link or load a vendor transport.
set(GTRADER_TRADER_API_INCLUDE "${GTRADER_CTP_INCLUDE}" CACHE PATH
    "Directory containing the client ThostFtdcTraderApi.h")
if(EXISTS "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcTraderApi.h")
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  set(methods "${CMAKE_CURRENT_BINARY_DIR}/ctp_methods.inc")
  file(GLOB handler_files CONFIGURE_DEPENDS src/ctp_*.inc)
  add_custom_command(OUTPUT "${methods}"
    BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/ctp_features.inc" "${CMAKE_CURRENT_BINARY_DIR}/ctp_negative.inc" "${CMAKE_CURRENT_BINARY_DIR}/ctp_interfaces.md"
      "${CMAKE_CURRENT_BINARY_DIR}/ctp_values.inc" "${CMAKE_CURRENT_BINARY_DIR}/ctp_values.tsv"
      "${CMAKE_CURRENT_BINARY_DIR}/ThostFtdcTraderReplay.h"
      "${CMAKE_CURRENT_BINARY_DIR}/ctp_replay.inc" "${CMAKE_CURRENT_BINARY_DIR}/ctp_replay_test.inc"
    COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/ctp_methods.py"
      "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcTraderApi.h" "${methods}"
    DEPENDS ctp_methods.py ctp_contract.py ${handler_files} src/ctp_trader.cpp
      "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcUserApiDataType.h"
      "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcTraderApi.h"
      "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcUserApiStruct.h"
    VERBATIM)
  set_target_properties(gtrader_offline_trader_core gtrader_memory_execution_sim
    PROPERTIES POSITION_INDEPENDENT_CODE ON)
  add_library(thosttraderapi_se SHARED src/ctp_trader.cpp "${methods}")
  add_library(GTrader::TradingApi ALIAS thosttraderapi_se)
  set_target_properties(thosttraderapi_se PROPERTIES PREFIX "")
  target_compile_features(thosttraderapi_se PRIVATE cxx_std_20)
  if(WIN32)
    target_link_libraries(thosttraderapi_se PRIVATE ws2_32)
    # The upstream header uses ISLIB + WIN32 on both sides of the DLL.
    # Only this target exports the factory and version functions.
    target_compile_definitions(thosttraderapi_se PUBLIC WIN32 ISLIB
      PRIVATE LIB_TRADER_API_EXPORT NOMINMAX)
    # Each generated replay callback instantiates a distinct queue closure.
    if(MSVC)
      target_compile_options(thosttraderapi_se PRIVATE /bigobj)
    elseif(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      target_compile_options(thosttraderapi_se PRIVATE -Wa,-mbig-obj)
    endif()
  endif()
  target_include_directories(thosttraderapi_se PUBLIC include)
  target_include_directories(thosttraderapi_se PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
  target_include_directories(thosttraderapi_se SYSTEM PUBLIC "${GTRADER_TRADER_API_INCLUDE}")
  target_link_libraries(thosttraderapi_se PRIVATE gtrader_offline_trader_core Threads::Threads)
  add_executable(ctp_client_example ctp_client_example.cpp)
  set_target_properties(ctp_client_example PROPERTIES CXX_STANDARD 17)
  target_link_libraries(ctp_client_example PRIVATE GTrader::TradingApi Threads::Threads)
  if(BUILD_TESTING)
    add_test(NAME ctp_client_example COMMAND ctp_client_example)
    set_tests_properties(ctp_client_example PROPERTIES TIMEOUT 15)
    add_custom_target(trading_api_tests DEPENDS ctp_client_example gtrader_trading_api_test)
    foreach(test IN ITEMS query parked portfolio negative notice empty_queries replay derivatives margin_models bank auth catalog)
      add_executable(ctp_${test}_test ${test}_test.cpp)
      set_target_properties(ctp_${test}_test PROPERTIES CXX_STANDARD 17)
      target_link_libraries(ctp_${test}_test PRIVATE GTrader::TradingApi Threads::Threads)
      add_dependencies(ctp_${test}_test thosttraderapi_se)
      add_dependencies(trading_api_tests ctp_${test}_test)
      add_test(NAME ctp_${test} COMMAND ctp_${test}_test)
      set_tests_properties(ctp_${test} PROPERTIES TIMEOUT 15)
    endforeach()
  endif()
endif()
