#include <cstddef>
#include <cstdlib>
#include <new>

namespace gtrader::test {

thread_local bool count_owner_allocations{};
thread_local bool fail_next_allocation{};
thread_local std::size_t fail_allocation_at_least{};
thread_local std::size_t owner_allocations{},owner_deallocations{},owner_allocated_bytes{};

} // namespace gtrader::test

// Keep the replacement allocator in a separate translation unit. GCC's
// mismatch analysis can otherwise see through delete to free at callers
// whose matching replacement new has already been inlined differently.
namespace {
void* allocate(std::size_t size,std::size_t alignment=0) {
  auto& threshold=gtrader::test::fail_allocation_at_least;
  if (threshold && size>=threshold) {
    threshold=0;
    throw std::bad_alloc();
  }
  if (gtrader::test::fail_next_allocation) {
    gtrader::test::fail_next_allocation=false;
    throw std::bad_alloc();
  }
  if (gtrader::test::count_owner_allocations) {
    ++gtrader::test::owner_allocations;
    gtrader::test::owner_allocated_bytes+=size;
  }
  if (!size) size=1;
  if (alignment) {
    void* value=nullptr;
    if (::posix_memalign(&value,alignment,size)==0) return value;
  } else if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}

void release(void* value) noexcept {
  if (value && gtrader::test::count_owner_allocations) ++gtrader::test::owner_deallocations;
  std::free(value);
}
} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size,std::align_val_t alignment) {
  return allocate(size,static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size,std::align_val_t alignment) {
  return allocate(size,static_cast<std::size_t>(alignment));
}
void operator delete(void* value) noexcept { release(value); }
void operator delete[](void* value) noexcept { release(value); }
void operator delete(void* value,std::size_t) noexcept { release(value); }
void operator delete[](void* value,std::size_t) noexcept { release(value); }
void operator delete(void* value,std::align_val_t) noexcept { release(value); }
void operator delete[](void* value,std::align_val_t) noexcept { release(value); }
void operator delete(void* value,std::size_t,std::align_val_t) noexcept { release(value); }
void operator delete[](void* value,std::size_t,std::align_val_t) noexcept { release(value); }
