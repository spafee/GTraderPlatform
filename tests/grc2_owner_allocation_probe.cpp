#include <cstddef>
#include <cstdlib>
#include <new>

namespace gtrader::test {

thread_local bool count_owner_allocations{};
thread_local std::size_t owner_allocations{};

} // namespace gtrader::test

// Keep the replacement allocator in a separate translation unit. GCC's
// mismatch analysis can otherwise see through delete to free at callers
// whose matching replacement new has already been inlined differently.
void* operator new(std::size_t size) {
  if (gtrader::test::count_owner_allocations) ++gtrader::test::owner_allocations;
  if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}

void operator delete(void* value) noexcept {
  std::free(value);
}

void operator delete(void* value,std::size_t) noexcept {
  std::free(value);
}
