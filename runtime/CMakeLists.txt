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
  src/approved_plugin_session_v1.cpp
  src/durable_plugin_approval_v1.cpp
  src/in_memory_partition_executor_v1.cpp
  src/authenticated_tcp_handshake_v1.cpp
  src/authenticated_tcp_port_v1.cpp
  src/in_memory_partition_event_loop_v1.cpp
  src/in_memory_partition_scheduler_v1.cpp
  src/in_process_message_bus_v1.cpp
  src/hot_path_io_guard_v1.cpp
  src/owner_archive_v1.cpp
  src/journal_commit_v1.cpp
  src/journal_file_io_v1.cpp
  src/journal_replay_v1.cpp
  src/verified_file_cut_v1.cpp
  src/message_wire_v1.cpp
  src/plugin_approval_record_v1.cpp
  src/plugin_process_v1.cpp
  src/plugin_rollout_manifest_v1.cpp
  src/source_bound_unix_receiver_v1.cpp
  src/stream_message_port_v1.cpp
  src/trading_application_host_v1.cpp
  src/trading_application_host_group_v1.cpp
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
# GOA1 needs IEEE CRC32, not the Castagnoli instruction on x86. Use the
# system library's CPU dispatch where available. Preserve standalone builds.
set(runtime_use_libdeflate OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  find_package(libdeflate CONFIG QUIET)
  if(TARGET libdeflate::libdeflate_shared)
    set(runtime_use_libdeflate ON)
    target_compile_definitions(gtrader_partition_runtime PRIVATE GTRADER_JOURNAL_LIBDEFLATE=1)
    target_link_libraries(gtrader_partition_runtime PRIVATE libdeflate::libdeflate_shared)
  endif()
endif()
message(STATUS "Runtime journal CRC32 with libdeflate: ${runtime_use_libdeflate}")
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

set(runtime_plugin_sha256_available OFF)
if(NOT DEFINED GTRADER_RUNTIME_ENABLE_PLUGIN_SHA256)
  if(DEFINED GTRADER_ENABLE_PLUGIN_SHA256)
    set(GTRADER_RUNTIME_ENABLE_PLUGIN_SHA256 "${GTRADER_ENABLE_PLUGIN_SHA256}")
  else()
    set(GTRADER_RUNTIME_ENABLE_PLUGIN_SHA256 ON)
  endif()
endif()
if(GTRADER_RUNTIME_ENABLE_PLUGIN_SHA256)
  if(APPLE)
    include(CheckIncludeFileCXX)
    check_include_file_cxx("CommonCrypto/CommonDigest.h"
      GTRADER_RUNTIME_HAVE_COMMONCRYPTO)
    if(GTRADER_RUNTIME_HAVE_COMMONCRYPTO)
      set(runtime_plugin_sha256_available ON)
    endif()
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(OpenSSL QUIET COMPONENTS Crypto)
    if(OpenSSL_Crypto_FOUND)
      set(runtime_plugin_sha256_available ON)
    endif()
  endif()
endif()
add_library(gtrader_plugin_sha256_v1 STATIC src/plugin_sha256_v1.cpp)
set_target_properties(gtrader_plugin_sha256_v1 PROPERTIES
  POSITION_INDEPENDENT_CODE ON)
target_compile_features(gtrader_plugin_sha256_v1 PRIVATE cxx_std_20)
target_include_directories(gtrader_plugin_sha256_v1 PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_include_directories(gtrader_plugin_sha256_v1 PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
if(runtime_plugin_sha256_available)
  target_compile_definitions(gtrader_plugin_sha256_v1 PRIVATE
    GTRADER_RUNTIME_PLUGIN_SHA256_AVAILABLE)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(gtrader_plugin_sha256_v1 PUBLIC OpenSSL::Crypto)
  endif()
endif()
target_link_libraries(gtrader_partition_runtime PRIVATE
  gtrader_plugin_sha256_v1)
target_include_directories(gtrader_partition_runtime PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
add_executable(gtrader_plugin_helper_v1 src/plugin_helper_v1.cpp)
target_compile_features(gtrader_plugin_helper_v1 PRIVATE cxx_std_20)
target_include_directories(gtrader_plugin_helper_v1 PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
target_link_libraries(gtrader_plugin_helper_v1 PRIVATE
  gtrader_plugin_sha256_v1 ${CMAKE_DL_LIBS})
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_plugin_helper_v1 PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

if(GTRADER_RUNTIME_INSTALL)
  include(CMakePackageConfigHelpers)
  set(runtime_package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/GTraderRuntime")
  set(runtime_source_revision unknown)
  set(runtime_source_dirty unknown)
  find_package(Git QUIET)
  if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse --verify HEAD
      RESULT_VARIABLE runtime_git_revision_result OUTPUT_VARIABLE runtime_git_revision
      OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(runtime_git_revision_result EQUAL 0 AND runtime_git_revision MATCHES "^[0-9a-fA-F]+$")
      set(runtime_source_revision "${runtime_git_revision}")
      execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_SOURCE_DIR}" status --porcelain --untracked-files=no
        RESULT_VARIABLE runtime_git_status_result OUTPUT_VARIABLE runtime_git_status
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      if(runtime_git_status_result EQUAL 0)
        if(runtime_git_status STREQUAL "")
          set(runtime_source_dirty false)
        else()
          set(runtime_source_dirty true)
        endif()
      endif()
    endif()
  endif()
  if(CMAKE_CONFIGURATION_TYPES)
    set(runtime_build_configuration "multi-config")
  elseif(CMAKE_BUILD_TYPE)
    set(runtime_build_configuration "${CMAKE_BUILD_TYPE}")
  else()
    set(runtime_build_configuration unknown)
  endif()
  configure_file(cmake/GTraderRuntimeBuildIdentity.txt.in
    "${CMAKE_CURRENT_BINARY_DIR}/GTraderRuntimeBuildIdentity.txt" @ONLY)
  install(TARGETS gtrader_partition_runtime gtrader_plugin_sha256_v1
    EXPORT GTraderRuntimeTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
  install(FILES
    include/gtrader/runtime/approved_plugin_session_v1.hpp
    include/gtrader/runtime/durable_plugin_approval_v1.hpp
    include/gtrader/runtime/bounded_spsc_queue_v1.hpp
    include/gtrader/runtime/authenticated_tcp_port_v1.hpp
    include/gtrader/runtime/event_envelope.hpp
    include/gtrader/runtime/fixed_index_v1.hpp
    include/gtrader/runtime/hot_path_io_guard_v1.hpp
    include/gtrader/runtime/in_memory_partition_event_loop_v1.hpp
    include/gtrader/runtime/in_memory_partition_executor_v1.hpp
    include/gtrader/runtime/in_memory_partition_scheduler_v1.hpp
    include/gtrader/runtime/in_process_message_bus_v1.hpp
    include/gtrader/runtime/source_bound_unix_receiver_v1.hpp
    include/gtrader/runtime/journal_commit_v1.hpp
    include/gtrader/runtime/journal_file_io_v1.hpp
    include/gtrader/runtime/verified_file_cut_v1.hpp
    include/gtrader/runtime/journal_replay_v1.hpp
    include/gtrader/runtime/message_wire_v1.hpp
    include/gtrader/runtime/async_archive_worker_v1.hpp
    include/gtrader/runtime/service_thread_v1.hpp
    include/gtrader/runtime/checkpoint_service_v1.hpp
    include/gtrader/runtime/owner_archive_v1.hpp
    include/gtrader/runtime/replay_source_v1.hpp
    include/gtrader/runtime/replay_snapshot_v1.hpp
    include/gtrader/runtime/owner_replay_v1.hpp
    include/gtrader/runtime/replay_join_v1.hpp
    include/gtrader/runtime/plugin_abi_v1.h
    include/gtrader/runtime/plugin_abi_v1.hpp
    include/gtrader/runtime/plugin_approval_record_v1.hpp
    include/gtrader/runtime/plugin_digest_v1.hpp
    include/gtrader/runtime/plugin_operator_deployment_v1.hpp
    include/gtrader/runtime/plugin_process_v1.hpp
    include/gtrader/runtime/plugin_rollout_manifest_v1.hpp
    include/gtrader/runtime/single_producer_admission_v1.hpp
    include/gtrader/runtime/stream_message_port_v1.hpp
    include/gtrader/runtime/trading_application_host_v1.hpp
    include/gtrader/runtime/trading_application_host_group_v1.hpp
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/gtrader/runtime")
  install(TARGETS gtrader_plugin_helper_v1
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  install(FILES tests/owner_archive_v1_test.cpp tests/replay_snapshot_v1_test.cpp
    tests/replay_source_v1_test.cpp
    tests/owner_replay_v1_test.cpp tests/replay_join_v1_test.cpp tests/replay_timer_v1_test.cpp
    DESTINATION "${CMAKE_INSTALL_DOCDIR}/tests")
  install(FILES include/gtrader/runtime/detail/message_byte_order_v1.hpp
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/gtrader/runtime/detail")
  install(FILES README.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
  install(FILES tests/consumer/CMakeLists.txt tests/consumer/main.cpp
    DESTINATION "${CMAKE_INSTALL_DOCDIR}/tests/consumer")
  install(FILES tests/fixed_index_v1_test.cpp tests/journal_file_io_v1_test.cpp
    DESTINATION "${CMAKE_INSTALL_DOCDIR}/tests")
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
    "${CMAKE_CURRENT_BINARY_DIR}/GTraderRuntimeBuildIdentity.txt"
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
  add_executable(gtrader_verified_file_cut_v1_test
    tests/verified_file_cut_v1_test.cpp)
  target_link_libraries(gtrader_verified_file_cut_v1_test PRIVATE
    GTraderRuntime::runtime)
  target_compile_options(gtrader_verified_file_cut_v1_test PRIVATE -UNDEBUG)
  add_test(NAME verified_file_cut_v1 COMMAND gtrader_verified_file_cut_v1_test)
  set_tests_properties(verified_file_cut_v1 PROPERTIES TIMEOUT 15)
  add_executable(gtrader_plugin_digest_v1_test tests/plugin_digest_v1_test.cpp)
  target_link_libraries(gtrader_plugin_digest_v1_test PRIVATE
    GTraderRuntime::runtime)
  target_compile_options(gtrader_plugin_digest_v1_test PRIVATE -UNDEBUG)
  if(runtime_plugin_sha256_available)
    target_compile_definitions(gtrader_plugin_digest_v1_test PRIVATE
      GTRADER_EXPECT_PLUGIN_SHA256)
  endif()
  add_test(NAME plugin_digest_v1 COMMAND gtrader_plugin_digest_v1_test)
  if(runtime_plugin_sha256_available)
  add_executable(gtrader_approved_plugin_session_v1_test
    tests/approved_plugin_session_v1_test.cpp)
  target_include_directories(gtrader_approved_plugin_session_v1_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
  target_link_libraries(gtrader_approved_plugin_session_v1_test PRIVATE
    GTraderRuntime::runtime)
  target_compile_options(gtrader_approved_plugin_session_v1_test PRIVATE
    -UNDEBUG)
  add_test(NAME approved_plugin_session_v1
    COMMAND gtrader_approved_plugin_session_v1_test
    $<TARGET_FILE:gtrader_plugin_helper_v1>
    $<TARGET_FILE:gtrader_plugin_abi_quote_fixture>)
  # This success-path test launches a bounded helper process. Keep unrelated
  # CTest CPU load from consuming the helper's runtime deadline.
  set_tests_properties(approved_plugin_session_v1 PROPERTIES RUN_SERIAL TRUE)
  add_executable(gtrader_plugin_promotion_deployment_v1_test
    tests/plugin_promotion_deployment_v1_test.cpp)
  target_include_directories(gtrader_plugin_promotion_deployment_v1_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
  target_link_libraries(gtrader_plugin_promotion_deployment_v1_test PRIVATE
    GTraderRuntime::runtime)
  add_executable(gtrader_durable_plugin_approval_v1_test
    tests/durable_plugin_approval_v1_test.cpp)
  target_link_libraries(gtrader_durable_plugin_approval_v1_test PRIVATE
    GTraderRuntime::runtime)
  target_compile_options(gtrader_durable_plugin_approval_v1_test PRIVATE -UNDEBUG)
  add_test(NAME durable_plugin_approval_v1
    COMMAND gtrader_durable_plugin_approval_v1_test)
  add_library(gtrader_plugin_abi_quote_fixture MODULE
    tests/fixtures/plugin_abi_v1_fixture.cpp)
  add_library(gtrader_plugin_abi_second_fixture MODULE
    tests/fixtures/plugin_abi_v1_fixture.cpp)
  add_library(gtrader_plugin_abi_crash_fixture MODULE
    tests/fixtures/plugin_abi_v1_fixture.cpp)
  add_library(gtrader_plugin_abi_wrong_abi_fixture MODULE
    tests/fixtures/plugin_abi_v1_fixture.cpp)
  add_library(gtrader_plugin_abi_hang_fixture MODULE
    tests/fixtures/plugin_abi_v1_fixture.cpp)
  target_compile_definitions(gtrader_plugin_abi_second_fixture PRIVATE
    GTRADER_PLUGIN_FIXTURE_SECOND_DOMAIN)
  target_compile_definitions(gtrader_plugin_abi_crash_fixture PRIVATE
    GTRADER_PLUGIN_FIXTURE_CRASH)
  target_compile_definitions(gtrader_plugin_abi_wrong_abi_fixture PRIVATE
    GTRADER_PLUGIN_FIXTURE_WRONG_ABI)
  target_compile_definitions(gtrader_plugin_abi_hang_fixture PRIVATE
    GTRADER_PLUGIN_FIXTURE_HANG)
  foreach(fixture IN ITEMS gtrader_plugin_abi_quote_fixture
                           gtrader_plugin_abi_second_fixture
                           gtrader_plugin_abi_crash_fixture
                           gtrader_plugin_abi_wrong_abi_fixture
                           gtrader_plugin_abi_hang_fixture)
    target_compile_features(${fixture} PRIVATE cxx_std_20)
    target_include_directories(${fixture} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
  endforeach()
  add_executable(gtrader_plugin_helper_v1_test tests/plugin_helper_v1_test.cpp)
  target_compile_features(gtrader_plugin_helper_v1_test PRIVATE cxx_std_20)
  target_include_directories(gtrader_plugin_helper_v1_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
  target_compile_options(gtrader_plugin_helper_v1_test PRIVATE -UNDEBUG)
  target_link_libraries(gtrader_plugin_helper_v1_test PRIVATE
    gtrader_plugin_sha256_v1)
  add_test(NAME plugin_helper_v1 COMMAND gtrader_plugin_helper_v1_test
    $<TARGET_FILE:gtrader_plugin_helper_v1>
    $<TARGET_FILE:gtrader_plugin_abi_quote_fixture>
    $<TARGET_FILE:gtrader_plugin_abi_second_fixture>
    $<TARGET_FILE:gtrader_plugin_abi_crash_fixture>
    $<TARGET_FILE:gtrader_plugin_abi_wrong_abi_fixture>)
  set_tests_properties(plugin_helper_v1 PROPERTIES TIMEOUT 30)
  add_executable(gtrader_plugin_process_v1_test tests/plugin_process_v1_test.cpp)
  target_compile_features(gtrader_plugin_process_v1_test PRIVATE cxx_std_20)
  target_compile_options(gtrader_plugin_process_v1_test PRIVATE -UNDEBUG)
  target_include_directories(gtrader_plugin_process_v1_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/internal/include")
  target_link_libraries(gtrader_plugin_process_v1_test PRIVATE
    GTraderRuntime::runtime gtrader_plugin_sha256_v1)
  add_test(NAME plugin_process_v1 COMMAND gtrader_plugin_process_v1_test
    $<TARGET_FILE:gtrader_plugin_helper_v1>
    $<TARGET_FILE:gtrader_plugin_abi_quote_fixture>
    $<TARGET_FILE:gtrader_plugin_abi_second_fixture>
    $<TARGET_FILE:gtrader_plugin_abi_crash_fixture>
    $<TARGET_FILE:gtrader_plugin_abi_hang_fixture>)
  set_tests_properties(plugin_process_v1 PROPERTIES TIMEOUT 30)
  endif()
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
                             in_memory_partition_scheduler_v1
                             trading_application_host_v1
                             trading_application_host_group_v1
                             service_thread_v1
                             bounded_spsc_queue_v1
                             fixed_index_v1
                             single_producer_admission_v1
                             journal_commit_v1
                             journal_file_io_v1
                             journal_replay_v1
                             owner_archive_v1
                             replay_source_v1
                             replay_snapshot_v1
                             owner_replay_v1
                             replay_join_v1
                             replay_timer_v1
                             message_wire_v1
                             plugin_abi_v1
                             plugin_approval_record_v1
                             plugin_rollout_manifest_v1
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
  set_tests_properties(owner_archive_v1 PROPERTIES TIMEOUT 30)
  set_tests_properties(trading_application_host_group_v1 PROPERTIES TIMEOUT 30)
  if(GTRADER_RUNTIME_INSTALL)
    function(add_runtime_consumer_test name stage)
      add_test(NAME "${name}" COMMAND "${CMAKE_COMMAND}"
        "-Dstage=${stage}"
        "-Druntime_build=${CMAKE_CURRENT_BINARY_DIR}"
        "-Druntime_source=${CMAKE_CURRENT_SOURCE_DIR}"
        "-Dconsumer_dir=${CMAKE_INSTALL_DOCDIR}/tests/consumer"
        "-Druntime_includedir=${CMAKE_INSTALL_INCLUDEDIR}"
        "-Druntime_bindir=${CMAKE_INSTALL_BINDIR}"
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
