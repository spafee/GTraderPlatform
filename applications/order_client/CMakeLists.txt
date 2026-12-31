if(NOT TARGET GTrader::TradingApi OR NOT TARGET GTrader::MdApi)
  message(FATAL_ERROR "GTRADER_ORDER_CLIENT requires the Trader and Md SDK headers in GTRADER_TRADER_API_INCLUDE (GTRADER_CTP_INCLUDE in client-only builds)")
endif()
file(REAL_PATH "${GTRADER_TRADER_API_INCLUDE}" trader_sdk)
file(REAL_PATH "${GTRADER_MD_API_INCLUDE}" md_sdk)
if(NOT trader_sdk STREQUAL md_sdk)
  message(FATAL_ERROR "Build Trader and Md with the same CTP SDK directory for GTRADER_ORDER_CLIENT")
endif()
find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_AUTOMOC ON)

add_library(order_client_widgets STATIC
  session.cpp session.hpp window.cpp window.hpp
  market_session.cpp market_session.hpp depth_panel.cpp depth_panel.hpp)
target_link_libraries(order_client_widgets PUBLIC Qt6::Widgets PRIVATE GTrader::TradingApi GTrader::MdApi)
add_executable(gtrader_order_client MACOSX_BUNDLE WIN32 main.cpp)
target_link_libraries(gtrader_order_client PRIVATE order_client_widgets)
set_target_properties(gtrader_order_client PROPERTIES
  OUTPUT_NAME GTraderDesk
  MACOSX_BUNDLE_BUNDLE_NAME GTraderDesk
  MACOSX_BUNDLE_GUI_IDENTIFIER com.gtrader.offline.orderdesk
  MACOSX_BUNDLE_SHORT_VERSION_STRING 1.0)
if(BUILD_TESTING)
  find_package(Qt6 6.2 REQUIRED COMPONENTS Test)
  add_executable(order_client_test window_test.cpp)
  target_link_libraries(order_client_test PRIVATE order_client_widgets Qt6::Test)
  add_test(NAME order_client COMMAND order_client_test)
  add_executable(market_session_test market_session_test.cpp)
  target_link_libraries(market_session_test PRIVATE order_client_widgets Qt6::Test GTrader::MdApi)
  add_test(NAME order_client_market_session COMMAND market_session_test)
  set_tests_properties(order_client_market_session PROPERTIES TIMEOUT 60)
  set_tests_properties(order_client PROPERTIES TIMEOUT 90 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_STYLE_OVERRIDE=Fusion")
endif()
if(MSVC)
  target_compile_options(order_client_widgets PUBLIC /utf-8)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(order_client_widgets PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
if(BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_executable(order_gateway_test gateway_test.cpp)
  target_link_libraries(order_gateway_test PRIVATE order_client_widgets Qt6::Test)
  add_dependencies(order_gateway_test gtrader_trade_gateway gtrader_md_gateway order_client_test)
  add_test(NAME order_client_gateways COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/gateway_test.py"
    $<TARGET_FILE:gtrader_trade_gateway> $<TARGET_FILE:gtrader_md_gateway>
    $<TARGET_FILE:order_client_test> $<TARGET_FILE:order_gateway_test>)
  set_tests_properties(order_client_gateways PROPERTIES TIMEOUT 120)
endif()
