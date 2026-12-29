// Standalone CTP 6.7.13 simulation check. No trading commands or settlement updates.
#include <ThostFtdcTraderApi.h>
#include <ThostFtdcMdApi.h>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

namespace {
using namespace std::chrono_literals;
using Info=CThostFtdcRspInfoField;

template<std::size_t N>
bool field(char (&out)[N]) {
  if (!std::cin.getline(out,N) || !out[0]) return false;
  return std::strlen(out)+!std::cin.eof()==static_cast<std::size_t>(std::cin.gcount()) &&
         !std::strchr(out,'\r');
}

struct Input {
  bool market{},production_api{};
  char front[128]{};
  CThostFtdcReqUserLoginField login{};
  CThostFtdcReqAuthenticateField auth{};
  bool read() {
    std::string mode,version;
    if (!std::getline(std::cin,mode) || (mode!="simulation-trade" && mode!="simulation-md") ||
        !std::getline(std::cin,version) || (version!="production" && version!="evaluation"))
      return false;
    market=mode=="simulation-md";
    production_api=version=="production"; // SDK protocol version, independent of the site.
    if (!field(front) || std::strncmp(front,"tcp://",6) || !field(login.BrokerID) ||
        !field(login.UserID) || !field(login.Password) || !field(login.UserProductInfo)) return false;
    if (std::strlen(login.UserID)>=sizeof(TThostFtdcInvestorIDType)) return false;
    std::strcpy(auth.BrokerID,login.BrokerID);
    std::strcpy(auth.UserID,login.UserID);
    std::strcpy(auth.UserProductInfo,login.UserProductInfo);
    return market || (field(auth.AppID) && field(auth.AuthCode));
  }
};

class Probe final:public CThostFtdcTraderSpi,public CThostFtdcMdSpi {
  Input& input_;
  std::mutex mutex_;
  std::condition_variable cv_;
  enum Step { connect,authenticate,login,funds,positions };
  Step pending_=connect;
  bool done_{},closing_{};
  int error_{};
  unsigned rows_{};

