#include "memory_business_internal.hpp"

namespace gtrader::execution_projection::business {

// A compact block retains every bit of every published word. No disk lookup
// is needed for late corrections, duplicate reports or an independent Cut.
namespace {
U mask_of(const std::array<U,48>& words) {
  U bits=0;
  for (unsigned i=0;i<words.size();++i) bits|=U(words[i]!=0)<<i;
  return bits;
}
}

Row HistoryRows::Packed::read(std::size_t index) const noexcept {
  Row row{};
  const U* in=words.data()+offsets[index];
  const auto expand=[&](auto& values) {
    U bits=*in++;
    while (bits) {
      values[std::countr_zero(bits)]=*in++;
      bits&=bits-1;
    }
  };
  expand(row.input);
  expand(row.result);
  return row;
}

void HistoryRows::reserve(std::size_t capacity) {
  capacity_=capacity;
  const auto n=capacity/block_size+(capacity%block_size!=0);
  blocks_=std::make_unique<Block[]>(n);
  for (std::size_t i=0;i<n;++i) {
    const auto count=std::min(block_size,capacity-i*block_size);
    blocks_[i].raw=std::make_unique_for_overwrite<Row[]>(count);
  }
}

Row HistoryRows::operator[](std::size_t i) const noexcept {
  const auto& block=blocks_[i/block_size];
  const auto offset=i%block_size;
  if (const auto* packed=block.published.load(std::memory_order_acquire))
    return packed->read(offset);
  // An owner can read the old page only while registered. With sequential
  // consistency either the writer sees the registration or this second
  // test sees the replacement. No deallocation on the reading thread.
  block.readers.fetch_add(1);
  const auto* packed=block.published.load();
  const auto row=packed ? packed->read(offset) : block.raw[offset];
  block.readers.fetch_sub(1);
  return row;
}

void HistoryRows::retire(std::size_t confirmed) noexcept {
  // Only the cold writer mutates block ownership. Delay reclamation without
  // waiting for readers. The final partial block stays open for future rows.
  while (retired_+block_size<=confirmed) {
    auto& block=blocks_[retired_/block_size];
    if (!block.image) {
      try {
        auto packed=std::make_unique<Packed>();
        std::size_t count=2*block_size;
        for (std::size_t i=0;i<block_size;++i) {
          const auto& r=block.raw[i];
          count+=std::popcount(mask_of(r.input))+std::popcount(mask_of(r.result));
        }
        if (count*sizeof(U)+sizeof(Packed)>=block_size*sizeof(Row)) {
          retired_+=block_size;
          continue;
        }
        packed->words.reserve(count);
        const auto encode=[&](const auto& values) {
          U bits=mask_of(values);
          packed->words.push_back(bits);
          while (bits) {
            packed->words.push_back(values[std::countr_zero(bits)]);
            bits&=bits-1;
          }
        };
        for (std::size_t i=0;i<block_size;++i) {
          packed->offsets[i]=static_cast<std::uint32_t>(packed->words.size());
          encode(block.raw[i].input);
          encode(block.raw[i].result);
          if (packed->read(i)!=block.raw[i]) return;
        }
        block.image=std::move(packed);
        block.published.store(block.image.get());
      } catch (const std::bad_alloc&) {
        // Retention is safe under pressure. Never discard the only copy.
        return;
      }
    }
    if (block.readers.load()) return;
    block.raw.reset();
    retired_+=block_size;
    reclaimed_.fetch_add(block_size*sizeof(Row)-sizeof(Packed)-
        block.image->words.capacity()*sizeof(U),std::memory_order_release);
  }
}

} // namespace gtrader::execution_projection::business
