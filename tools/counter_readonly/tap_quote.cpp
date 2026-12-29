// One-shot read-only commodity query against the TAP quote simulator.
// The caller provides a private working directory and a status pipe on fd 3.
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <TapQuoteAPI.h>

namespace {
using namespace std::chrono_literals;

void report(const char* stage,int code=0,unsigned rows=0) {
  ::dprintf(3,"tap_quote=%s code=%d rows=%u\n",stage,code,rows);
}

template<std::size_t N>
bool field(char (&out)[N]) {
  if (!std::cin.getline(out,N) || !out[0]) return false;
  return std::strlen(out)+!std::cin.eof()==static_cast<std::size_t>(std::cin.gcount()) &&
         !std::strchr(out,'\r');
}

// A non-null callback can still carry a zeroed or incomplete commodity.
// Check only the identity. Prices and contract economics are out of scope.
template<std::size_t N>
bool valid_code(const char (&code)[N]) {
  bool nonblank=false;
  for (unsigned char c:code) {
    if (!c) return nonblank;
    if (c<' ' || c==127) return false;
    if (c!=' ') nonblank=true;
  }
  return false; // Missing terminator in the SDK field.
}

bool valid_commodity(const TapAPICommodity& key) {
  static constexpr std::array types{
    TAPI_COMMODITY_TYPE_SPOT,TAPI_COMMODITY_TYPE_FUTURES,TAPI_COMMODITY_TYPE_OPTION,
    TAPI_COMMODITY_TYPE_SPREAD_MONTH,TAPI_COMMODITY_TYPE_SPREAD_COMMODITY,
    TAPI_COMMODITY_TYPE_BUL,TAPI_COMMODITY_TYPE_BER,TAPI_COMMODITY_TYPE_STD,
    TAPI_COMMODITY_TYPE_STG,TAPI_COMMODITY_TYPE_PRT,TAPI_COMMODITY_TYPE_BLT,
    TAPI_COMMODITY_TYPE_BRT,TAPI_COMMODITY_TYPE_DIRECTFOREX,TAPI_COMMODITY_TYPE_INDIRECTFOREX,
    TAPI_COMMODITY_TYPE_CROSSFOREX,TAPI_COMMODITY_TYPE_INDEX,TAPI_COMMODITY_TYPE_STOCK,
    TAPI_COMMODITY_TYPE_SPOT_TRADINGDEFER,TAPI_COMMODITY_TYPE_FUTURE_LOCK,
    TAPI_COMMODITY_TYPE_EFP,TAPI_COMMODITY_TYPE_TAS
  };
  return valid_code(key.ExchangeNo) && valid_code(key.CommodityNo) &&
         std::find(types.begin(),types.end(),key.CommodityType)!=types.end();
}

struct Input {
  TAPISTR_40 host{};
  TAPIUINT16 port{};
  TapAPIApplicationInfo app{};
  TapAPIQuoteLoginAuth login{};

  bool read() {
    char number[6]{};
    if (!field(host) || !field(number) || !field(app.AuthCode) || std::strlen(app.AuthCode)!=512 ||
        !field(login.UserNo) || !field(login.Password)) return false;
    const auto end=number+std::strlen(number);
    const auto parsed=std::from_chars(number,end,port);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || !port) return false;
    std::strcpy(app.KeyOperationLogPath,"./");
    app.IsLogEncryption=APIYNFLAG_YES;
    login.ISModifyPassword=APIYNFLAG_NO;
    login.ISDDA=APIYNFLAG_NO;
    return true;
  }
};

class Probe final : public ITapQuoteAPINotify {
  const Input& input_;
  std::mutex mutex_;
  std::condition_variable changed_;
  bool logged_in_{},ready_{},querying_{},complete_{},failed_{},closing_{};
  TAPIUINT32 session_{};
  unsigned rows_{};

  // All callbacks and the waiting thread hold mutex_ when changing state.
  void fail(const char* stage,int code) {
    if (!failed_) report(stage,code);
    failed_=true;
    changed_.notify_all();
  }

public:
  explicit Probe(const Input& input):input_(input) {}

