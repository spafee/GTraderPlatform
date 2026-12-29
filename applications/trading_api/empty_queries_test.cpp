#include <ThostFtdcTraderApi.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>

namespace {
template<class T> T investor() {
  T r{};
  std::strcpy(r.BrokerID, "9999");
  std::strcpy(r.InvestorID, "10");
  return r;
}

struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;
  int next{1};
  void OnFrontConnected() override {
    CThostFtdcQryTransferBankField banks{};
    assert(api->ReqQryTransferBank(&banks, 1) == 0);
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID, "9999");
    std::strcpy(login.UserID, "10");
    assert(api->ReqUserLogin(&login, 2) == 0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    assert(id == 2 && next++ == id && r && e && !e->ErrorID && last);
    auto exec = investor<CThostFtdcQryExecOrderField>();
    auto quote = investor<CThostFtdcQryQuoteField>();
    auto forQuote = investor<CThostFtdcQryForQuoteField>();
    auto close = investor<CThostFtdcQryOptionSelfCloseField>();
    auto action = investor<CThostFtdcQryCombActionField>();
    auto offset = investor<CThostFtdcQryOffsetSettingField>();
    auto warrant = investor<CThostFtdcQryEWarrantOffsetField>();
    auto unit = investor<CThostFtdcQryInvestUnitField>();
    CThostFtdcQryCombLegField legs{};
    CThostFtdcQryTransferSerialField serial{};
    CThostFtdcQryAccountregisterField registration{};
    CThostFtdcQryContractBankField contracts{};
    CThostFtdcQryTransferBankField banks{};
    std::strcpy(serial.BrokerID, "9999");
    std::strcpy(serial.AccountID, "10");
    std::strcpy(serial.CurrencyID, "CNY");
    std::strcpy(registration.BrokerID, "9999");
    std::strcpy(registration.AccountID, "10");
    std::strcpy(contracts.BrokerID, "9999");
    // Existing records have genuine filters. Exercise a non-matching page for each.
    std::strcpy(warrant.InstrumentID, "OTHER");
    std::strcpy(unit.InvestUnitID, "OTHER");
    std::strcpy(legs.LegInstrumentID, "OTHER");
    std::strcpy(registration.BankID, "X");
    std::strcpy(contracts.BankID, "X");
    std::strcpy(banks.BankID, "X");
    assert(api->ReqQryExecOrder(&exec, 3) == 0);
    assert(api->ReqQryQuote(&quote, 4) == 0);
    assert(api->ReqQryForQuote(&forQuote, 5) == 0);
    assert(api->ReqQryOptionSelfClose(&close, 6) == 0);
    assert(api->ReqQryCombAction(&action, 7) == 0);
    assert(api->ReqQryOffsetSetting(&offset, 8) == 0);
    assert(api->ReqQryEWarrantOffset(&warrant, 9) == 0);
    assert(api->ReqQryInvestUnit(&unit, 10) == 0);
    assert(api->ReqQryCombLeg(&legs, 11) == 0);
    assert(api->ReqQryTransferSerial(&serial, 12) == 0);
    assert(api->ReqQryAccountregister(&registration, 13) == 0);
    assert(api->ReqQryContractBank(&contracts, 14) == 0);
    assert(api->ReqQryTransferBank(&banks, 15) == 0);

    std::strcpy(exec.InvestorID, "11");
    std::strcpy(contracts.BrokerID, "other");
    std::strcpy(registration.AccountID, "11");
    std::strcpy(serial.CurrencyID, "USD");
    std::strcpy(quote.InsertTimeStart, "10:00:00");
    assert(api->ReqQryExecOrder(&exec, 16) == 0);
    assert(api->ReqQryContractBank(&contracts, 17) == 0);
    assert(api->ReqQryAccountregister(&registration, 18) == 0);
    assert(api->ReqQryTransferSerial(&serial, 19) == 0);
    assert(api->ReqQryQuote(&quote, 20) == 0);
  }
  void verify(int expected, CThostFtdcRspInfoField* e, int id, bool last) {
    assert(last && e && next++ == id && id == expected);
    const int error = id == 1 ? 9001 : (id <= 15 || id == 20) ? 0 : id <= 18 ? 9003 : 9011;
    assert(e->ErrorID == error);
    if (id == 20) done.set_value();
  }
#define PAGE(name, expected) \
  void OnRspQry##name(CThostFtdc##name##Field* row, CThostFtdcRspInfoField* e, \
                      int id, bool last) override { \
    assert(!row); \
    verify(expected, e, id, last); \
  }
  PAGE(ExecOrder, id == 16 ? 16 : 3)
  PAGE(Quote, id == 20 ? 20 : 4)
  PAGE(ForQuote, 5)
  PAGE(OptionSelfClose, 6)
  PAGE(CombAction, 7)
  PAGE(OffsetSetting, 8)
  PAGE(EWarrantOffset, 9)
  PAGE(InvestUnit, 10)
  PAGE(CombLeg, 11)
  PAGE(TransferSerial, id == 19 ? 19 : 12)
  PAGE(Accountregister, id == 18 ? 18 : 13)
  PAGE(ContractBank, id == 17 ? 17 : 14)
  PAGE(TransferBank, id == 1 ? 1 : 15)
#undef PAGE
};
} // namespace

int main() {
  Client client;
  auto done = client.done.get_future();
  char front[] = "sim://offline";
  client.api->RegisterSpi(&client);
  client.api->RegisterFront(front);
  client.api->Init();
  const auto status = done.wait_for(std::chrono::seconds(5));
  client.api->RegisterSpi(nullptr);
  client.api->Release();
  return status == std::future_status::ready ? 0 : 1;
}
