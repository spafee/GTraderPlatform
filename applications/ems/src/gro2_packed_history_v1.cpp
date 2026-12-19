#include "gro2_packed_history_v1.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace gtrader::ems::detail {
namespace {
using Bytes=std::vector<std::uint8_t>;
using View=std::span<const std::uint8_t>;
constexpr std::size_t kLimit=32U*1024U*1024U;
constexpr std::size_t kFrame=Gro2FrameV1{}.size();
constexpr std::size_t kColumns=1+Gro2RecordV1{}.fields.size();
constexpr std::array<std::uint8_t,4> kMagic{'G','2','Z','1'};

// G2Z1: magic, big-endian u32 frame count, then one descriptor per
// column of the even frames and (if present) the odd frames. Column 0
// is version:kind as two u16 values. Remaining columns are the GRO2 fields.
// Raw words follow the descriptors in original frame and column order.
// Parity is positional only. No pairing or order of kinds is assumed.
enum class Mode : std::uint8_t { Zero,Constant,Affine,Raw };
struct Column {
  Mode mode{};
  std::uint64_t base{},step{};

  // Unsigned arithmetic intentionally wraps, including for decreasing values.
  void observe(std::size_t row,std::uint64_t value) noexcept {
    if (row==0) {
      base=value;
      mode=value ? Mode::Constant : Mode::Zero;
    } else if (row==1) {
      step=value-base;
      if (step) mode=Mode::Affine;
    } else if (value!=base+step*row) {
      mode=Mode::Raw;
    }
  }
};
using Columns=std::array<std::array<Column,kColumns>,2>;

bool valid_size(std::size_t bytes) noexcept {
  return bytes && bytes<=kLimit && bytes%kFrame==0;
}

void put(Bytes& bytes,std::uint64_t value,unsigned width=8) {
  while (width) bytes.push_back(static_cast<std::uint8_t>(value>>(8*--width)));
}

std::uint64_t word(View bytes) noexcept {
  std::uint64_t value=0;
  for (auto byte:bytes) value=(value<<8)|byte;
  return value;
}

bool take(View& bytes,std::uint64_t& value) noexcept {
  if (bytes.size()<8) return false;
  value=word(bytes.first<8>());
  bytes=bytes.subspan<8>();
  return true;
}

std::size_t raw_word_count(const Columns& columns,std::size_t count) noexcept {
  std::size_t words=0;
  for (std::size_t lane=0;lane<2;++lane)
    for (const auto& column:columns[lane])
      if (column.mode==Mode::Raw) words+=(count+1-lane)/2;
  return words;
}
} // namespace

std::optional<Bytes> pack_history_v1(View canonical) noexcept try {
  if (!valid_size(canonical.size())) return std::nullopt;
  const auto count=canonical.size()/kFrame;
  Columns columns{};
  for (std::size_t i=0;i<count;++i) {
    const auto frame=canonical.subspan(i*kFrame,kFrame);
    const auto record=decode_gro2(frame);
    if (!record) return std::nullopt;
    auto& lane=columns[i%2];
    lane[0].observe(i/2,(std::uint64_t{record->version}<<16) |
        static_cast<std::uint16_t>(record->kind));
    for (std::size_t j=1;j<kColumns;++j) lane[j].observe(i/2,record->fields[j-1]);
  }

  Bytes packed(kMagic.begin(),kMagic.end());
  put(packed,count,4);
  for (std::size_t lane=0;lane<2 && lane<count;++lane) {
    for (const auto& column:columns[lane]) {
      packed.push_back(static_cast<std::uint8_t>(column.mode));
      if (column.mode==Mode::Constant || column.mode==Mode::Affine) put(packed,column.base);
      if (column.mode==Mode::Affine) put(packed,column.step);
    }
  }
  const auto words=raw_word_count(columns,count);
  if (words>(kLimit-packed.size())/8) return std::nullopt;
  if (words) {
    packed.reserve(packed.size()+8*words);
    // Reuse the validated big-endian field bytes, with zero extension for
    // the 32-bit version/kind word. Exclude framing, CRC and commit marker.
    static_assert(kFrame==12+8*(kColumns-1)+8);
    for (std::size_t i=0;i<count;++i) {
      const auto frame=canonical.subspan(i*kFrame,kFrame);
      const auto& lane=columns[i%2];
      if (lane[0].mode==Mode::Raw) put(packed,word(frame.subspan<8,4>()));
      for (std::size_t j=1;j<kColumns;++j) {
        if (lane[j].mode!=Mode::Raw) continue;
        const auto field=frame.subspan(12+8*(j-1),8);
        packed.insert(packed.end(),field.begin(),field.end());
      }
    }
  }
  return packed;
} catch (...) {
  return std::nullopt;
}

