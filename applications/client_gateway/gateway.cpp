#ifdef GT_MARKET_GATEWAY
#include <ThostFtdcMdReplay.h>
#include <thread>
using Spi = CThostFtdcMdSpi;
using Api = CThostFtdcMdApi;
#else
#include <ThostFtdcTraderApiEx.h>
using Spi = CThostFtdcTraderSpiEx;
using Api = CThostFtdcTraderApi;
#endif
#include "commands.hpp"
#include "stream.hpp"
#include <iostream>
#include <memory>
#include <vector>

namespace {
using namespace desk_wire;
#ifdef GT_MARKET_GATEWAY
int sourcePort{};
#endif

// A trading slot lives for the gateway lifetime. The socket is replaceable,
// but a new owner cannot attach before all earlier requests have drained.
class Slot final : public Spi {
  Api* api{};
  std::mutex lock;
  std::shared_ptr<Stream> channel;
  bool draining{};
#ifdef GT_MARKET_GATEWAY
  // Only this worker owns the read-only market source. It never sends an
  // order, uses a trader identity, or takes ownership of a trading slot.
  std::atomic<bool> stopping{}, sourceLost{};
  std::thread reader;
  void follow(Op source) {
    Stream input;
    auto* replay = dynamic_cast<CThostFtdcMdReplay*>(api);
    if (replay)
      input.run(
          {sourcePort, source}, [this] { return stopping.load(); },
          [&](Message& m) {
            if (m.op == Op::ready) return !m.present && m.done();
            CThostFtdcDepthMarketDataField tick{};
            return m.op == Op::tick && m.present && m.extract(tick) &&
                   replay->ReplayRtnDepthMarketData(&tick) == 0;
          });
    sourceLost = true;
  }
#else
  std::vector<std::weak_ptr<Stream>> readers;
  std::chrono::steady_clock::time_point next{};
  void OnRspQryDepthMarketData(CThostFtdcDepthMarketDataField* r, CThostFtdcRspInfoField* e, int id,
                               bool last) override {
    if (id != -2) {
      sendEvent(Message(Op::depth, id, e, last).pack(r));
      return;
    }
    if (!r || (e && e->ErrorID)) return;
    const auto tick = Message(Op::tick).pack(r);
    std::lock_guard<std::mutex> guard(lock);
    for (auto& weak : readers)
      if (auto target = weak.lock()) target->publish(tick);
  }
#endif
  void sendEvent(std::string bytes) {
    std::lock_guard<std::mutex> guard(lock);
    if (channel) channel->publish(std::move(bytes));
  }
  void OnRspError(CThostFtdcRspInfoField* e, int id, bool last) override {
    sendEvent(Message(Op::error, id, e, last).pack());
  }
#define RESPONSE(code, name, in, out)                                                                  \
  void OnRsp##name(CThostFtdc##out##Field* r, CThostFtdcRspInfoField* e, int id, bool last) override { \
    if (id == -1 && Op::code == Op::logout && last) {                                                  \
      std::lock_guard<std::mutex> guard(lock);                                                         \
      draining = !e || (e->ErrorID != 0 && e->ErrorID != 9001);                                        \
      return;                                                                                          \
    }                                                                                                  \
    sendEvent(Message(Op::code, id, e, last).pack(r));                                                 \
  }
#define PUSH(code, name) \
  void OnRtn##name(CThostFtdc##name##Field* r) override { sendEvent(Message(Op::code).pack(r)); }
  GT_SESSION(RESPONSE)
#ifdef GT_MARKET_GATEWAY
  GT_SUBS(RESPONSE)
  PUSH(tick, DepthMarketData)
#else
  GT_ORDERS(RESPONSE)
  GT_PUSH(PUSH)
#endif
#undef RESPONSE
#undef PUSH
 public:
#ifndef GT_MARKET_GATEWAY
  void watch(const std::shared_ptr<Stream>& s) {
    std::lock_guard<std::mutex> guard(lock);
    readers.erase(
        std::remove_if(readers.begin(), readers.end(), [](const auto& w) { return w.expired(); }),
        readers.end());
    s->publish(Message(Op::ready).pack());
    readers.push_back(s);
  }
  void pollBook() {
    const auto now = std::chrono::steady_clock::now();
    if (now < next) return;
    next = now + std::chrono::milliseconds(500);
    CThostFtdcQryDepthMarketDataField query{};
    // Negative IDs are reserved for internal callbacks, never client requests.
    api->ReqQryDepthMarketData(&query, -2);
  }
#else
  bool healthy() const { return !sourceLost; }
#endif
  explicit Slot(Op mode) {
#ifdef GT_MARKET_GATEWAY
    api = Api::CreateFtdcMdApi();
#else
    api = Api::CreateFtdcTraderApi();
    api->SubscribePrivateTopic(THOST_TERT_QUICK);
#endif
    char b[] = "sim://offline";
    api->RegisterSpi(this);
#ifdef GT_MARKET_GATEWAY
    char replay[] = "sim://replay";
    api->RegisterFront(mode == Op::market ? b : replay);
    api->Init();
    if (mode != Op::market)
      reader = std::thread(
          [this, mode] { follow(mode == Op::partialBook ? Op::partialSource : Op::workingSource); });
#else
    char a[] = "sim://partial";
    api->RegisterFront(mode == Op::partial ? a : b);
    api->Init();
#endif
  }
  ~Slot() {
#ifdef GT_MARKET_GATEWAY
    stopping = true;
    if (reader.joinable()) reader.join();
#endif
    api->RegisterSpi(nullptr);
    api->Release();
  }
  bool attach(const std::shared_ptr<Stream>& s) {
    std::lock_guard<std::mutex> guard(lock);
    if (channel || draining) return false;
    channel = s;
    channel->publish(Message(Op::ready).pack());
    return true;
  }
  void detach() {
    {
      std::lock_guard<std::mutex> guard(lock);
      channel.reset();
      draining = true;
    }
#ifndef GT_MARKET_GATEWAY
    CThostFtdcUserLogoutField r{};
    std::strcpy(r.BrokerID, "9999");
    std::strcpy(r.UserID, "10");
    // FIFO barrier. If enqueue fails, keep the book quarantined.
    if (api->ReqUserLogout(&r, -1)) std::cerr << "slot frozen: logout barrier unavailable\n";
#endif
  }
  bool dispatch(Message& m) {
    if (!m.present || !m.last || m.info.ErrorID || m.id < 0) return false;
    switch (m.op) {
#define REQUEST(code, name, in, out)                      \
  case Op::code: {                                        \
    CThostFtdc##in##Field r{};                            \
    return m.extract(r) && api->Req##name(&r, m.id) == 0; \
  }
      GT_SESSION(REQUEST)
#ifdef GT_MARKET_GATEWAY
      case Op::subscribe:
      case Op::unsubscribe: {
        // SubscribeMarketData has no caller request ID. The wire carries
        // the item count here so that one API call remains one SPI batch.
        if (m.id < 1 || m.id > 500) return false;
        std::vector<CThostFtdcSpecificInstrumentField> rows(m.id);
        std::vector<char*> names;
        for (auto& row : rows) {
          m.data.row(row);
          if (!m.data.valid || !std::memchr(row.InstrumentID, 0, sizeof row.InstrumentID)) return false;
          names.push_back(row.InstrumentID);
        }
        if (!m.done()) return false;
        return (m.op == Op::subscribe ? api->SubscribeMarketData(names.data(), m.id)
                                      : api->UnSubscribeMarketData(names.data(), m.id)) == 0;
      }
#else
      GT_TRADING(REQUEST)
#endif
#undef REQUEST
      default:
        return false;
    }
  }
};

