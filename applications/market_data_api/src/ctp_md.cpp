#include <ThostFtdcMdReplay.h>
#include "sim_market.hpp"

#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define GT_MD_CLIENT
#include "../../client_gateway/client.hpp"

namespace {
using namespace sim_md;
using Clock = std::chrono::steady_clock;
using Mask = std::bitset<contracts.size()>;
using Generation = std::uint64_t;
enum class Feed { None, Offline, Replay, Remote };

Feed endpoint(const char* address) {
  const Text name = address ? address : "";
  if (name == "sim://offline") return Feed::Offline;
  if (name == "sim://replay") return Feed::Replay;
  return Feed::None;
}
CThostFtdcRspInfoField response(int code) {
  CThostFtdcRspInfoField result{};
  result.ErrorID = code;
  switch (code) {
    case 9001: put(result.ErrorMsg,"Not logged in"); break;
    case 9002: put(result.ErrorMsg,"Already logged in"); break;
    case 9003: put(result.ErrorMsg,"Invalid simulation identity"); break;
    case 9004: put(result.ErrorMsg,"Unknown instrument"); break;
  }
  return result;
}
template<class T> bool identity(const T& r) {
  return (read(r.BrokerID) == "9999" && read(r.UserID) == "10") ||
         (read(r.BrokerID).empty() && read(r.UserID).empty());
}

class Api final : public CThostFtdcMdApi, public CThostFtdcMdReplay {
  struct Job {
    Generation generation;
    std::function<void(Generation)> invoke;
  };
  // The queue lock is never held across SPI calls. The callback lock allows
  // synchronous detach, including from a callback in the middle of a batch.
  std::mutex mutex;
  std::condition_variable changed;
  std::deque<Job> queue;
  std::thread worker;
  desk_wire::Client remote;
  void networkLoop() {
    const auto stoppingNow = [this] { return stopping.load(); };
    remote.stream.run(remote.endpoint, stoppingNow, [this](desk_wire::Message& m) {
      std::lock_guard<std::recursive_mutex> lock(callbacks);
      return spi && remote.deliver(m, spi, logged);
    });
    remote.online = false;
    logged = false;
    std::lock_guard<std::recursive_mutex> lock(callbacks);
    if (spi && !stopping) spi->OnFrontDisconnected(0x1001);
  }
  bool started{}, finished{}, selfRelease{}, nameRegistered{}, fensValid{true};
  int joining{};
  Feed front{}, nameServer{}, feed{};
  std::atomic<bool> stopping{}, logged{};
  std::recursive_mutex callbacks;
  std::atomic<Generation> generation{};
  CThostFtdcMdSpi* spi{};
  Mask subscriptions, inquiries;
  int batchId{};
  Market market;

