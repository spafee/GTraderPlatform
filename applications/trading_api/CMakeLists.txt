add_library(gtrader_trading_api STATIC src/offline_trader_v1.cpp)
add_library(GTrader::TradingApi ALIAS gtrader_trading_api)
target_include_directories(gtrader_trading_api PUBLIC include)
target_compile_features(gtrader_trading_api PUBLIC cxx_std_17)
target_link_libraries(gtrader_trading_api PRIVATE gtrader_memory_execution_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_trading_api PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
if(BUILD_TESTING)
  add_executable(gtrader_trading_api_test trading_api_test.cpp)
  set_target_properties(gtrader_trading_api_test PROPERTIES CXX_STANDARD 17)
  target_link_libraries(gtrader_trading_api_test PRIVATE GTrader::TradingApi)
  add_test(NAME gtrader_trading_api COMMAND gtrader_trading_api_test)
endif()
add_executable(gtrader_trading_api_example EXCLUDE_FROM_ALL example.cpp)
set_target_properties(gtrader_trading_api_example PROPERTIES CXX_STANDARD 17)
target_link_libraries(gtrader_trading_api_example PRIVATE GTrader::TradingApi)

# Use the exact client SDK declarations. Never link or load a vendor transport.
set(GTRADER_TRADER_API_INCLUDE "${GTRADER_CTP_INCLUDE}" CACHE PATH
    "Directory containing the client ThostFtdcTraderApi.h")
if(EXISTS "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcTraderApi.h")
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  set(methods "${CMAKE_CURRENT_BINARY_DIR}/ctp_methods.inc")
  add_custom_command(OUTPUT "${methods}"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/ctp_methods.py"
      "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcTraderApi.h" "${methods}"
    DEPENDS ctp_methods.py "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcTraderApi.h"
      "${GTRADER_TRADER_API_INCLUDE}/ThostFtdcUserApiStruct.h"
    VERBATIM)
  set_target_properties(gtrader_trading_api gtrader_memory_execution_sim
    PROPERTIES POSITION_INDEPENDENT_CODE ON)
  add_library(thosttraderapi_se SHARED src/ctp_trader.cpp "${methods}")
  set_target_properties(thosttraderapi_se PROPERTIES PREFIX "")
  target_include_directories(thosttraderapi_se PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_include_directories(thosttraderapi_se SYSTEM PUBLIC "${GTRADER_TRADER_API_INCLUDE}")
  target_link_libraries(thosttraderapi_se PRIVATE GTrader::TradingApi Threads::Threads)
  add_executable(ctp_client_example ctp_client_example.cpp)
  set_target_properties(ctp_client_example PROPERTIES CXX_STANDARD 17)
  target_link_libraries(ctp_client_example PRIVATE thosttraderapi_se Threads::Threads)
  if(BUILD_TESTING)
    add_test(NAME ctp_client_example COMMAND ctp_client_example)
    set_tests_properties(ctp_client_example PROPERTIES TIMEOUT 15)
  endif()
endif()
