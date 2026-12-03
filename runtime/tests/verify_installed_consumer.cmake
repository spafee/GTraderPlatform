set(work "${runtime_build}/installed-consumer-${config}")
file(REMOVE_RECURSE "${work}")
execute_process(COMMAND "${CMAKE_COMMAND}" --install "${runtime_build}"
  --prefix "${work}/stage" --config "${config}"
  COMMAND_ERROR_IS_FATAL ANY)
file(RENAME "${work}/stage" "${work}/relocated prefix")
execute_process(COMMAND "${CMAKE_COMMAND}"
  -S "${consumer_source}" -B "${work}/consumer-build" -G "${generator}"
  "-DCMAKE_CXX_COMPILER=${compiler}" "-DCMAKE_BUILD_TYPE=${config}"
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  "-DCMAKE_PREFIX_PATH=${work}/relocated prefix"
  "-Dexpected_package_dir=${work}/relocated prefix/${package_dir}"
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${work}/consumer-build"
  --config "${config}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir
  "${work}/consumer-build" -C "${config}" --output-on-failure
  COMMAND_ERROR_IS_FATAL ANY)
