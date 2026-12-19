set(work "${runtime_build}/sdk-consumer-${stage}-${config}")
set(prefix "${work}/relocated prefix")
file(REMOVE_RECURSE "${work}")

if(stage STREQUAL "archive")
  execute_process(COMMAND "${CMAKE_CPACK_COMMAND}"
    --config "${runtime_build}/CPackConfig.cmake" -C "${config}" -B "${work}"
    COMMAND_ERROR_IS_FATAL ANY)
  file(GLOB archives "${work}/*.tar.gz")
  list(LENGTH archives archive_count)
  if(NOT archive_count EQUAL 1)
    message(FATAL_ERROR "Expected one Runtime SDK archive, found ${archive_count}")
  endif()
  list(GET archives 0 archive)
  file(SHA256 "${archive}" checksum)
  file(READ "${archive}.sha256" checksum_file)
  if(NOT checksum_file MATCHES "^${checksum} ")
    message(FATAL_ERROR "The Runtime SDK archive checksum does not match")
  endif()
  file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${work}/unpacked")
  get_filename_component(archive_name "${archive}" NAME)
  if(config)
    string(APPEND archive_basename "-${config}")
  endif()
  if(NOT archive_name STREQUAL "${archive_basename}.tar.gz")
    message(FATAL_ERROR "Unexpected Runtime SDK archive name: ${archive_name}")
  endif()
  string(REGEX REPLACE "[.]tar[.]gz$" "" unpacked_name "${archive_name}")
  file(RENAME "${work}/unpacked/${unpacked_name}" "${prefix}")
else()
  execute_process(COMMAND "${CMAKE_COMMAND}" --install "${runtime_build}"
    --prefix "${work}/stage" --config "${config}"
    COMMAND_ERROR_IS_FATAL ANY)
  file(RENAME "${work}/stage" "${prefix}")
endif()

file(READ "${prefix}/${package_dir}/GTraderRuntimeTargets.cmake"
  exported_targets)
string(FIND "${exported_targets}" "${runtime_source}" source_path_at)
if(NOT source_path_at EQUAL -1)
  message(FATAL_ERROR "The installed Runtime target leaks the source path")
endif()
foreach(internal_header IN ITEMS retirement_publication_fence.hpp
    simulated_epoch_fence_v1.hpp)
  if(EXISTS "${prefix}/include/gtrader/runtime/${internal_header}")
    message(FATAL_ERROR "The SDK installed a platform-internal header")
  endif()
endforeach()
if(NOT EXISTS "${prefix}/include/gtrader/runtime/plugin_process_v1.hpp")
  message(FATAL_ERROR "The SDK omitted the common plugin process API")
endif()
if(NOT EXISTS "${prefix}/include/gtrader/runtime/fixed_index_v1.hpp")
  message(FATAL_ERROR "The SDK omitted the fixed index API")
endif()
if(NOT EXISTS "${prefix}/${runtime_bindir}/gtrader_plugin_helper_v1")
  message(FATAL_ERROR "The SDK omitted the common plugin helper")
endif()

execute_process(COMMAND "${CMAKE_COMMAND}"
  -S "${prefix}/${consumer_dir}" -B "${work}/consumer-build" -G "${generator}"
  -DGTRADER_TEST_MEMORY_API=ON
  "-DCMAKE_CXX_COMPILER=${compiler}" "-DCMAKE_BUILD_TYPE=${config}"
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  "-DCMAKE_PREFIX_PATH=${prefix}"
  -Drequire_owner_replay=ON
  -Drequire_journal_comparison=ON
  "-Dexpected_package_dir=${prefix}/${package_dir}"
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${work}/consumer-build"
  --config "${config}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir
  "${work}/consumer-build" -C "${config}" --output-on-failure
  COMMAND_ERROR_IS_FATAL ANY)

set(identity_path "${prefix}/${package_dir}/GTraderRuntimeBuildIdentity.txt")
file(READ "${identity_path}" valid_identity)
string(REGEX REPLACE "compiler_id=[^\n]+" "compiler_id=" invalid_identity
  "${valid_identity}")
file(WRITE "${identity_path}" "${invalid_identity}")
execute_process(COMMAND "${CMAKE_COMMAND}"
  -S "${prefix}/${consumer_dir}" -B "${work}/invalid-identity" -G "${generator}"
  "-DCMAKE_CXX_COMPILER=${compiler}" "-DCMAKE_BUILD_TYPE=${config}"
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  "-DCMAKE_PREFIX_PATH=${prefix}"
  "-Dexpected_package_dir=${prefix}/${package_dir}"
  RESULT_VARIABLE invalid_identity_result
  OUTPUT_VARIABLE invalid_identity_stdout ERROR_VARIABLE invalid_identity_stderr)
file(WRITE "${identity_path}" "${valid_identity}")
set(invalid_identity_output "${invalid_identity_stdout}\n${invalid_identity_stderr}")
if(invalid_identity_result EQUAL 0 OR
    NOT invalid_identity_output MATCHES "missing or empty compiler_id")
  message(FATAL_ERROR
    "The installed consumer accepted an empty compiler identity field:\n${invalid_identity_output}")
endif()

execute_process(COMMAND "${CMAKE_COMMAND}"
  -S "${prefix}/${consumer_dir}" -B "${work}/wrong-version" -G "${generator}"
  "-DCMAKE_CXX_COMPILER=${compiler}" "-DCMAKE_BUILD_TYPE=${config}"
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  "-DCMAKE_PREFIX_PATH=${prefix}"
  -Drequested_runtime_version=0.1.1
  RESULT_VARIABLE wrong_version_result
  OUTPUT_VARIABLE wrong_version_stdout ERROR_VARIABLE wrong_version_stderr)
set(wrong_version_output "${wrong_version_stdout}\n${wrong_version_stderr}")
if(wrong_version_result EQUAL 0 OR
    NOT wrong_version_output MATCHES "GTraderRuntime" OR
    NOT wrong_version_output MATCHES "0[.]1[.]1" OR
    NOT wrong_version_output MATCHES "not accepted|not compatible|exactly matches")
  message(FATAL_ERROR
    "The installed Runtime did not reject the incompatible version as expected:\n${wrong_version_output}")
endif()

file(MAKE_DIRECTORY "${work}/empty-prefix")
execute_process(COMMAND "${CMAKE_COMMAND}"
  -S "${prefix}/${consumer_dir}" -B "${work}/missing-package" -G "${generator}"
  "-DCMAKE_CXX_COMPILER=${compiler}" "-DCMAKE_BUILD_TYPE=${config}"
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  "-DCMAKE_PREFIX_PATH=${work}/empty-prefix"
  "-DCMAKE_FIND_ROOT_PATH=${work}/empty-prefix"
  -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY
  RESULT_VARIABLE missing_package_result
  OUTPUT_VARIABLE missing_package_stdout ERROR_VARIABLE missing_package_stderr)
set(missing_package_output "${missing_package_stdout}\n${missing_package_stderr}")
if(missing_package_result EQUAL 0 OR
    NOT missing_package_output MATCHES "GTraderRuntime" OR
    NOT missing_package_output MATCHES "Could not find a package configuration file|Could not find a configuration file for package")
  message(FATAL_ERROR
    "The missing Runtime package did not produce the expected diagnostic:\n${missing_package_output}")
endif()