  bool current(Generation g) const {
    return !stopping && spi && g == generation;
  }
  template<class F> int enqueue(F fn, bool replay = false) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!started || stopping || finished || feed == Feed::None) return -1;
    if (feed == Feed::Remote) return -4;
    if (replay && feed != Feed::Replay) return -4;
    if (queue.size() == 128) return -2;
    queue.push_back({generation.load(),std::move(fn)});
    // Join and the worker share this condition variable.
    changed.notify_all();
    return 0;
  }
  void publish(Generation g, Mask depth, Mask quotes) {
    for (std::size_t i=0; i<contracts.size(); ++i) {
      if (depth[i] && current(g)) {
        auto row = market.depth(i);
        spi->OnRtnDepthMarketData(&row);
      }
      if (quotes[i] && current(g)) {
        auto row = market.inquiry(i);
        spi->OnRtnForQuoteRsp(&row);
      }
    }
  }
  void localLoop() {
    const bool simulated = feed == Feed::Offline;
    if (simulated) market.advance();
    {
      std::lock_guard<std::recursive_mutex> lock(callbacks);
      if (spi && !stopping) {
        if (feed == Feed::None) spi->OnFrontDisconnected(0x1001);
        else spi->OnFrontConnected();
      }
    }
    constexpr auto period = std::chrono::milliseconds(500);
    auto next = Clock::time_point::max();
    while (feed != Feed::None) {
      Job job{};
      {
        std::unique_lock<std::mutex> lock(mutex);
        const auto ready = [&] { return stopping || !queue.empty(); };
        if (next == Clock::time_point::max()) changed.wait(lock,ready);
        else changed.wait_until(lock,next,ready);
        if (stopping) break;
        if (!queue.empty()) {
          job = std::move(queue.front());
          queue.pop_front();
        }
      }
      std::lock_guard<std::recursive_mutex> lock(callbacks);
      if (job.invoke && current(job.generation)) job.invoke(job.generation);
      if (!simulated || stopping || !logged || (subscriptions | inquiries).none()) {
        next = Clock::time_point::max();
      } else if (next == Clock::time_point::max()) {
        next = Clock::now() + period;
      } else if (Clock::now() >= next) {
        if (market.advance()) publish(generation,subscriptions,inquiries);
        next = Clock::now() + period;
      }
    }
  }
  void run() {
    if (feed == Feed::Remote) networkLoop();
    else localLoop();
    std::unique_lock<std::mutex> lock(mutex);
    finished = true;
    changed.notify_all();
    if (selfRelease) {
      changed.wait(lock,[&]{ return !joining; });
      worker.detach();
      lock.unlock();
      delete this;
    }
  }

  int subscribe(char** ids, int count, bool quotes, bool add) {
    if (!ids || count <= 0 || count > 500) return -1;
    std::vector<std::string> names;
    names.reserve(count);
    for (int i=0; i<count; ++i) {
      if (!ids[i]) return -1;
      std::size_t size = 0;
      while (size < sizeof(TThostFtdcInstrumentIDType) && ids[i][size]) ++size;
      if (!size || size == sizeof(TThostFtdcInstrumentIDType)) return -1;
      names.emplace_back(ids[i],size);
    }
    if (feed == Feed::Remote) {
      if (!remote.online) return -1;
      if (quotes) return -4;
      using namespace desk_wire;
      Message request(add ? Op::subscribe : Op::unsubscribe, count);
      request.present = 1;
      request.header();
      for (const auto& name : names) {
        CThostFtdcSpecificInstrumentField row{};
        put(row.InstrumentID,name);
        request.data.row(row);
      }
      return remote.stream.queue(request.finish());
    }
    return enqueue([this,names=std::move(names),quotes,add](Generation g) {
      auto& active = quotes ? inquiries : subscriptions;
      Mask fresh;
      if (batchId == std::numeric_limits<int>::max()) batchId = 0;
      const int id = ++batchId;
      using Spi = CThostFtdcMdSpi;
      const auto notify = quotes ?
          (add ? &Spi::OnRspSubForQuoteRsp : &Spi::OnRspUnSubForQuoteRsp) :
          (add ? &Spi::OnRspSubMarketData : &Spi::OnRspUnSubMarketData);
      for (std::size_t n=0; n<names.size() && current(g); ++n) {
        CThostFtdcSpecificInstrumentField row{};
        put(row.InstrumentID,names[n]);
        const auto i = indexOf(names[n]);
        auto info = response(!logged ? 9001 : i == contracts.size() ? 9004 : 0);
        if (!info.ErrorID) {
          if (add && !active[i]) fresh.set(i);
          active.set(i,add);
        }
        (spi->*notify)(&row,&info,id,n+1 == names.size());
      }
      if (feed == Feed::Offline && fresh.any() && current(g))
        publish(g,quotes ? Mask{} : fresh,quotes ? fresh : Mask{});
    });
  }
  template<class T, class Callback>
  int replay(const T* value, Mask Api::* mask, Callback deliver) {
    if (!value || read(value->TradingDay) != day || read(value->ExchangeID) != exchange)
      return -1;
    const auto i = indexOf(read(value->InstrumentID));
    if (i == contracts.size()) return -1;
    return enqueue([this,copy=*value,i,mask,deliver](Generation) mutable {
      if (logged && (this->*mask)[i]) (spi->*deliver)(&copy);
    },true);
  }

