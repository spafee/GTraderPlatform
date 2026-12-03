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

execute_process(COMMAND "${CMAKE_COMMAND}"
  -S "${prefix}/${consumer_dir}" -B "${work}/consumer-build" -G "${generator}"
  "-DCMAKE_CXX_COMPILER=${compiler}" "-DCMAKE_BUILD_TYPE=${config}"
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  "-DCMAKE_PREFIX_PATH=${prefix}"
  "-Dexpected_package_dir=${prefix}/${package_dir}"
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${work}/consumer-build"
  --config "${config}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir
  "${work}/consumer-build" -C "${config}" --output-on-failure
  COMMAND_ERROR_IS_FATAL ANY)
