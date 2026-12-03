add_executable(gtrader_remote_fencing_sim_v1 remote_fencing_sim_v1.cpp)
target_link_libraries(gtrader_remote_fencing_sim_v1 PRIVATE gtrader_fencing_sim)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gtrader_remote_fencing_sim_v1 PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
endif()

if(BUILD_TESTING)
  add_test(NAME remote_fencing_sim_v1
    COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/remote_fencing_sim_v1_test.sh"
            "$<TARGET_FILE:gtrader_remote_fencing_sim_v1>")
  set_tests_properties(remote_fencing_sim_v1 PROPERTIES TIMEOUT 30)
endif()