  bool run(ITapQuoteAPI& api) {
    if (auto rc=api.SetAPINotify(this)) { report("notify",rc); return false; }
    if (auto rc=api.SetHostAddress(input_.host,input_.port)) { report("host",rc); return false; }
    if (auto rc=api.Login(&input_.login)) { report("login_request",rc); return false; }
    {
      std::unique_lock lock(mutex_);
      if (!changed_.wait_for(lock,20s,[&]{return failed_ || (logged_in_ && ready_);}))
        fail("ready_timeout",-1);
      if (failed_) return false;
      report("ready");
      querying_=true;
    }

    // Synchronous callbacks are possible. Check the returned session ID
    // only after both the request and the final response have completed.
    TAPIUINT32 id{};
    const auto rc=api.QryCommodity(&id);
    std::unique_lock lock(mutex_);
    if (rc) fail("query_request",rc);
    if (!changed_.wait_for(lock,8s,[&]{return failed_ || complete_;}))
      fail("query_timeout",-1);
    if (failed_) return false;
    if (session_!=id) { fail("session_mismatch",-1); return false; }
    if (!rows_) { fail("no_commodities",-1); return false; }
    report("commodities",0,rows_);
    return true;
  }

  bool finish() {
    std::lock_guard lock(mutex_);
    closing_=true;
    return !failed_;
  }

  void OnRspLogin(TAPIINT32 code,const TapAPIQuotLoginRspInfo* info) override {
    std::lock_guard lock(mutex_);
    if (closing_ || failed_) return;
    if (code) return fail("login",code);
    if (!info || logged_in_ || std::strncmp(input_.login.UserNo,info->UserNo,sizeof(info->UserNo)))
      return fail("login_mismatch",-1);
    logged_in_=true;
    report("login");
    changed_.notify_all();
  }
  void OnAPIReady() override {
    std::lock_guard lock(mutex_);
    if (closing_ || failed_) return;
    if (ready_ || !logged_in_) return fail("unexpected_ready",-1);
    ready_=true;
    changed_.notify_all();
  }
  void OnDisconnect(TAPIINT32 code) override {
    std::lock_guard lock(mutex_);
    if (!closing_) fail("disconnected",code);
  }
  void OnRspQryCommodity(TAPIUINT32 id,TAPIINT32 code,TAPIYNFLAG last,
                         const TapAPIQuoteCommodityInfo* info) override {
    std::lock_guard lock(mutex_);
    if (closing_ || failed_) return;
    if (code) return fail("commodities",code);
    if (!querying_ || complete_ || (rows_ && id!=session_) ||
        (last!=APIYNFLAG_YES && last!=APIYNFLAG_NO) ||
        (info ? !valid_commodity(info->Commodity) : last!=APIYNFLAG_YES))
      return fail("invalid_reply",-1);
    session_=id;
    if (info) ++rows_;
    if (last==APIYNFLAG_YES) {
      complete_=true;
      changed_.notify_all();
    }
  }

  // Required interface methods. No contracts or subscriptions are requested.
  void OnRspQryContract(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIQuoteContractInfo*) override {}
  void OnRspSubscribeQuote(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIQuoteWhole*) override {}
  void OnRspUnSubscribeQuote(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIContract*) override {}
  void OnRtnQuote(const TapAPIQuoteWhole*) override {}
};
} // namespace

int main() {
  if (::fcntl(3,F_GETFD)<0) return 2;
  Input input;
  if (!input.read()) { report("input",-1); return 2; }
  if (auto rc=SetTapQuoteAPILogLevel(APILOGLEVEL_NONE)) { report("log_level",rc); return 1; }
  if (auto rc=SetTapQuoteAPIDataPath("./")) { report("log_path",rc); return 1; }
  Probe probe(input);
  TAPIINT32 code{};
  std::unique_ptr<ITapQuoteAPI,decltype(&FreeTapQuoteAPI)> api(
      CreateTapQuoteAPI(&input.app,code),FreeTapQuoteAPI);
  if (!api || code) { report("create",code); return 1; }
  const bool passed=probe.run(*api);
  const bool clean=probe.finish();
  api->Disconnect();
  api.reset();
  if (!passed || !clean) return 1;
  report("passed");
  return 0;
}
