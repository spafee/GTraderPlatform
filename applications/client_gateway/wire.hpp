#pragma once
// GTF1. Network order, bounded frames, no compiler padding or native pointers.
// Each end includes the original SDK before this file.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

namespace desk_wire {
enum class Op : int {
  partial = 1,
  working,
  market,
  ready,
  error,
  login = 10,
  logout,
  insert,
  cancel,
  orders,
  trades,
  funds,
  positions,
  depth,
  subscribe = 20,
  unsubscribe,
  tick,
  order = 30,
  trade,
  account,
  position,
  partialBook = 40,
  workingBook,
  partialSource,
  workingSource,
  ping,
  pong
};

constexpr unsigned maxFrame = 65536;
struct Codec {
  std::string bytes;
  size_t cursor{};
  bool reading{}, valid{true};
  void octet(unsigned char& n) {
    if (!reading)
      bytes.push_back(static_cast<char>(n));
    else if (cursor == bytes.size())
      valid = false;
    else
      n = static_cast<unsigned char>(bytes[cursor++]);
  }
  template <class T>
  void scalar(T& x) {
    static_assert((std::is_integral_v<T> || std::is_same_v<T, double>) && sizeof(T) <= 8);
    using U = std::conditional_t<sizeof(T) == 8, uint64_t, uint32_t>;
    static_assert(sizeof(T) == 1 || sizeof(T) == sizeof(U));
    U bits{};
    if (!reading) {
      if constexpr (sizeof(T) == 1)
        bits = static_cast<unsigned char>(x);
      else
        std::memcpy(&bits, &x, sizeof x);
    }
    for (int i = int(sizeof x) - 1; i >= 0; --i) {
      auto b = static_cast<unsigned char>(bits >> (8 * i));
      octet(b);
      if (reading) bits |= U(b) << (8 * i);
    }
    if (reading) {
      if constexpr (sizeof(T) == 1)
        x = static_cast<T>(bits);
      else
        std::memcpy(&x, &bits, sizeof x);
    }
  }
  template <size_t N>
  void scalar(char (&s)[N]) {
    int n = reading ? 0 : int(std::find(s, s + N, '\0') - s);
    scalar(n);
    if (!valid || n < 0 || size_t(n) > N) {
      valid = false;
      return;
    }
    if (!reading)
      bytes.append(s, size_t(n));
    else if (size_t(n) > bytes.size() - cursor || std::memchr(bytes.data() + cursor, 0, n))
      valid = false;
    else {
      std::memset(s, 0, N);
      std::memcpy(s, bytes.data() + cursor, n);
      cursor += n;
    }
  }
  template <class... T>
  void fields(T&... f) {
    (scalar(f), ...);
  }
#include "rows.inc"
};

struct Message {
  Op op;
  int id{};
  CThostFtdcRspInfoField info{};
  char last{1}, present{};
  Codec data{};
  explicit Message(Op type, int request = 0, const CThostFtdcRspInfoField* e = nullptr, bool end = true)
      : op(type), id(request), last(end) {
    if (e) info = *e;
  }
  void header() {
    int magic = 0x47544631, kind = int(op);
    data.fields(magic, kind, id, last, present);
    data.row(info);
    op = Op(kind);
    if (magic != 0x47544631 || (last != 0 && last != 1) || (present != 0 && present != 1))
      data.valid = false;
  }
  template <class T>
  std::string pack(T* r) {
    present = r != nullptr;
    header();
    if (r) data.row(*r);
    return finish();
  }
  std::string finish() {
    if (!data.valid || data.bytes.size() > maxFrame) return {};
    Codec length;
    int n = int(data.bytes.size());
    length.scalar(n);
    return length.bytes + data.bytes;
  }
  std::string pack() { return pack(static_cast<CThostFtdcRspInfoField*>(nullptr)); }
  bool done() const { return data.valid && data.cursor == data.bytes.size(); }
  template <class T>
  bool extract(T& r) {
    if (present) data.row(r);
    return done();
  }
};
}  // namespace desk_wire
