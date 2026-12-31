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

namespace {
using namespace sim_md;
using Clock = std::chrono::steady_clock;
using Mask = std::bitset<contracts.size()>;
using Generation = std::uint64_t;
enum class Feed { None, Offline, Replay };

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
  void run() {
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
  void RegisterFront(char* address) override {
    std::lock_guard<std::mutex> lock(mutex);
    if (!started) front = endpoint(address);
  }
  void RegisterNameServer(char* address) override {
    std::lock_guard<std::mutex> lock(mutex);
    if (started) return;
    nameRegistered = address != nullptr;
    nameServer = endpoint(address);
  }
  void RegisterFensUserInfo(CThostFtdcFensUserInfoField* r) override {
    std::lock_guard<std::mutex> lock(mutex);
    if (!started) fensValid = !r || (identity(*r) && (!r->LoginMode || r->LoginMode == THOST_FTDC_LM_Trade));
  }
  void RegisterSpi(CThostFtdcMdSpi* receiver) override {
    std::lock_guard<std::recursive_mutex> lock(callbacks);
    if (receiver == spi) return;
    ++generation;
    spi = receiver;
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
  int ReqUserLogin(CThostFtdcReqUserLoginField* r, int id) override {
    if (!r) return -1;
    // Never retain a client password or other user-supplied secrets.
    const bool valid = identity(*r) && !r->Password[0] &&
                       (read(r->TradingDay).empty() || read(r->TradingDay) == day);
    return enqueue([this,valid,id](Generation) {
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
      spi->OnRspUserLogin(info.ErrorID ? nullptr : &row,&info,id,true);
    });
  }
  int ReqUserLogout(CThostFtdcUserLogoutField* r, int id) override {
    if (!r) return -1;
    return enqueue([this,valid=identity(*r),id](Generation) {
      auto info = response(!logged ? 9001 : !valid ? 9003 : 0);
      CThostFtdcUserLogoutField row{};
      if (!info.ErrorID) {
        logged = false;
        subscriptions.reset();
        inquiries.reset();
        put(row.BrokerID,"9999");
        put(row.UserID,"10");
      }
      spi->OnRspUserLogout(info.ErrorID ? nullptr : &row,&info,id,true);
    });
  }
  int SubscribeMarketData(char** ids, int count) override { return subscribe(ids,count,false,true); }
  int UnSubscribeMarketData(char** ids, int count) override { return subscribe(ids,count,false,false); }
  int SubscribeForQuoteRsp(char** ids, int count) override { return subscribe(ids,count,true,true); }
  int UnSubscribeForQuoteRsp(char** ids, int count) override { return subscribe(ids,count,true,false); }

  int ReqQryMulticastInstrument(CThostFtdcQryMulticastInstrumentField* r, int id) override {
    if (!r) return -1;
    return enqueue([this,request=*r,id](Generation g) {
      const Text symbol = read(request.InstrumentID);
      auto info = response(logged ? 0 : 9001);
      const auto single = indexOf(symbol);
      if (info.ErrorID || (request.TopicID && request.TopicID != topic) ||
          (!symbol.empty() && single == contracts.size())) {
        spi->OnRspQryMulticastInstrument(nullptr,&info,id,true);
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
        spi->OnRspQryMulticastInstrument(&row,&ok,id,i+1 == end);
      }
    });
  }
  int ReplayHeartBeatWarning(int seconds) override {
    if (seconds < 0) return -1;
    return enqueue([this,seconds](Generation) { spi->OnHeartBeatWarning(seconds); },true);
  }
  int ReplayRspError(const CThostFtdcRspInfoField* info, int id, bool last) override {
    if (!info) return -1;
    return enqueue([this,copy=*info,id,last](Generation) mutable {
      spi->OnRspError(&copy,id,last);
    },true);
  }
  int ReplayFrontDisconnected(int reason) override {
    return enqueue([this,reason](Generation) {
      // Drop work queued against the old connection. Do not automatically
      // replay identity or subscriptions on behalf of the consumer.
      const auto reconnect = ++generation;
      logged = false;
      subscriptions.reset();
      inquiries.reset();
      spi->OnFrontDisconnected(reason);
      if (current(reconnect)) spi->OnFrontConnected();
    },true);
  }
  int ReplayRtnDepthMarketData(const CThostFtdcDepthMarketDataField* r) override {
    return replay(r,&Api::subscriptions,&CThostFtdcMdSpi::OnRtnDepthMarketData);
  }
  int ReplayRtnForQuoteRsp(const CThostFtdcForQuoteRspField* r) override {
    return replay(r,&Api::inquiries,&CThostFtdcMdSpi::OnRtnForQuoteRsp);
  }
};
} // namespace

#ifdef GTRADER_MD_PRODUCTION_FLAG
CThostFtdcMdApi* CThostFtdcMdApi::CreateFtdcMdApi(const char*, bool, bool, bool) {
#else
CThostFtdcMdApi* CThostFtdcMdApi::CreateFtdcMdApi(const char*, bool, bool) {
#endif
  return new Api;
}
const char* CThostFtdcMdApi::GetApiVersion() { return "GTrader Offline MD 1.0"; }
