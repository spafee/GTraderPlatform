#include <ThostFtdcTraderApiEx.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <vector>

namespace {
using Account = CThostFtdcTradingAccountField;
using Request = CThostFtdcReqTransferField;
using Transfer = CThostFtdcRspTransferField;
using Amount = CThostFtdcNotifyQueryAccountField;
using Serial = CThostFtdcTransferSerialField;

template<class T> T bank() {
  T r{};
  std::strcpy(r.BankID, "SIM");
  std::strcpy(r.BrokerID, "9999");
  std::strcpy(r.AccountID, "10");
  std::strcpy(r.CurrencyID, "CNY");
  return r;
}
template<class T> void clean(const T& row) {
  assert(!row.BankPassWord[0] && !row.Password[0] && !row.Digest[0] &&
         !row.IdentifiedCardNo[0] && !row.CustomerName[0] && !row.LongCustomerName[0]);
  assert(!std::strcmp(row.BankAccount, "SIM-10"));
}

struct Client final : CThostFtdcTraderSpiEx {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::mutex mutex;
  std::condition_variable cv;
  int marker{};
  std::map<int, int> status;
  std::vector<Account> funds;
  std::vector<Transfer> transfers;
  std::vector<Serial> history;
  std::vector<Amount> balance;
  Account agent{};
  void signal() {
    std::lock_guard guard(mutex);
    ++marker;
    cv.notify_one();
  }
  void wait() {
    std::unique_lock lock(mutex);
    assert(cv.wait_for(lock, std::chrono::seconds(5), [&] { return marker; }));
    --marker;
  }
  explicit Client(bool subscribe = true) {
    char address[] = "sim://offline";
    api->RegisterSpi(this);
    api->RegisterFront(address);
    api->SubscribePrivateTopic(subscribe ? THOST_TERT_QUICK : THOST_TERT_NONE);
    api->Init();
    wait();
  }
  ~Client() {
    api->RegisterSpi(nullptr);
    api->Release();
  }
  void login(int id) {
    CThostFtdcReqUserLoginField r{};
    std::strcpy(r.BrokerID, "9999");
    std::strcpy(r.UserID, "10");
    assert(api->ReqUserLogin(&r, id) == 0);
  }
  void drain() {
    CThostFtdcQryTransferBankField end{};
    assert(api->ReqQryTransferBank(&end, 999) == 0);
    wait();
  }
  void reply(int id, CThostFtdcRspInfoField* e, bool last) {
    assert(e && last && status.emplace(id, e->ErrorID).second);
  }
  void OnFrontConnected() override { signal(); }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    reply(id, e, last);
    assert(r && !e->ErrorID);
  }
  void OnRspTradingAccountPasswordUpdate(CThostFtdcTradingAccountPasswordUpdateField* r,
                                          CThostFtdcRspInfoField* e, int id, bool last) override {
    reply(id, e, last);
    if (id == 800) assert(e->ErrorID && !r);
    else assert(!e->ErrorID && r && !r->NewPassword[0] && !r->OldPassword[0]);
  }
  void OnRspQryTransferBank(CThostFtdcTransferBankField* r, CThostFtdcRspInfoField* e,
                            int id, bool last) override {
    if (id == 999) {
      assert(last && !e->ErrorID && r && r->IsActive && !std::strcmp(r->BankID, "SIM"));
      signal();
    } else {
      reply(id, e, last);
      assert(!r && !e->ErrorID);
    }
  }
  void OnRspQryContractBank(CThostFtdcContractBankField* r, CThostFtdcRspInfoField* e,
                            int id, bool last) override {
    reply(id, e, last);
    assert(!e->ErrorID && r && !std::strcmp(r->BankBrchID, "0001"));
  }
  void OnRspQryAccountregister(CThostFtdcAccountregisterField* r, CThostFtdcRspInfoField* e,
                               int id, bool last) override {
    reply(id, e, last);
    assert(!e->ErrorID && r && !std::strcmp(r->BankAccount, "SIM-10") && !r->IdentifiedCardNo[0]);
  }
  void OnRspQrySecAgentACIDMap(CThostFtdcSecAgentACIDMapField* r, CThostFtdcRspInfoField* e,
                               int id, bool last) override {
    reply(id, e, last);
    assert(!e->ErrorID && r && !std::strcmp(r->BrokerSecAgentID, "AGENT10"));
  }
  void OnRspQrySecAgentCheckMode(CThostFtdcSecAgentCheckModeField* r, CThostFtdcRspInfoField* e,
                                 int id, bool last) override {
    reply(id, e, last);
    assert(!e->ErrorID && r && r->CheckSelfAccount);
  }
  void OnRspQrySecAgentTradeInfo(CThostFtdcSecAgentTradeInfoField* r, CThostFtdcRspInfoField* e,
                                 int id, bool last) override {
    reply(id, e, last);
    assert(!e->ErrorID && r && !std::strcmp(r->InvestorID, "10"));
  }
  void OnRspQrySecAgentTradingAccount(Account* r, CThostFtdcRspInfoField* e,
                                      int id, bool last) override {
    reply(id, e, last);
    if (e->ErrorID) assert(!r);
    else agent = *r;
  }
  void OnRspQryTransferSerial(Serial* r, CThostFtdcRspInfoField* e, int id, bool last) override {
    assert(!e->ErrorID);
    if (r) history.push_back(*r);
    if (last) reply(id, e, last);
  }
  void transferReply(Request* r, CThostFtdcRspInfoField* e, int id, bool last) {
    reply(id, e, last);
    if (e->ErrorID) { assert(!r); return; }
    assert(r);
    clean(*r);
    assert(!r->Message[0]);
    r->TradeAmount = 0;
    if (id == 900) {
      api->RegisterSpi(nullptr);
      signal();
    }
  }
  void OnRspFromBankToFutureByFuture(Request* r, CThostFtdcRspInfoField* e,
                                      int id, bool last) override {
    transferReply(r, e, id, last);
  }
  void OnRspFromFutureToBankByFuture(Request* r, CThostFtdcRspInfoField* e,
                                      int id, bool last) override {
    transferReply(r, e, id, last);
  }
  void OnRtnFromBankToFutureByFuture(Transfer* r) override {
    assert(r && !std::strcmp(r->TradeCode, "202001"));
    clean(*r);
    transfers.push_back(*r);
  }
  void OnRtnFromFutureToBankByFuture(Transfer* r) override {
    assert(r && !std::strcmp(r->TradeCode, "202002"));
    clean(*r);
    transfers.push_back(*r);
  }
  void OnRtnTradingAccount(Account* r) override { funds.push_back(*r); }
  void OnRspQueryBankAccountMoneyByFuture(CThostFtdcReqQueryAccountField* r,
                                           CThostFtdcRspInfoField* e, int id, bool last) override {
    reply(id, e, last);
    if (e->ErrorID) assert(!r);
    else clean(*r);
  }
  void OnRtnQueryBankBalanceByFuture(Amount* r) override {
    clean(*r);
    balance.push_back(*r);
  }
  void hold() {
    CThostFtdcInputOrderField o{};
    std::strcpy(o.BrokerID, "9999");
    std::strcpy(o.InvestorID, "10");
    std::strcpy(o.InstrumentID, "TEST99");
    std::strcpy(o.OrderRef, "00001");
    o.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
    o.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    o.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    o.Direction = THOST_FTDC_D_Buy;
    o.LimitPrice = 100;
    o.VolumeTotalOriginal = 100;
    o.TimeCondition = THOST_FTDC_TC_GFD;
    o.VolumeCondition = THOST_FTDC_VC_AV;
    o.ContingentCondition = THOST_FTDC_CC_Immediately;
    o.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
    assert(api->ReqOrderInsert(&o, 28) == 0);
  }
};