namespace {
bool read_layout(View& packed,std::size_t logical_bytes,Columns& columns) noexcept {
  if (!valid_size(logical_bytes) || packed.size()<8 || packed.size()>kLimit ||
      !std::equal(kMagic.begin(),kMagic.end(),packed.begin())) return false;
  const auto count=logical_bytes/kFrame;
  if (word(packed.subspan<4,4>())!=count) return false;
  packed=packed.subspan<8>();
  for (std::size_t lane=0;lane<2 && lane<count;++lane) {
    const auto rows=(count+1-lane)/2;
    for (auto& column:columns[lane]) {
      if (packed.empty()) return false;
      column.mode=static_cast<Mode>(packed.front());
      packed=packed.subspan<1>();
      switch (column.mode) {
        case Mode::Zero: break;
        case Mode::Constant:
          if (!take(packed,column.base) || !column.base) return false;
          break;
        case Mode::Affine:
          if (rows<2 || !take(packed,column.base) ||
              !take(packed,column.step) || !column.step) return false;
          break;
        case Mode::Raw:
          if (rows<3) return false;
          break;
        default: return false;
      }
    }
  }
  // Count is bounded by the independently supplied logical length.
  return packed.size()==8*raw_word_count(columns,count);
}

std::optional<Gro2FrameV1> read_frame(const Columns& columns,View& packed,
                                      std::size_t i,Columns* raw) noexcept {
  Gro2RecordV1 record;
  const auto& lane=columns[i%2];
  for (std::size_t j=0;j<kColumns;++j) {
    const auto& column=lane[j];
    auto value=column.base+column.step*(i/2);
    if (column.mode==Mode::Raw) {
      if (!take(packed,value)) return std::nullopt;
      if (raw) (*raw)[i%2][j].observe(i/2,value);
    }
    if (j==0) {
      if (value>std::numeric_limits<std::uint32_t>::max()) return std::nullopt;
      record.version=static_cast<std::uint16_t>(value>>16);
      record.kind=static_cast<Gro2KindV1>(value&0xffffU);
    } else {
      record.fields[j-1]=value;
    }
  }
  return encode_gro2(record);
}
} // namespace

std::optional<Gro2FrameV1> extract_verified_history_frame_v1(
    View packed,std::size_t logical_bytes,std::size_t frame_index) noexcept {
  Columns columns{};
  if (!read_layout(packed,logical_bytes,columns) || frame_index>=logical_bytes/kFrame)
    return std::nullopt;
  // Count raw words in the preceding frames using the two parity lanes.
  // Both counts are bounded by the checked layout, even for odd lengths.
  packed=packed.subspan(8*raw_word_count(columns,frame_index));
  return read_frame(columns,packed,frame_index,nullptr);
}

bool visit_history_v1(View packed,std::size_t logical_bytes,
                      const HistoryBlockVisitorV1& visit) noexcept try {
  Columns columns{};
  if (!visit || !read_layout(packed,logical_bytes,columns)) return false;
  const auto count=logical_bytes/kFrame;
  Columns raw{};
  std::array<std::uint8_t,64*kFrame> block;
  std::size_t used{},offset{};
  for (std::size_t i=0;i<count;++i) {
    const auto frame=read_frame(columns,packed,i,&raw);
    if (!frame) return false;
    std::copy(frame->begin(),frame->end(),block.data()+used);
    used+=kFrame;
    if (used==block.size()) {
      if (!visit(offset,block)) return false;
      offset+=used;
      used=0;
    }
  }
  // Raw histories may be noncanonical even if every frame is well formed.
  for (std::size_t lane=0;lane<2;++lane)
    for (std::size_t j=0;j<kColumns;++j)
      if (columns[lane][j].mode==Mode::Raw && raw[lane][j].mode!=Mode::Raw)
        return false;
  return packed.empty() && offset+used==logical_bytes &&
         (!used || visit(offset,View{block}.first(used)));
} catch (...) {
  return false;
}

std::optional<Bytes> unpack_history_v1(View packed,std::size_t logical_bytes) noexcept try {
  Bytes canonical;
  if (!visit_history_v1(packed,logical_bytes,[&](std::size_t offset,View block) {
        if (!offset) canonical.reserve(logical_bytes);
        canonical.insert(canonical.end(),block.begin(),block.end());
        return true;
      })) return std::nullopt;
  return canonical;
} catch (...) {
  return std::nullopt;
}

} // namespace gtrader::ems::detail
