#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <string_view>

namespace gtrader::execution_projection::counter::fix {

// Offline FIX.4.4 tag-value profile, one complete ASCII message at a time.
// No encoded/binary fields. Session and application dictionaries are external.
inline constexpr std::size_t max_bytes=4096,max_fields=96;
struct Field {
  unsigned tag{};
  std::string_view value;
};

namespace detail {
using Text=std::string_view;
inline constexpr char soh='\x01';
inline constexpr unsigned first_group_tag=269;
inline constexpr Text prefix="8=FIX.4.4\x01" "9=";

inline bool printable(unsigned char c) { return c>=32 && c<=126; }
inline bool decimal(Text value,unsigned& n) {
  if (value.empty()) return false;
  auto end=value.data()+value.size();
  auto result=std::from_chars(value.data(),end,n);
  return result.ec==std::errc{} && result.ptr==end;
}
inline unsigned checksum(Text bytes) {
  // FIX CheckSum is the low byte. Byte lanes can wrap independently.
  std::uint8_t sum{};
  for (unsigned char c:bytes) sum=static_cast<std::uint8_t>(sum+c);
  return sum;
}
inline bool message_type(Text t) {
  return !t.empty() && t.size()<=8 && std::all_of(t.begin(),t.end(),[](char c) {
    return (c>='0' && c<='9') || (c>='A' && c<='Z') || (c>='a' && c<='z');
  });
}

// Common encoder / decoder constraints. Only one bid and one offer may
// repeat in the MD request (V) or the full-refresh snapshot (W). The
// optional groups must be contiguous, in order and exactly match the count.
class Body {
  // Only the written prefix is read. Byte storage keeps Frame trivially
  // copyable without initializing unused extension slots on each message.
  std::array<std::byte,(max_fields-4)*sizeof(unsigned)> tags_;
  unsigned extension(std::size_t i) const {
    unsigned tag;
    std::memcpy(&tag,tags_.data()+i*sizeof(tag),sizeof(tag));
    return tag;
  }
  std::bitset<first_group_tag> seen_;
  std::size_t used_{},extensions_{};
  unsigned expected_{},left_{},sides_{};
  char md_{};
public:
  // The leading extension array is cold on W and D. Warm the duplicate
  // bitmap and group counters used by every frame, without reading a tag.
  void warm_encode() const noexcept {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(&seen_,1);
    __builtin_prefetch(&used_,1);
    __builtin_prefetch(&md_,1);
#endif
  }
  void start(Text type) {
    used_=extensions_=expected_=left_=sides_=0;
    seen_.reset();
    md_=type=="V" ? 'V' : type=="W" ? 'W' : 0;
  }
  bool complete() const { return !expected_; }
  // For a validated, non-grouped message the duplicate bitmap already
  // contains the exact set of low body tags. Never ignore extensions.
  bool only(const std::bitset<first_group_tag>& allowed) const noexcept {
    return !md_ && !extensions_ && (seen_ & ~allowed).none();
  }
  bool append_printable(unsigned tag,Text value) {
    if (!tag || used_==max_fields-4 || value.empty())
      return false;
    if (expected_) {
      if (tag!=expected_) return false;
      if (tag==269) {
        const unsigned bit=value=="0" ? 1 : value=="1" ? 2 : 0;
        if (!bit || (sides_&bit)) return false;
        sides_|=bit;
      }
      if (md_=='W' && tag!=271) ++expected_;
      else expected_=--left_ ? 269 : 0;
    } else {
      switch (tag) {
        case 8: case 9: case 35: case 10:
        case 269: case 270: case 271:
        // Binary length/data pairs are outside this text-only profile.
        case 89: case 90: case 91: case 93: case 95: case 96:
        case 212: case 213: case 445: case 446:
        case 618: case 619: case 621: case 622: return false;
        case 267: case 268:
          if (md_!=(tag==267 ? 'V' : 'W') || !decimal(value,left_) || !left_ || left_>2)
            return false;
          expected_=269;
          break;
        default: if (tag>=348 && tag<=365) return false;
      }
      // Most execution reports use only single-valued low tags. Keep
      // exact comparisons for extensions and the group rules above.
      if (tag<seen_.size()) {
        if (seen_[tag]) return false;
        seen_[tag]=true;
      } else {
        for (std::size_t i=0;i<extensions_;++i) if (extension(i)==tag) return false;
        std::memcpy(tags_.data()+extensions_*sizeof(tag),&tag,sizeof(tag));
        ++extensions_;
      }
    }
    ++used_;
    return true;
  }
};
}

// A view borrows the caller's immutable input. Invalid frames expose no
// prefix, even when only the final checksum is corrupt.
class View {
  // Store a single borrowed base for the entire bounded wire frame.
  static_assert(max_bytes<=UINT16_MAX);
  struct Slice { unsigned tag; std::uint16_t offset,length; };
  const char* base_;
  // Only [0, size_) is initialized. Copy slices through bytes so the view
  // remains trivially copyable without clearing the unused tail per frame.
  std::array<std::byte,sizeof(Slice)*max_fields> fields_;
  Slice field_at(std::size_t i) const {
    Slice field;
    std::memcpy(&field,fields_.data()+i*sizeof(field),sizeof(field));
    return field;
  }
  std::string_view value_at(std::size_t i) const {
    const auto field=field_at(i);
    return {base_+field.offset,field.length};
  }
  // The validated profile permits repetitions only starting at 269.
  // Index common single-valued tags once. Keep the entire ordered group
  // and all bilateral extensions in fields_ for the general lookup path.
  static_assert(max_fields<=255);
  std::array<unsigned char,detail::first_group_tag> first_{};
  std::size_t size_{};
  void remember(unsigned tag,std::string_view value) {
    const Slice field{tag,static_cast<std::uint16_t>(value.data()-base_),
                      static_cast<std::uint16_t>(value.size())};
    std::memcpy(fields_.data()+size_*sizeof(field),&field,sizeof(field));
    ++size_;
    if (tag<first_.size()) first_[tag]=static_cast<unsigned char>(size_);
  }
  bool parse(std::string_view bytes,detail::Body& body) {
    constexpr auto prefix=detail::prefix;
    constexpr std::size_t trailer=7;
    if (bytes.size()>max_bytes || !bytes.starts_with(prefix)) return false;
    // The prefix fixes BeginString and the start of BodyLength. Preserve
    // the original slices, including any padding in the decimal length.
    auto rest=bytes.substr(prefix.size());
    unsigned length{};
    const auto last=rest.data()+rest.size();
    const auto parsed=std::from_chars(rest.data(),last,length);
    if (parsed.ec!=std::errc{} || parsed.ptr==last || *parsed.ptr!=detail::soh ||
        length>max_bytes || std::size_t(last-parsed.ptr-1)!=length+trailer) return false;
    remember(8,bytes.substr(2,prefix.find(detail::soh)-2));
    remember(9,rest.substr(0,std::size_t(parsed.ptr-rest.data())));
    rest={parsed.ptr+1,length};
    if (!rest.starts_with("35=")) return false;
    rest.remove_prefix(3);
    const auto boundary=rest.find(detail::soh);
    const auto type=rest.substr(0,boundary);
    if (boundary==std::string_view::npos || !detail::message_type(type)) return false;
    remember(35,type);
    rest.remove_prefix(boundary+1);
    body.start(type);
    // Each field needs a tag, '=', a nonempty value and SOH. Body limits
    // their count to max_fields-4, leaving room for the final CheckSum.
    while (!rest.empty()) {
      if (rest.size()<4 || rest.front()<'1' || rest.front()>'9') return false;
      unsigned tag=unsigned(rest.front()-'0');
      std::size_t width=1;
      // The minimum field size guarantees four readable bytes. Common
      // tags fit in three digits. Only extensions need overflow checks.
      while (width<3 && rest[width]!='=') {
        const auto digit=unsigned(rest[width]-'0');
        if (digit>9) return false;
        tag=tag*10+digit;
        ++width;
      }
      if (rest[width]!='=') {
        const auto end=rest.data()+rest.size();
        const auto parsed_tag=std::from_chars(rest.data(),end,tag);
        if (parsed_tag.ec!=std::errc{} || parsed_tag.ptr==end || *parsed_tag.ptr!='=') return false;
        width=std::size_t(parsed_tag.ptr-rest.data());
      }
      rest.remove_prefix(width+1);
      std::size_t n{};
      while (n<rest.size() && detail::printable(rest[n])) ++n;
      if (n==rest.size() || rest[n]!=detail::soh) return false;
      const auto value=rest.substr(0,n);
      if (!body.append_printable(tag,value)) return false;
      remember(tag,value);
      rest.remove_prefix(n+1);
    }
    const auto tail=bytes.substr(bytes.size()-trailer);
    const auto digits=tail.substr(3,3);
    unsigned sum{};
    if (!body.complete() || !tail.starts_with("10=") || tail.back()!=detail::soh ||
        !detail::decimal(digits,sum) || sum!=detail::checksum(bytes.substr(0,bytes.size()-trailer)))
      return false;
    remember(10,digits);
    return true;
  }
public:
  explicit View(std::string_view bytes):base_(bytes.data()) {
    detail::Body body;
    if (!parse(bytes,body)) size_=0;
  }
  // Only consult the body after valid(). It is scratch, never borrowed.
  View(std::string_view bytes,detail::Body& body):base_(bytes.data()) {
    if (!parse(bytes,body)) size_=0;
  }
  bool valid() const { return size_!=0; }
  std::size_t size() const { return size_; }
  Field at(std::size_t i) const { return i<size_ ? Field{field_at(i).tag,value_at(i)} : Field{}; }
  // Return the first field position, or size() for an invalid/missing tag.
  // Low tags are indexed during validation; repeated group tags use wire order.
  std::size_t first_index(unsigned tag) const {
    if (!valid()) return size_;
    if (tag<first_.size()) return first_[tag] ? first_[tag]-1 : size_;
    for (std::size_t i=0;i<size_;++i) if (field_at(i).tag==tag) return i;
    return size_;
  }
  std::size_t count(unsigned tag) const {
    if (tag<first_.size()) return valid() && first_[tag];
    std::size_t n{};
    for (std::size_t i=0;i<size_;++i) n+=field_at(i).tag==tag;
    return n;
  }
  std::string_view get(unsigned tag) const {
    if (tag<first_.size()) {
      if (!valid() || !first_[tag]) return {};
      return value_at(first_[tag]-1);
    }
    std::string_view found;
    for (std::size_t i=0;i<size_;++i) if (field_at(i).tag==tag) {
      if (!found.empty()) return {};
      found=value_at(i);
    }
    return found;
  }
};

class Frame {
  // Leave space to prepend the final length without moving the body.
  static constexpr std::size_t begin=detail::prefix.size()+4+1;
  static constexpr std::size_t trailer=7;
  static_assert(max_bytes<10000);
  // Only a finished frame exposes [first_,pos_). Its header, fields and
  // trailer are all written before publication. Do not clear the unused
  // portion of a 4 KiB frame when building a short execution report.
  std::array<std::byte,max_bytes> bytes_;
  detail::Body body_;
  std::size_t pos_{},first_{};
  bool building_{},complete_{};
  bool fail() { building_=complete_=false; return false; }
  bool field(unsigned tag,std::string_view value) {
    auto* start=reinterpret_cast<char*>(bytes_.data());
    // Keep the cursor local across byte stores and commit it once per field.
    auto pos=pos_;
    // All fields need at least one tag digit, '=', a value and SOH.
    // That also guarantees space for all three digits of a common tag.
    if (max_bytes-trailer-pos<4) return fail();
    if (tag<1000) {
      if (tag>=100) start[pos++]=char('0'+tag/100);
      if (tag>=10) start[pos++]=char('0'+tag/10%10);
      start[pos++]=char('0'+tag%10);
    } else {
      auto converted=std::to_chars(start+pos,start+max_bytes-trailer,tag);
      if (converted.ec!=std::errc{}) return fail();
      pos=std::size_t(converted.ptr-start);
    }
    if (value.size()+2>max_bytes-trailer-pos) return fail();
    start[pos++]='=';
    if (value.size()==1) start[pos]=value.front();
    else std::memmove(start+pos,value.data(),value.size());
    pos+=value.size();
    start[pos++]=detail::soh;
    pos_=pos;
    return true;
  }
public:
  // Touch only storage addresses, before the next message is known.
  void warm_encode() const noexcept {
#if defined(__GNUC__) || defined(__clang__)
    for (std::size_t i=0;i<256;i+=64) __builtin_prefetch(bytes_.data()+i,1);
    body_.warm_encode();
    __builtin_prefetch(&pos_,1);
#endif
  }
  bool start(std::string_view type) {
    if (!detail::message_type(type)) return fail();
    pos_=begin;
    building_=true;
    complete_=false;
    body_.start(type);
    return field(35,type);
  }
  bool add(unsigned tag,std::string_view value) {
    if (!building_ || value.size()>max_bytes ||
        !std::all_of(value.begin(),value.end(),detail::printable) ||
        !body_.append_printable(tag,value)) return fail();
    return field(tag,value);
  }
  bool finish() {
    if (!building_ || !body_.complete()) return fail();
    char digits[4];
    auto length=std::to_chars(digits,digits+4,pos_-begin);
    if (length.ec!=std::errc{}) return fail();
    auto n=std::size_t(length.ptr-digits);
    first_=4-n;
    auto* start=reinterpret_cast<char*>(bytes_.data()+first_);
    std::memcpy(start,detail::prefix.data(),detail::prefix.size());
    std::memcpy(start+detail::prefix.size(),digits,n);
    start[detail::prefix.size()+n]=detail::soh;
    auto sum=detail::checksum({start,pos_-first_});
    const char tail[trailer]={'1','0','=',char('0'+sum/100),char('0'+sum/10%10),
                              char('0'+sum%10),detail::soh};
    std::memcpy(bytes_.data()+pos_,tail,trailer);
    pos_+=trailer;
    building_=false;
    complete_=true;
    return true;
  }
  std::string_view view() const {
    return complete_ ? std::string_view(reinterpret_cast<const char*>(bytes_.data()+first_),
                                        pos_-first_) : std::string_view{};
  }
};
}