  void record(const char* stage,int code=0,unsigned rows=0) const {
    ::dprintf(3,"ctp_%s=%s code=%d rows=%u\n",input_.market?"md":"trade",stage,code,rows);
  }
  void fail(int code) {
    if (!error_) error_=code ? code : -1;
    cv_.notify_all();
  }
  void receive(Step step,int id,Info* info,bool last,bool present,bool valid) {
    std::lock_guard lock(mutex_);
    if (closing_ || error_) return;
    // Some MdApi sessions acknowledge their sole login with request ID 0.
    // Never accept that convention on a trading callback.
    const bool implicit=input_.market && step==login && id==0;
    if (pending_!=step || (id!=step && !implicit) || done_) return fail(-2);
    if (implicit) record("implicit_login_id");
    if (info && info->ErrorID) return fail(info->ErrorID);
    if (!last && (!present || step==authenticate || step==login)) return fail(-6);
    if (present && !valid) return fail(-3);
    rows_+=present;
    if (last) {
      if (step!=positions && !rows_) return fail(-4);
      done_=true;
      cv_.notify_all();
    }
  }
  template<class Send>
  bool request(Step step,const char* stage,Send send) {
    std::unique_lock lock(mutex_);
    if (!error_) {
      pending_=step;
      done_=false;
      rows_=0;
      lock.unlock();
      const int result=send();
      lock.lock();
      if (result) fail(result);
      if (!cv_.wait_for(lock,15s,[&]{return done_ || error_;})) fail(-5);
    }
    record(stage,error_,rows_);
    return !error_;
  }
  template<class T>
  bool user(T* data) const {
    return data && !std::strncmp(input_.login.BrokerID,data->BrokerID,sizeof(data->BrokerID)) &&
           !std::strncmp(input_.login.UserID,data->UserID,sizeof(data->UserID));
  }
public:
  explicit Probe(Input& input):input_(input) {}
  void OnFrontConnected() override { receive(connect,0,nullptr,true,true,true); }
  void OnFrontDisconnected(int code) override {
    std::lock_guard lock(mutex_);
    if (!closing_) fail(code);
  }
  void OnRspError(Info* info,int,bool) override {
    std::lock_guard lock(mutex_);
    if (!closing_) fail(info ? info->ErrorID : -1);
  }
  void OnRspAuthenticate(CThostFtdcRspAuthenticateField* data,Info* e,int id,bool last) override {
    receive(authenticate,id,e,last,data,user(data));
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* data,Info* e,int id,bool last) override {
    // A market front may omit identity fields. Reject any conflicting
    // values, and require a successful response even in an anonymous feed.
    const bool market=input_.market && e && data &&
        (!data->BrokerID[0] || !std::strncmp(input_.login.BrokerID,data->BrokerID,sizeof(data->BrokerID))) &&
        (!data->UserID[0] || !std::strncmp(input_.login.UserID,data->UserID,sizeof(data->UserID)));
    receive(login,id,e,last,data,market || user(data));
  }
  void OnRspQryTradingAccount(CThostFtdcTradingAccountField* data,Info* e,int id,bool last) override {
    receive(funds,id,e,last,data,data && !std::strncmp(input_.login.UserID,data->AccountID,sizeof(data->AccountID))
            && !std::strncmp(input_.login.BrokerID,data->BrokerID,sizeof(data->BrokerID)));
  }
  void OnRspQryInvestorPosition(CThostFtdcInvestorPositionField* data,Info* e,int id,bool last) override {
    receive(positions,id,e,last,data,data && !std::strncmp(input_.login.UserID,data->InvestorID,sizeof(data->InvestorID))
            && !std::strncmp(input_.login.BrokerID,data->BrokerID,sizeof(data->BrokerID)));
  }
  bool check(CThostFtdcMdApi& api) {
    return request(login,"login",[&]{return api.ReqUserLogin(&input_.login,login);});
  }
  bool check(CThostFtdcTraderApi& api) {
    if (!request(authenticate,"auth",[&]{return api.ReqAuthenticate(&input_.auth,authenticate);}) ||
        !request(login,"login",[&]{return api.ReqUserLogin(&input_.login,login);})) return false;
    CThostFtdcQryTradingAccountField account{};
    std::strcpy(account.BrokerID,input_.login.BrokerID);
    std::strcpy(account.InvestorID,input_.login.UserID);
    if (!request(funds,"funds",[&]{return api.ReqQryTradingAccount(&account,funds);})) return false;
    std::this_thread::sleep_for(1100ms);
    CThostFtdcQryInvestorPositionField position{};
    std::strcpy(position.BrokerID,input_.login.BrokerID);
    std::strcpy(position.InvestorID,input_.login.UserID);
    return request(positions,"positions",[&]{return api.ReqQryInvestorPosition(&position,positions);});
  }
  template<class Api>
  bool run(Api* api) {
    if (!api) { record("create",-1); return false; }
    api->RegisterSpi(this);
    api->RegisterFront(input_.front);
    bool ok=request(connect,"connect",[&]{api->Init();return 0;}) && check(*api);
    {
      std::lock_guard lock(mutex_);
      closing_=true;
      ok=ok && !error_;
    }
    api->RegisterSpi(nullptr);
    api->Release();
    if (ok) record("passed");
    return ok;
  }
};
} // namespace

int main() {
  Input input;
  if (::fcntl(3,F_GETFD)<0 || !input.read()) return 2;
  Probe probe(input);
  if (input.market)
    return !probe.run(CThostFtdcMdApi::CreateFtdcMdApi("./",false,false,input.production_api));
  return !probe.run(CThostFtdcTraderApi::CreateFtdcTraderApi("./",input.production_api));
}
