cmake_minimum_required(VERSION 3.20)
project(RuntimeConsumer LANGUAGES CXX)

enable_testing()
if(NOT DEFINED requested_runtime_version)
  set(requested_runtime_version 0.1.0)
endif()
find_package(GTraderRuntime ${requested_runtime_version} EXACT CONFIG REQUIRED)
if(NOT EXISTS "${GTraderRuntime_PLUGIN_HELPER_V1}")
  message(FATAL_ERROR "Runtime helper did not resolve from the relocated package")
endif()
if(NOT EXISTS "${GTraderRuntime_BUILD_IDENTITY}")
  message(FATAL_ERROR "Runtime build identity did not resolve from the relocated package")
endif()
file(REAL_PATH "${GTraderRuntime_BUILD_IDENTITY}" identity_real_path)
file(REAL_PATH "${GTraderRuntime_DIR}" package_dir_real_path)
cmake_path(IS_PREFIX package_dir_real_path "${identity_real_path}" NORMALIZE identity_is_in_package)
if(NOT identity_is_in_package)
  message(FATAL_ERROR "Runtime build identity resolved outside the relocated package")
endif()
file(READ "${GTraderRuntime_BUILD_IDENTITY}" runtime_identity)
foreach(identity_field IN ITEMS
    "schema=GTraderRuntimeBuildIdentityV1"
    "package_version=0.1.0"
    "source_revision="
    "source_dirty="
    "compiler_id="
    "compiler_version="
    "target_system="
    "target_processor="
    "build_configuration="
    "package_version_compatibility=EXACT"
    "cpp_abi_stability=NONE")
  string(FIND "${runtime_identity}" "${identity_field}" identity_field_at)
  if(identity_field_at EQUAL -1)
    message(FATAL_ERROR "Runtime build identity is missing field ${identity_field}")
  endif()
endforeach()
if(DEFINED expected_package_dir AND NOT GTraderRuntime_DIR STREQUAL expected_package_dir)
  message(FATAL_ERROR "Runtime package resolved outside the relocated prefix: ${GTraderRuntime_DIR}")
endif()
add_executable(runtime_consumer main.cpp)
target_link_libraries(runtime_consumer PRIVATE GTraderRuntime::runtime)
add_test(NAME runtime_consumer COMMAND runtime_consumer)
