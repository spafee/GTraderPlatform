// One-shot, read-only smoke test for the iTapTrade 39.2 Linux simulator.
// Run in a private temporary directory. The wrapper supplies five stdin
// lines and a separate status pipe on fd 3. Never forward vendor text.
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <iTapTradeAPI.h>
#include <iTapAPIError.h>

namespace {
using namespace ITapTrade;
using namespace std::chrono_literals;

void report(const char* stage,long long code=0,unsigned rows=0) {
  ::dprintf(3,"tap_trade=%s code=%lld rows=%u\n",stage,code,rows);
}

template<std::size_t N>
bool field(char (&out)[N]) {
  // Reject truncation, embedded NULs and missing fields.
  if (!std::cin.getline(out,N) || !out[0]) return false;
  const auto size=std::strlen(out);
  return size+!std::cin.eof()==static_cast<std::size_t>(std::cin.gcount()) &&
         !std::strchr(out,'\r');
}

struct Input {
  TAPISTR_40 host{};
  TAPIUINT16 port{};
  TapAPIApplicationInfo app{};
  TapAPITradeLoginAuth login{};

  bool read() {
    char number[6]{};
    if (!field(host) || !field(number) || !field(app.AuthCode) || std::strlen(app.AuthCode)!=512 ||
        !field(login.UserNo) || !field(login.Password)) return false;
    const auto end=number+std::strlen(number);
    const auto parsed=std::from_chars(number,end,port);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || !port) return false;
    std::strcpy(app.KeyOperationLogPath,"./");
    app.LogLevel=APILOGLEVEL_NONE;
    app.ReConnectCount=app.ReConnectSeconds=0;
    login.ISModifyPassword=APIYNFLAG_NO;
    return true;
  }
};

// Each request is issued once. A callback may run before the request returns
// its session ID, so match the observed ID after both sides have completed.
struct Reply {
  const char* stage;
  TAPIUINT32 session{};
  unsigned rows{};
  bool seen{},done{};
};

class Probe final : public ITapTradeAPINotify {
  const Input& input_;
  std::mutex mutex_;
  std::condition_variable changed_;
  bool failed_{},connected_{},logged_in_{},ready_{},closing_{};
  Reply accounts_{"accounts"},funds_{"funds"},positions_{"positions"};
  Reply* pending_{};
  TAPISTR_20 account_{};

  void fail(const char* stage,long long code) {
    if (!failed_) report(stage,code);
    failed_=true;
    changed_.notify_all();
  }

  void row(Reply& r,TAPIUINT32 id,long long code,TAPIYNFLAG last,const char* account) {
    std::lock_guard lock(mutex_);
    if (failed_ || closing_) return;
    if (code) return fail(r.stage,code);
    if (&r!=pending_ || r.done || (r.seen && id!=r.session) ||
        (last!=APIYNFLAG_YES && last!=APIYNFLAG_NO) || (!account && last!=APIYNFLAG_YES))
      return fail("invalid_reply",-1);
    r.session=id;
    r.seen=true;
    if (account) {
      if (!*account || !std::memchr(account,0,sizeof(account_))) return fail("invalid_account",-1);
      if (&r==&accounts_) {
        // The login ID need not be a funding account number. Never guess
        // which account to query if the simulator returns multiple accounts.
        if (r.rows) return fail("ambiguous_account",-1);
        std::strcpy(account_,account);
      } else if (std::strcmp(account_,account)) return fail("account_mismatch",-1);
      ++r.rows;
    }
    if (last==APIYNFLAG_YES) {
      r.done=true;
      changed_.notify_all();
    }
  }

  template<class Send>
  bool query(Reply& reply,Send send) {
    {
      std::lock_guard lock(mutex_);
      if (failed_) return false;
      pending_=&reply;
    }
    TAPIUINT32 id{};
    const auto code=send(&id);
    std::unique_lock lock(mutex_);
    if (code) fail(reply.stage,code);
    if (!changed_.wait_for(lock,8s,[&]{return failed_ || reply.done;})) fail(reply.stage,-1);
    pending_=nullptr;
    if (failed_) return false;
    if (reply.session!=id) fail("session_mismatch",-1);
    else if (&reply==&accounts_ && !reply.rows) fail("no_account",-1);
    else if (&reply==&funds_ && !reply.rows) fail("no_funds",-1);
    else report(reply.stage,0,reply.rows);
    return !failed_;
  }

public:
  explicit Probe(const Input& input):input_(input) {}

  // Make no requests from a vendor callback. Keep the notifier alive until
  // FreeITapTradeAPI has stopped delivering callbacks.
  bool run(ITapTradeAPI& api) {
    if (auto code=api.SetAPINotify(this)) { report("notify",code); return false; }
    if (auto code=api.SetHostAddress(input_.host,input_.port)) { report("host",code); return false; }
    if (auto code=api.Login(&input_.login)) { report("login_request",code); return false; }
    {
      std::unique_lock lock(mutex_);
      if (!changed_.wait_for(lock,20s,[&]{return failed_ || (logged_in_ && ready_);}))
        fail("ready_timeout",-1);
      if (failed_) return false;
      report("ready");
    }

    TapAPIAccQryReq account{};
    if (!query(accounts_,[&](auto id){return api.QryAccount(id,&account);})) return false;
    TapAPIFundReq fund{};
    std::strcpy(fund.AccountNo,account_);
    if (!query(funds_,[&](auto id){return api.QryFund(id,&fund);})) return false;
    TapAPIPositionQryReq position{};
    std::strcpy(position.AccountNo,account_);
    return query(positions_,[&](auto id){return api.QryPosition(id,&position);});
  }

