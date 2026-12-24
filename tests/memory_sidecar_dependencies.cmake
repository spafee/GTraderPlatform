# An unused static library can still appear on the link line without leaving
# any symbols in the executable. Check both the link contract and the artifacts.
if(NOT WRITER_LINKS STREQUAL "gtrader_memory_execution_sim"
   OR NOT WRITER_INTERFACE STREQUAL "gtrader_memory_execution_sim"
   OR NOT PROGRAM_LINKS STREQUAL "gtrader_memory_sidecar_sim")
  message(FATAL_ERROR "Unexpected sidecar dependencies: ${WRITER_LINKS}, ${WRITER_INTERFACE}, ${PROGRAM_LINKS}")
endif()
foreach(file IN ITEMS "${LIBRARY}" "${PROGRAM}")
  execute_process(COMMAND "${NM}" -g "${file}"
    RESULT_VARIABLE status OUTPUT_VARIABLE symbols)
  if(NOT status EQUAL 0 OR NOT symbols MATCHES "MemorySidecarV1")
    message(FATAL_ERROR "Cannot verify the sidecar writer in ${file}")
  endif()
  if(symbols MATCHES "Gro1|Gro2|DurableRouteOutbox|CrossingHoldHandoff|Grc2RouteOutbox|DurableGrc1RouteOutbox|CounterRecoveryV1|CounterSendFenceV1|LeasedCounterV1|SimulatedReceiverLeaseV1|SimulatedEpochFenceV1")
    message(FATAL_ERROR "Unexpected takeover dependency in ${file}: ${CMAKE_MATCH_0}")
  endif()
endforeach()
