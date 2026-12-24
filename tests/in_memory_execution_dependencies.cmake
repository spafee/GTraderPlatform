# Unused static libraries can disappear from the final symbol table.
set(expected "GTraderRuntime::runtime;Threads::Threads")
if(NOT CORE_LINKS STREQUAL expected OR NOT CORE_INTERFACE STREQUAL expected
    OR NOT PROGRAM_LINKS STREQUAL "gtrader_memory_execution_sim")
  message(FATAL_ERROR "Unexpected trading dependencies: ${CORE_LINKS}, ${CORE_INTERFACE}, ${PROGRAM_LINKS}")
endif()

# The archive includes untaken branches. The tiny executable forces the linker
# to resolve the quote, risk, gateway, position and queue operations together.
foreach(file IN ITEMS "${LIBRARY}" "${PROGRAM}")
  execute_process(COMMAND "${NM}" -g "${file}"
    RESULT_VARIABLE status OUTPUT_VARIABLE symbols)
  if(NOT status EQUAL 0 OR NOT symbols)
    message(FATAL_ERROR "Unable to inspect ${file}")
  endif()
  string(REPLACE "\n" ";" lines "${symbols}")
  # CMake 3.20 limits capture groups. Use optional characters for the
  # positional and vector variants of read and write.
  foreach(line IN LISTS lines)
    if(line MATCHES "Durable|Journal|Gro1|Gro2|Grc2|RetirementPublicationFence|StorageOwner|[Ff]ilesystem|fstream|_filebuf"
        OR line MATCHES "(^|[ \t])_*(open(at2?)?|fopen|close|fclose|p?readv?|p?writev?|fread|fwrite|fsync|fdatasync|sync|fflush|mmap|msync|flock|fcntl|f?stat(at)?|lstat|access|unlink|rename|socket|connect|send|recv|poll|select|syscall|pthread_mutex_lock|pthread_cond_wait)(64)?([@$.]|$)")
      message(FATAL_ERROR "Unexpected trading dependency in ${file} ${line}")
    endif()
  endforeach()
endforeach()
