#pragma once

// One translation unit per test executable, with failure injection scoped
// to the calling thread and disabled for normal operation.
#include <cstdlib>
#include <new>

namespace {
thread_local int fail_after = -1;
}

void* operator new(std::size_t size) {
  if (fail_after == 0) {
    fail_after = -1;
    throw std::bad_alloc();
  }
  if (fail_after > 0) --fail_after;
  if (auto* ptr = std::malloc(size ? size : 1)) return ptr;
  throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