  bool finish() {
    std::lock_guard lock(mutex_);
    closing_=true;
    return !failed_;
  }

  void OnConnect(const TAPISTR_40) override {
    std::lock_guard lock(mutex_);
    if (closing_ || failed_) return;
    if (connected_ || logged_in_) return fail("reconnect",-1);
    connected_=true;
    report("connected");
  }
  void OnRspLogin(TAPIINT32 code,const TapAPITradeLoginRspInfo* info) override {
    std::lock_guard lock(mutex_);
    if (closing_ || failed_) return;
    if (logged_in_) return fail("duplicate_login",-1);
    if (code==TAPIERROR_LOGIN_LICENSE) return fail("user_not_authorized",code);
    if (code) return fail("login",code);
    if (!info || std::strncmp(input_.login.UserNo,info->UserNo,sizeof(info->UserNo)))
      return fail("login_mismatch",-1);
    logged_in_=true;
    report("login");
    changed_.notify_all();
  }
  void OnRtnContactInfo(TAPIINT32 code,TAPIYNFLAG,const TAPISTR_40) override {
    std::lock_guard lock(mutex_);
    if (closing_ || failed_) return;
    fail("second_auth_required",code);
  }
  void OnAPIReady(TAPIINT32 code) override {
    std::lock_guard lock(mutex_);
    if (closing_ || failed_) return;
    if (ready_ || !logged_in_) return fail("unexpected_ready",-1);
    if (code) return fail("ready",code);
    ready_=true;
    changed_.notify_all();
  }
  void OnDisconnect(TAPIINT32 code) override {
    std::lock_guard lock(mutex_);
    if (!closing_) fail("disconnected",code);
  }
  void OnRspQryAccount(TAPIUINT32 id,TAPIUINT32 code,TAPIYNFLAG last,const TapAPIAccountInfo* info) override {
    row(accounts_,id,code,last,info ? info->AccountNo : nullptr);
  }
  void OnRspQryFund(TAPIUINT32 id,TAPIINT32 code,TAPIYNFLAG last,const TapAPIFundData* info) override {
    row(funds_,id,code,last,info ? info->AccountNo : nullptr);
  }
  void OnRspQryPosition(TAPIUINT32 id,TAPIINT32 code,TAPIYNFLAG last,const TapAPIPositionInfo* info) override {
    row(positions_,id,code,last,info ? info->AccountNo : nullptr);
  }

  // Required by the SDK. Unsolicited updates never count as query results.
  void OnRspRequestVertificateCode(TAPIUINT32,TAPIINT32,const TapAPIRequestVertificateCodeRsp*) override {}
  void OnExpriationDate(TAPIDATE,int) override {}
  void OnRspChangePassword(TAPIUINT32,TAPIINT32) override {}
  void OnRspAuthPassword(TAPIUINT32,TAPIINT32) override {}
  void OnRspQryTradingDate(TAPIUINT32,TAPIINT32,const TapAPITradingCalendarQryRsp*) override {}
  void OnRspSetReservedInfo(TAPIUINT32,TAPIINT32,const TAPISTR_50) override {}
  void OnRtnFund(const TapAPIFundData*) override {}
  void OnRspQryExchange(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIExchangeInfo*) override {}
  void OnRspQryCommodity(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPICommodityInfo*) override {}
  void OnRspQryContract(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPITradeContractInfo*) override {}
  void OnRtnContract(const TapAPITradeContractInfo*) override {}
  void OnRspOrderAction(TAPIUINT32,TAPIINT32,const TapAPIOrderActionRsp*) override {}
  void OnRtnOrder(const TapAPIOrderInfoNotice*) override {}
  void OnRspQryOrder(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIOrderInfo*) override {}
  void OnRspQryOrderProcess(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIOrderInfo*) override {}
  void OnRspQryFill(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIFillInfo*) override {}
  void OnRtnFill(const TapAPIFillInfo*) override {}
  void OnRtnPosition(const TapAPIPositionInfo*) override {}
  void OnRspQryPositionSummary(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIPositionSummary*) override {}
  void OnRtnPositionSummary(const TapAPIPositionSummary*) override {}
  void OnRtnPositionProfit(const TapAPIPositionProfitNotice*) override {}
  void OnRspQryCurrency(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPICurrencyInfo*) override {}
};
} // namespace

int main() {
  if (::fcntl(3,F_GETFD)<0) return 2;
  Input input;
  if (!input.read()) { report("input",-1); return 2; }
  Probe probe(input);
  TAPIINT32 code{};
  std::unique_ptr<ITapTradeAPI,decltype(&FreeITapTradeAPI)> api(
      CreateITapTradeAPI(&input.app,code),FreeITapTradeAPI);
  if (!api || code) { report("create",code); return 1; }
  const bool passed=probe.run(*api);
  const bool clean=probe.finish();
  api->Disconnect();
  api.reset();
  if (!passed || !clean) return 1;
  report("passed");
  return 0;
}
