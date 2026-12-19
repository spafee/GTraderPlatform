#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/counter_recovery_v1.hpp>

#include <cassert>
#include <cstdint>
#include <string>

namespace {
using gtrader::execution_projection::counter_decimal_trade_id_v1;
static_assert(counter_decimal_trade_id_v1("000000000")==512000000001ULL);
static_assert(counter_decimal_trade_id_v1("000000127")==512000000128ULL);
static_assert(counter_decimal_trade_id_v1("000000128")==512000065537ULL);
static_assert(counter_decimal_trade_id_v1("9999999999999999")==10239999999999934592ULL);

void check(const std::string& key) {
  const auto id=counter_decimal_trade_id_v1(key);
  assert(id>>16 && !(id&0xff00) && (id&255)>=1 && (id&255)<=128);
  // Independent inverse using division. Neither normalization nor a table
  // of previously encountered strings is needed to recover the entire key.
  const auto value=(id/65536)*128+(id%256)-1;
  assert(std::to_string(value)=="1"+key);
}
} // namespace

int main() {
  for (std::size_t length=0;length<=21;++length) {
    std::string key(length,'0');
    if (length<9 || length>16) {
      assert(!counter_decimal_trade_id_v1(key));
      continue;
    }
    check(key);
    check(std::string(length,'9'));
    // Each byte at each position, including spaces, NUL and non-ASCII.
    for (std::size_t i=0;i<length;++i) {
      for (unsigned byte=0;byte<256;++byte) {
        key[i]=static_cast<char>(byte);
        if (byte>='0' && byte<='9') check(key);
        else assert(!counter_decimal_trade_id_v1(key));
      }
      key[i]='0';
    }
    for (unsigned n=0;n<10000;++n) {
      const auto tail=std::to_string(n);
      check(std::string(length-tail.size(),'0')+tail);
      check(std::string(length-tail.size(),'9')+tail);
    }
  }
}