struct Peer {
  std::shared_ptr<Stream> stream = std::make_shared<Stream>();
  std::shared_ptr<Slot> slot;
  std::chrono::steady_clock::time_point expires =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool readOnly{};
  ~Peer() {
    if (slot && !readOnly) slot->detach();
  }
  bool step() {
#ifdef GT_MARKET_GATEWAY
    if (slot && !slot->healthy()) return false;
#else
    if (readOnly) slot->pollBook();
#endif
    if (std::chrono::steady_clock::now() > expires) return false;
    return stream->pump(
        [this](Message& m) {
          if (slot && m.op == Op::ping) {
            if (m.present || !m.done()) return false;
            expires = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            stream->publish(Message(Op::pong).pack());
            return true;
          }
          if (slot) return !readOnly && slot->dispatch(m);
          expires = std::chrono::steady_clock::now() + std::chrono::seconds(10);
          if (!m.done() || m.present || m.id || m.info.ErrorID) return false;
#ifdef GT_MARKET_GATEWAY
          if (m.op != Op::market &&
              (!sourcePort || (m.op != Op::partialBook && m.op != Op::workingBook)))
            return false;
          auto selected = std::make_shared<Slot>(m.op);
#else
          readOnly = m.op == Op::partialSource || m.op == Op::workingSource;
          if (!readOnly && m.op != Op::partial && m.op != Op::working) return false;
          static const auto partial = std::make_shared<Slot>(Op::partial);
          static const auto working = std::make_shared<Slot>(Op::working);
          auto selected = (m.op == Op::partial || m.op == Op::partialSource) ? partial : working;
          if (readOnly) {
            selected->watch(stream);
            slot = std::move(selected);
            return true;
          }
#endif
          if (!selected->attach(stream)) return false;
          slot = std::move(selected);
          return true;
        },
        0);
  }
};
}  // namespace

int main(int argc, char** argv) {
#ifdef GT_MARKET_GATEWAY
  if (argc == 3) {
    sourcePort = portNumber(argv[2]);
    if (!sourcePort) return 2;
  } else if (argc != 2)
    return 2;
#else
  if (argc != 2) return 2;
#endif
  if (!networking()) return 2;
  int port = portNumber(argv[1]);
  if (!port && std::string_view(argv[1]) != "0") return 2;
  auto fd = socket(AF_INET, SOCK_STREAM, 0);
  auto addr = loopback(port);
#ifdef _WIN32
  int size = sizeof addr;
#else
  socklen_t size = sizeof addr;
#endif
  if (fd == invalid || !nonblock(fd) || bind(fd, reinterpret_cast<sockaddr*>(&addr), size) ||
      listen(fd, 16) || getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &size)) {
    std::cerr << "cannot listen on loopback\n";
    return 1;
  }
  std::cout << "READY " << ntohs(addr.sin_port) << std::endl;
  std::vector<std::unique_ptr<Peer>> peers;
  while (true) {
    const int n = waitIO(fd, false, peers.empty() ? 1000 : 2);
    if (n < 0) return 1;
    if (n) {
      auto socket = accept(fd, nullptr, nullptr);
      if (socket != invalid) {
        auto peer = std::make_unique<Peer>();
        if (peer->stream->attach(socket) && peers.size() < 16) peers.push_back(std::move(peer));
      }
    }
    peers.erase(
        std::remove_if(peers.begin(), peers.end(), [](const auto& peer) { return !peer->step(); }),
        peers.end());
  }
}
