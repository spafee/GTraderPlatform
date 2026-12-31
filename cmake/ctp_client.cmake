# A portable build of the same in-memory OMS and API implementations.
# The full runtime, storage services and transport adapters are not dependencies.
set(GTRADER_CTP_INCLUDE "" CACHE PATH "Directory of the four original CTP SDK headers")
foreach(header IN ITEMS TraderApi MdApi UserApiDataType UserApiStruct)
  if(NOT EXISTS "${GTRADER_CTP_INCLUDE}/ThostFtdc${header}.h")
    message(FATAL_ERROR "Set GTRADER_CTP_INCLUDE to the SDK directory containing ThostFtdc${header}.h")
  endif()
endforeach()
set(GTRADER_TRADER_API_INCLUDE "${GTRADER_CTP_INCLUDE}" CACHE PATH "Trader SDK" FORCE)
set(GTRADER_MD_API_INCLUDE "${GTRADER_CTP_INCLUDE}" CACHE PATH "Market data SDK" FORCE)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
if(UNIX AND NOT APPLE)
  set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
endif()
add_library(gtrader_memory_execution_sim STATIC applications/trading_sim/src/preallocated_risk_oms_v1.cpp)
target_include_directories(gtrader_memory_execution_sim PUBLIC
  runtime/include schemas/include applications/trading_sim/include
  applications/oms/include applications/risk/include applications/execution_facts/include)
target_link_libraries(gtrader_memory_execution_sim PUBLIC Threads::Threads)
add_subdirectory(applications/trading_api)
add_subdirectory(applications/market_data_api)

install(TARGETS thosttraderapi_se thostmduserapi_se
  RUNTIME DESTINATION bin LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
# The original SDK is supplied by the consumer, never redistributed here.
install(FILES applications/market_data_api/include/ThostFtdcMdReplay.h DESTINATION include)
install(FILES applications/trading_api/include/ThostFtdcTraderApiEx.h
  "${CMAKE_BINARY_DIR}/applications/trading_api/ThostFtdcTraderReplay.h" DESTINATION include)
install(FILES applications/trading_api/ctp_client_example.cpp
  applications/market_data_api/md_client_example.cpp DESTINATION examples)
install(FILES cmake/ctp_examples.cmake DESTINATION examples RENAME CMakeLists.txt)
install(FILES applications/market_data_api/README.md DESTINATION .)
