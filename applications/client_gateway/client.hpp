#pragma once
#include "stream.hpp"
#include "commands.hpp"

namespace desk_wire {
namespace {
struct Client {
  Endpoint endpoint;
  Stream stream;
  std::atomic<bool> online{};
  template <class T>
  int request(T* row, int id) {
    if (!online || !row || id < 0) return -1;
    if constexpr (std::is_same_v<T, CThostFtdcReqUserLoginField>)
      if (row->Password[0] || row->OneTimePassword[0]) return -1;
#define SEND(op, name, in, out)                           \
  if constexpr (std::is_same_v<T, CThostFtdc##in##Field>) \
    return stream.queue(Message(Op::op, id).pack(row));
    GT_SESSION(SEND)
    GT_TRADING(SEND)
#undef SEND
    return -4;
  }
  template <class Spi>
  bool deliver(Message& m, Spi* spi, std::atomic<bool>& logged) {
    switch (m.op) {
      case Op::ready:
        if (m.present || !m.done()) return false;
        online = true;
        spi->OnFrontConnected();
        return true;
      case Op::error:
        if (m.present || !m.done()) return false;
        spi->OnRspError(&m.info, m.id, m.last);
        return true;
#define REPLY(code, name, in, out)                                     \
  case Op::code: {                                                     \
    CThostFtdc##out##Field r{};                                        \
    if (!m.extract(r)) return false;                                   \
    if (!m.info.ErrorID && m.op == Op::login) logged = true;           \
    if (!m.info.ErrorID && m.op == Op::logout) logged = false;         \
    spi->OnRsp##name(m.present ? &r : nullptr, &m.info, m.id, m.last); \
    return true;                                                       \
  }
#define PUSH(code, name)                           \
  case Op::code: {                                 \
    CThostFtdc##name##Field r{};                   \
    if (!m.present || !m.extract(r)) return false; \
    spi->OnRtn##name(&r);                          \
    return true;                                   \
  }
        GT_SESSION(REPLY)
#ifdef GT_MD_CLIENT
        GT_SUBS(REPLY)
        PUSH(tick, DepthMarketData)
#else
        GT_TRADING(REPLY)
        PUSH(order, Order)
        PUSH(trade, Trade)
      case Op::account:
      case Op::position: {
        auto* ex = dynamic_cast<CThostFtdcTraderSpiEx*>(spi);
        if (!ex) return true;
        if (m.op == Op::account) {
          CThostFtdcTradingAccountField r{};
          if (!m.present || !m.extract(r)) return false;
          ex->OnRtnTradingAccount(&r);
        } else {
          CThostFtdcInvestorPositionField r{};
          if (!m.present || !m.extract(r)) return false;
          ex->OnRtnInvestorPosition(&r);
        }
        return true;
      }
#endif
#undef PUSH
#undef REPLY
      default:
        return false;
    }
  }
};
}  // namespace
}  // namespace desk_wire