public:
  void RegisterFront(char* pszFrontAddress) override {
    std::lock_guard<std::mutex> lock(mutex);
    if (!started) front = remote.endpoint.parse(pszFrontAddress ? pszFrontAddress : "", true)
        ? Feed::Remote : endpoint(pszFrontAddress);
  }
  void RegisterNameServer(char* pszNsAddress) override {
    std::lock_guard<std::mutex> lock(mutex);
    if (started) return;
    nameRegistered = pszNsAddress != nullptr;
    nameServer = endpoint(pszNsAddress);
  }
  void RegisterFensUserInfo(CThostFtdcFensUserInfoField* pFensUserInfo) override {
    std::lock_guard<std::mutex> lock(mutex);
    if (started) return;
    fensValid = !pFensUserInfo || (identity(*pFensUserInfo) &&
        (!pFensUserInfo->LoginMode || pFensUserInfo->LoginMode == THOST_FTDC_LM_Trade));
  }
  void RegisterSpi(CThostFtdcMdSpi* pSpi) override {
    std::lock_guard<std::recursive_mutex> lock(callbacks);
    if (pSpi == spi) return;
    ++generation;
    spi = pSpi;
    subscriptions.reset();
    inquiries.reset();
  }
  void Init() override {
    std::lock_guard<std::mutex> lock(mutex);
    if (started) return;
    feed = nameRegistered ? (fensValid ? nameServer : Feed::None) : front;
    started = true;
    worker = std::thread([this]{ run(); });
  }
  int Join() override {
    std::unique_lock<std::mutex> lock(mutex);
    if (!started || stopping || worker.get_id() == std::this_thread::get_id()) return -1;
    ++joining;
    changed.wait(lock,[&]{ return finished; });
    --joining;
    changed.notify_all();
    return 0;
  }
  void Release() override {
    {
      std::unique_lock<std::mutex> lock(mutex);
      stopping = true;
      changed.notify_all();
      if (worker.get_id() == std::this_thread::get_id()) {
        selfRelease = true;
        return;
      }
      changed.wait(lock,[&]{ return !joining; });
    }
    if (worker.joinable()) worker.join();
    delete this;
  }
  const char* GetTradingDay() override { return logged ? day : ""; }
  int ReqUserLogin(CThostFtdcReqUserLoginField* pReqUserLoginField, int nRequestID) override {
    if (!pReqUserLoginField) return -1;
    if (feed == Feed::Remote) return remote.request(pReqUserLoginField, nRequestID);
    // Never retain a client password or other user-supplied secrets.
    const auto tradingDay = read(pReqUserLoginField->TradingDay);
    const bool valid = identity(*pReqUserLoginField) && !pReqUserLoginField->Password[0] &&
                       (tradingDay.empty() || tradingDay == day);
    return enqueue([this,valid,nRequestID](Generation) {
      auto info = response(!valid ? 9003 : logged ? 9002 : 0);
      CThostFtdcRspUserLoginField row{};
      if (!info.ErrorID) {
        logged = true;
        put(row.TradingDay,day);
        put(row.LoginTime,"09:00:00");
        put(row.BrokerID,"9999");
        put(row.UserID,"10");
        put(row.SystemName,"GTrader Offline MD");
        row.FrontID = row.SessionID = 1;
      }
      spi->OnRspUserLogin(info.ErrorID ? nullptr : &row,&info,nRequestID,true);
    });
  }
  int ReqUserLogout(CThostFtdcUserLogoutField* pUserLogout, int nRequestID) override {
    if (feed == Feed::Remote) return remote.request(pUserLogout, nRequestID);
    if (!pUserLogout) return -1;
    return enqueue([this,valid=identity(*pUserLogout),nRequestID](Generation) {
      auto info = response(!logged ? 9001 : !valid ? 9003 : 0);
      CThostFtdcUserLogoutField row{};
      if (!info.ErrorID) {
        logged = false;
        subscriptions.reset();
        inquiries.reset();
        put(row.BrokerID,"9999");
        put(row.UserID,"10");
      }
      spi->OnRspUserLogout(info.ErrorID ? nullptr : &row,&info,nRequestID,true);
    });
  }
  int SubscribeMarketData(char* ppInstrumentID[], int nCount) override {
    return subscribe(ppInstrumentID, nCount, false, true);
  }
  int UnSubscribeMarketData(char* ppInstrumentID[], int nCount) override {
    return subscribe(ppInstrumentID, nCount, false, false);
  }
  int SubscribeForQuoteRsp(char* ppInstrumentID[], int nCount) override {
    return subscribe(ppInstrumentID, nCount, true, true);
  }
  int UnSubscribeForQuoteRsp(char* ppInstrumentID[], int nCount) override {
    return subscribe(ppInstrumentID, nCount, true, false);
  }

  int ReqQryMulticastInstrument(CThostFtdcQryMulticastInstrumentField* pQryMulticastInstrument,
                                int nRequestID) override {
    if (!pQryMulticastInstrument) return -1;
    return enqueue([this,request=*pQryMulticastInstrument,nRequestID](Generation g) {
      const Text symbol = read(request.InstrumentID);
      auto info = response(logged ? 0 : 9001);
      const auto single = indexOf(symbol);
      if (info.ErrorID || (request.TopicID && request.TopicID != topic) ||
          (!symbol.empty() && single == contracts.size())) {
        spi->OnRspQryMulticastInstrument(nullptr,&info,nRequestID,true);
        return;
      }
      const auto first = symbol.empty() ? 0 : single;
      const auto end = symbol.empty() ? contracts.size() : single+1;
      for (auto i=first; i<end && current(g); ++i) {
        CThostFtdcMulticastInstrumentField row{};
        row.TopicID = topic;
        row.InstrumentNo = static_cast<int>(i)+1;
        row.CodePrice = contracts[i].base;
        row.PriceTick = row.VolumeMultiple = 1;
        put(row.InstrumentID,contracts[i].name);
        auto ok = response(0);
        spi->OnRspQryMulticastInstrument(&row,&ok,nRequestID,i+1 == end);
      }
    });
  }
  int ReplayHeartBeatWarning(int nTimeLapse) override {
    if (nTimeLapse < 0) return -1;
    return enqueue([this,nTimeLapse](Generation) { spi->OnHeartBeatWarning(nTimeLapse); },true);
  }
  int ReplayRspError(const CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) override {
    if (!pRspInfo) return -1;
    return enqueue([this,copy=*pRspInfo,nRequestID,bIsLast](Generation) mutable {
      spi->OnRspError(&copy,nRequestID,bIsLast);
    },true);
  }
  int ReplayFrontDisconnected(int nReason) override {
    return enqueue([this,nReason](Generation) {
      // Drop work queued against the old connection. Do not automatically
      // replay identity or subscriptions on behalf of the consumer.
      const auto reconnect = ++generation;
      logged = false;
      subscriptions.reset();
      inquiries.reset();
      spi->OnFrontDisconnected(nReason);
      if (current(reconnect)) spi->OnFrontConnected();
    },true);
  }
  int ReplayRtnDepthMarketData(const CThostFtdcDepthMarketDataField* pDepthMarketData) override {
    return replay(pDepthMarketData,&Api::subscriptions,&CThostFtdcMdSpi::OnRtnDepthMarketData);
  }
  int ReplayRtnForQuoteRsp(const CThostFtdcForQuoteRspField* pForQuoteRsp) override {
    return replay(pForQuoteRsp,&Api::inquiries,&CThostFtdcMdSpi::OnRtnForQuoteRsp);
  }
};
} // namespace

#ifdef GTRADER_MD_PRODUCTION_FLAG
CThostFtdcMdApi* CThostFtdcMdApi::CreateFtdcMdApi(
    const char* /*pszFlowPath*/, bool /*bIsUsingUdp*/, bool /*bIsMulticast*/, bool /*bIsProductionMode*/) {
#else
CThostFtdcMdApi* CThostFtdcMdApi::CreateFtdcMdApi(
    const char* /*pszFlowPath*/, bool /*bIsUsingUdp*/, bool /*bIsMulticast*/) {
#endif
  return new Api;
}
const char* CThostFtdcMdApi::GetApiVersion() { return "GTrader Offline MD 1.0"; }