void exercise() {
  Client c;
  auto* api = c.api;
  auto in = bank<Request>();
  in.TradeAmount = 123.45;
  in.FutureSerial = 501;
  std::strcpy(in.BankPassWord, "test");
  std::strcpy(in.CustomerName, "test");
  std::strcpy(in.IdentifiedCardNo, "test");
  std::strcpy(in.Message, "test");
  std::strcpy(in.Digest, "test");
  assert(api->ReqFromBankToFutureByFuture(&in, 1) == 0);
  c.login(2);
  auto reg = bank<CThostFtdcQryAccountregisterField>();
  assert(api->ReqQryAccountregister(&reg, 3) == 0);
  CThostFtdcQryContractBankField cb{};
  std::strcpy(cb.BrokerID, "9999");
  assert(api->ReqQryContractBank(&cb, 4) == 0);
  CThostFtdcQryTransferBankField other{};
  std::strcpy(other.BankID, "NO");
  assert(api->ReqQryTransferBank(&other, 5) == 0);
  CThostFtdcQrySecAgentACIDMapField map{};
  std::strcpy(map.BrokerID, "9999");
  assert(api->ReqQrySecAgentACIDMap(&map, 6) == 0);
  CThostFtdcQrySecAgentCheckModeField mode{};
  std::strcpy(mode.BrokerID, "9999");
  std::strcpy(mode.InvestorID, "10");
  assert(api->ReqQrySecAgentCheckMode(&mode, 7) == 0);
  CThostFtdcQrySecAgentTradeInfoField info{};
  std::strcpy(info.BrokerID, "9999");
  std::strcpy(info.BrokerSecAgentID, "AGENT10");
  assert(api->ReqQrySecAgentTradeInfo(&info, 8) == 0);
  auto serial = bank<CThostFtdcQryTransferSerialField>();
  assert(api->ReqQryTransferSerial(&serial, 9) == 0);
  c.drain();
  assert(c.history.empty() && c.status.at(1) && c.status.size() == 9);
  assert(api->ReqFromBankToFutureByFuture(&in, 10) == 0);
  assert(api->ReqFromBankToFutureByFuture(&in, 11) == 0);
  auto out = in;
  out.TradeAmount = 23.44;
  assert(api->ReqFromFutureToBankByFuture(&out, 12) == 0); // Cross-direction conflict.
  out.FutureSerial = 502;
  assert(api->ReqFromFutureToBankByFuture(&out, 13) == 0);
  auto invalid = in;
  invalid.FutureSerial = 503;
  invalid.TradeAmount = 0.005;
  assert(api->ReqFromBankToFutureByFuture(&invalid, 14) == 0);
  invalid.TradeAmount = std::numeric_limits<double>::quiet_NaN();
  assert(api->ReqFromBankToFutureByFuture(&invalid, 15) == 0);
  invalid.TradeAmount = 500000;
  assert(api->ReqFromBankToFutureByFuture(&invalid, 16) == 0);
  invalid.TradeAmount = 1;
  std::strcpy(invalid.AccountID, "11");
  assert(api->ReqFromFutureToBankByFuture(&invalid, 17) == 0);
  std::strcpy(invalid.AccountID, "10");
  std::strcpy(invalid.Password, "unknown");
  assert(api->ReqFromFutureToBankByFuture(&invalid, 18) == 0);
  auto money = bank<CThostFtdcReqQueryAccountField>();
  std::strcpy(money.BankPassWord, "test");
  assert(api->ReqQueryBankAccountMoneyByFuture(&money, 19) == 0);
  assert(api->ReqQryTransferSerial(&serial, 20) == 0);
  CThostFtdcQryTradingAccountField agent{};
  std::strcpy(agent.BrokerID, "9999");
  std::strcpy(agent.InvestorID, "10");
  assert(api->ReqQrySecAgentTradingAccount(&agent, 21) == 0);
  std::strcpy(agent.InvestorID, "11");
  assert(api->ReqQrySecAgentTradingAccount(&agent, 22) == 0);
  c.drain();
  for (int id : {11, 12, 14, 15, 16, 17, 18, 22}) assert(c.status.at(id));
  assert(!c.status.at(10) && !c.status.at(13) && !c.status.at(19));
  assert(c.transfers.size() == 2 && c.history.size() == 2 && c.balance.size() == 1);
  assert(c.transfers[0].TradeAmount == 123.45 && c.transfers[1].TradeAmount == 23.44);
  assert(c.history[0].FutureSerial == 501 && c.history[1].FutureSerial == 502);
  assert(c.history[0].TradeAmount == 123.45 && c.history[1].TradeAmount == 23.44);
  assert(c.balance.back().BankUseAmount == 499899.99);
  assert(c.funds.size() == 3 && c.funds.back().Balance == c.agent.Balance);
  assert(c.agent.Deposit == 123.45 && c.agent.Withdraw == 23.44 && c.agent.Balance == 1000100.01);
  c.hold();
  out.FutureSerial = 504;
  out.TradeAmount = 900000.02;
  assert(api->ReqFromFutureToBankByFuture(&out, 29) == 0); // Available + 0.01.
  out.TradeAmount = 900000.01;
  assert(api->ReqFromFutureToBankByFuture(&out, 30) == 0);
  c.drain();
  assert(c.status.at(29) && !c.status.at(30));
  assert(c.transfers.size() == 3 && c.funds.back().Available == 0 && c.funds.back().FrozenMargin == 100000);
}

