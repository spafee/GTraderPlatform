find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_AUTOMOC ON)

add_library(order_client_widgets STATIC session.cpp session.hpp window.cpp window.hpp)
target_link_libraries(order_client_widgets PUBLIC Qt6::Widgets PRIVATE GTrader::TradingApi)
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
  set_tests_properties(order_client PROPERTIES TIMEOUT 90 ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_STYLE_OVERRIDE=Fusion")
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(order_client_widgets PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
