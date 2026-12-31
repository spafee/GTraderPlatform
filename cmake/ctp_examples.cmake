cmake_minimum_required(VERSION 3.20)
project(OfflineCtpClients LANGUAGES CXX)
enable_testing()
find_package(Threads REQUIRED)
set(GTRADER_CTP_INCLUDE "" CACHE PATH "Matching SDK headers supplied by the client")
get_filename_component(package "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

function(client name library)
  add_library(${library} SHARED IMPORTED)
  if(WIN32)
    set_target_properties(${library} PROPERTIES
      IMPORTED_LOCATION "${package}/bin/${library}.dll"
      IMPORTED_IMPLIB "${package}/lib/${CMAKE_IMPORT_LIBRARY_PREFIX}${library}${CMAKE_IMPORT_LIBRARY_SUFFIX}")
    target_compile_definitions(${library} INTERFACE WIN32 ISLIB)
  else()
    set_target_properties(${library} PROPERTIES
      IMPORTED_LOCATION "${package}/lib/${library}${CMAKE_SHARED_LIBRARY_SUFFIX}")
  endif()
  add_executable(${name} ${name}.cpp)
  target_compile_features(${name} PRIVATE cxx_std_17)
  target_include_directories(${name} SYSTEM PRIVATE "${GTRADER_CTP_INCLUDE}")
  target_link_libraries(${name} PRIVATE ${library} Threads::Threads)
  if(WIN32)
    add_custom_command(TARGET ${name} POST_BUILD
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:${library}>" "$<TARGET_FILE_DIR:${name}>"
      VERBATIM)
  endif()
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 30)
endfunction()
client(ctp_client_example thosttraderapi_se)
client(md_client_example thostmduserapi_se)
