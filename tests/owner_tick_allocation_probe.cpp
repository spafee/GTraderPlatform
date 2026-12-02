#include <cstddef>
#include <cstdlib>
#include <new>

thread_local bool count_owner_allocation{};
thread_local std::size_t owner_allocations{};

void* operator new(std::size_t size) {
  if (count_owner_allocation) ++owner_allocations;
  if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value,std::size_t) noexcept { std::free(value); }
void* operator new[](std::size_t size) {
  if (count_owner_allocation) ++owner_allocations;
  if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}
void operator delete[](void* value) noexcept { std::free(value); }
void operator delete[](void* value,std::size_t) noexcept { std::free(value); }