void passwordAndLimits() {
  Client c;
  c.login(1);
  CThostFtdcTradingAccountPasswordUpdateField change{};
  std::strcpy(change.BrokerID, "9999");
  std::strcpy(change.AccountID, "10");
  std::strcpy(change.NewPassword, "SIM-PASS-1");
  std::memcpy(change.CurrencyID, "CNYX", sizeof change.CurrencyID);
  assert(c.api->ReqTradingAccountPasswordUpdate(&change, 800) == 0);
  std::strcpy(change.CurrencyID, "CNY");
  assert(c.api->ReqTradingAccountPasswordUpdate(&change, 2) == 0);
  auto money = bank<CThostFtdcReqQueryAccountField>();
  auto transfer = bank<Request>();
  transfer.TradeAmount = 0.01;
  assert(c.api->ReqQueryBankAccountMoneyByFuture(&money, 3) == 0);
  assert(c.api->ReqFromBankToFutureByFuture(&transfer, 4) == 0);
  std::strcpy(transfer.Password, "SIM-PASS-1");
  std::strcpy(money.Password, "SIM-PASS-1");
  assert(c.api->ReqFromBankToFutureByFuture(&transfer, 5) == 0);
  assert(c.api->ReqQueryBankAccountMoneyByFuture(&money, 6) == 0);
  transfer.TradeAmount = 1000000.01; // Within the account balance but over the per-transfer limit.
  assert(c.api->ReqFromFutureToBankByFuture(&transfer, 7) == 0);
  c.drain();
  assert(c.status.at(3) && c.status.at(4) && !c.status.at(5) && !c.status.at(6) && c.status.at(7));
  assert(c.balance.size() == 1 && c.balance.back().BankFetchAmount == 499999.99);
  transfer.TradeAmount = 0.01;
  for (int id = 10; id <= 265; ++id) {
    assert(c.api->ReqFromBankToFutureByFuture(&transfer, id) == 0);
    if (id % 64 == 0) c.drain();
  }
  auto serial = bank<CThostFtdcQryTransferSerialField>();
  assert(c.api->ReqQryTransferSerial(&serial, 266) == 0);
  c.drain();
  assert(!c.status.at(264) && c.status.at(265) && c.history.size() == 256);
  assert(c.transfers.size() == 256 && c.funds.back().Deposit == 2.56);
}

void unsubscribe(bool detach) {
  Client c(detach);
  c.login(1);
  auto transfer = bank<Request>();
  transfer.TradeAmount = 0.01;
  assert(c.api->ReqFromBankToFutureByFuture(&transfer, detach ? 900 : 2) == 0);
  if (detach) {
    c.wait();
    c.api->RegisterSpi(&c);
  } else {
    auto money = bank<CThostFtdcReqQueryAccountField>();
    assert(c.api->ReqQueryBankAccountMoneyByFuture(&money, 3) == 0);
  }
  auto serial = bank<CThostFtdcQryTransferSerialField>();
  assert(c.api->ReqQryTransferSerial(&serial, 4) == 0);
  c.drain();
  assert(c.transfers.empty() && c.balance.empty() && c.history.size() == 1);
  assert(c.funds.size() == (detach ? 1u : 0u));
  if (!detach) assert(c.status.at(3));
}
}
int main() {
  exercise();
  passwordAndLimits();
  unsubscribe(false);
  unsubscribe(true);
}
