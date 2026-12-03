cmake_minimum_required(VERSION 3.20)
project(GTraderRuntime VERSION 0.1.0 LANGUAGES CXX)

set(runtime_standalone OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(runtime_standalone ON)
  include(CTest)
endif()
option(GTRADER_RUNTIME_INSTALL "Install the Runtime SDK" "${runtime_standalone}")
option(GTRADER_RUNTIME_BUILD_TESTS "Build the Runtime SDK tests" "${runtime_standalone}")
option(GTRADER_RUNTIME_TCP_AUTH_CRYPTO "Enable authenticated TCP crypto backend" ON)
find_package(Threads REQUIRED)
if(GTRADER_RUNTIME_TCP_AUTH_CRYPTO AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
endif()
include(GNUInstallDirs)

add_library(gtrader_partition_runtime STATIC
  src/in_memory_partition_executor_v1.cpp
  src/authenticated_tcp_handshake_v1.cpp
  src/authenticated_tcp_port_v1.cpp
  src/in_memory_partition_event_loop_v1.cpp
  src/in_process_message_bus_v1.cpp
  src/hot_path_io_guard_v1.cpp
  src/journal_file_io_v1.cpp
  src/journal_replay_v1.cpp
  src/message_wire_v1.cpp
  src/source_bound_unix_receiver_v1.cpp
  src/stream_message_port_v1.cpp
  src/tcp_auth_crypto_v1.cpp)
add_library(GTraderRuntime::runtime ALIAS gtrader_partition_runtime)
set_target_properties(gtrader_partition_runtime PROPERTIES
  EXPORT_NAME runtime
  CXX_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON)
target_compile_features(gtrader_partition_runtime PUBLIC cxx_std_20)
target_include_directories(gtrader_partition_runtime PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(gtrader_partition_runtime PUBLIC Threads::Threads)
target_include_directories(gtrader_partition_runtime PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
if(GTRADER_RUNTIME_TCP_AUTH_CRYPTO AND (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
  target_compile_definitions(gtrader_partition_runtime PRIVATE
    GTRADER_TCP_AUTH_CRYPTO_AVAILABLE=1)
  if(APPLE)
    target_link_libraries(gtrader_partition_runtime PUBLIC
      "-framework Security" "-framework CoreFoundation")
  else()
    target_link_libraries(gtrader_partition_runtime PUBLIC OpenSSL::Crypto)
  endif()
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_partition_runtime PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

if(GTRADER_RUNTIME_INSTALL)
  include(CMakePackageConfigHelpers)
  set(runtime_package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/GTraderRuntime")
  install(TARGETS gtrader_partition_runtime EXPORT GTraderRuntimeTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
  install(FILES
    include/gtrader/runtime/bounded_spsc_queue_v1.hpp
    include/gtrader/runtime/authenticated_tcp_port_v1.hpp
    include/gtrader/runtime/event_envelope.hpp
    include/gtrader/runtime/hot_path_io_guard_v1.hpp
    include/gtrader/runtime/in_memory_partition_event_loop_v1.hpp
    include/gtrader/runtime/in_memory_partition_executor_v1.hpp
    include/gtrader/runtime/in_process_message_bus_v1.hpp
    include/gtrader/runtime/source_bound_unix_receiver_v1.hpp
    include/gtrader/runtime/journal_file_io_v1.hpp
    include/gtrader/runtime/journal_replay_v1.hpp
    include/gtrader/runtime/message_wire_v1.hpp
    include/gtrader/runtime/single_producer_admission_v1.hpp
    include/gtrader/runtime/stream_message_port_v1.hpp
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/gtrader/runtime")
  install(FILES include/gtrader/runtime/detail/message_byte_order_v1.hpp
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/gtrader/runtime/detail")
  install(FILES README.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
  install(FILES tests/consumer/CMakeLists.txt tests/consumer/main.cpp
    DESTINATION "${CMAKE_INSTALL_DOCDIR}/tests/consumer")
  install(EXPORT GTraderRuntimeTargets
    NAMESPACE GTraderRuntime::
    DESTINATION "${runtime_package_dir}")
  configure_package_config_file(cmake/GTraderRuntimeConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/GTraderRuntimeConfig.cmake"
    INSTALL_DESTINATION "${runtime_package_dir}")
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/GTraderRuntimeConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}" COMPATIBILITY ExactVersion)
  install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/GTraderRuntimeConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/GTraderRuntimeConfigVersion.cmake"
    DESTINATION "${runtime_package_dir}")
endif()

if(runtime_standalone AND GTRADER_RUNTIME_INSTALL)
  set(runtime_package_arch "${CMAKE_SYSTEM_PROCESSOR}")
  if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    string(REPLACE ";" "_" runtime_package_arch "${CMAKE_OSX_ARCHITECTURES}")
  endif()
  set(CPACK_GENERATOR TGZ)
  set(CPACK_PACKAGE_NAME GTraderRuntime)
  set(CPACK_PACKAGE_CHECKSUM SHA256)
  set(runtime_archive_basename
    "GTraderRuntime-${PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}-${runtime_package_arch}")
  set(CPACK_PACKAGE_FILE_NAME "${runtime_archive_basename}")
  set(CPACK_PROJECT_CONFIG_FILE
    "${CMAKE_CURRENT_BINARY_DIR}/GTraderRuntimeCPackConfig.cmake")
  configure_file(cmake/GTraderRuntimeCPackConfig.cmake.in
    "${CPACK_PROJECT_CONFIG_FILE}" @ONLY)
  include(CPack)
endif()

if(BUILD_TESTING AND GTRADER_RUNTIME_BUILD_TESTS)
  add_executable(gtrader_authenticated_tcp_handshake_v1_test
    tests/authenticated_tcp_handshake_v1_test.cpp)
  target_link_libraries(gtrader_authenticated_tcp_handshake_v1_test PRIVATE
    GTraderRuntime::runtime)
  if(GTRADER_RUNTIME_TCP_AUTH_CRYPTO AND (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    target_compile_definitions(gtrader_authenticated_tcp_handshake_v1_test PRIVATE
      GTRADER_TCP_AUTH_CRYPTO_AVAILABLE=1)
  endif()
  target_compile_options(gtrader_authenticated_tcp_handshake_v1_test PRIVATE -UNDEBUG)
  add_test(NAME authenticated_tcp_handshake_v1
    COMMAND gtrader_authenticated_tcp_handshake_v1_test)
  add_executable(gtrader_authenticated_tcp_port_v1_test
    tests/authenticated_tcp_port_v1_test.cpp)
  target_link_libraries(gtrader_authenticated_tcp_port_v1_test PRIVATE
    GTraderRuntime::runtime)
  target_include_directories(gtrader_authenticated_tcp_port_v1_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
  if(GTRADER_RUNTIME_TCP_AUTH_CRYPTO AND (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    target_compile_definitions(gtrader_authenticated_tcp_port_v1_test PRIVATE
      GTRADER_TCP_AUTH_CRYPTO_AVAILABLE=1)
  endif()
  target_compile_options(gtrader_authenticated_tcp_port_v1_test PRIVATE -UNDEBUG)
  add_test(NAME authenticated_tcp_port_v1
    COMMAND gtrader_authenticated_tcp_port_v1_test)
  add_executable(gtrader_tcp_auth_crypto_v1_test
    tests/tcp_auth_crypto_v1_test.cpp)
  target_include_directories(gtrader_tcp_auth_crypto_v1_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
  target_link_libraries(gtrader_tcp_auth_crypto_v1_test PRIVATE
    GTraderRuntime::runtime)
  if(GTRADER_RUNTIME_TCP_AUTH_CRYPTO AND (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    target_compile_definitions(gtrader_tcp_auth_crypto_v1_test PRIVATE
      GTRADER_TCP_AUTH_CRYPTO_AVAILABLE=1)
  endif()
  target_compile_options(gtrader_tcp_auth_crypto_v1_test PRIVATE -UNDEBUG)
  add_test(NAME tcp_auth_crypto_v1 COMMAND gtrader_tcp_auth_crypto_v1_test)
  foreach(test_name IN ITEMS in_memory_partition_executor_v1
                             in_memory_partition_event_loop_v1
                             bounded_spsc_queue_v1
                             single_producer_admission_v1
                             journal_file_io_v1
                             journal_replay_v1
                             message_wire_v1
                             in_process_message_bus_v1
                             stream_message_port_v1
                             source_bound_unix_receiver_v1)
    add_executable(gtrader_${test_name}_test "tests/${test_name}_test.cpp")
    target_link_libraries(gtrader_${test_name}_test PRIVATE GTraderRuntime::runtime)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(gtrader_${test_name}_test PRIVATE -UNDEBUG)
      if(NOT test_name STREQUAL "in_memory_partition_event_loop_v1")
        target_compile_options(gtrader_${test_name}_test PRIVATE
          -Wall -Wextra -Wpedantic -Werror)
      endif()
    endif()
    add_test(NAME "${test_name}" COMMAND gtrader_${test_name}_test)
  endforeach()
  if(GTRADER_RUNTIME_INSTALL)
    function(add_runtime_consumer_test name stage)
      add_test(NAME "${name}" COMMAND "${CMAKE_COMMAND}"
        "-Dstage=${stage}"
        "-Druntime_build=${CMAKE_CURRENT_BINARY_DIR}"
        "-Druntime_source=${CMAKE_CURRENT_SOURCE_DIR}"
        "-Dconsumer_dir=${CMAKE_INSTALL_DOCDIR}/tests/consumer"
        "-Dpackage_dir=${runtime_package_dir}"
        "-Dconfig=$<CONFIG>"
        "-Dgenerator=${CMAKE_GENERATOR}"
        "-Dcompiler=${CMAKE_CXX_COMPILER}"
        "-Darchive_basename=${runtime_archive_basename}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_installed_consumer.cmake")
    endfunction()
    add_runtime_consumer_test(trading_runtime_installed_consumer install)
    if(runtime_standalone)
      add_runtime_consumer_test(trading_runtime_release_archive archive)
    endif()
  endif()
endif()
