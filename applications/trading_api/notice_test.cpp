#include <ThostFtdcTraderApi.h>
#include "ctp_features.inc"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>
#include <string>

namespace {
struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;
  bool wantPublic{}, wantPrivate{}, detach{}, reattach{}, logged{};
  int responses{};
  std::string bulletin;
  CThostFtdcTradingNoticeInfoField message{};

  void OnFrontConnected() override {
    CThostFtdcQryNoticeField notice{};
    std::strcpy(notice.BrokerID, "9999");
    assert(api->ReqQryNotice(&notice, 1) == 0);
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID, "9999");
    std::strcpy(login.UserID, "10");
    assert(api->ReqUserLogin(&login, 2) == 0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    assert(id == 2 && last && r && e && !e->ErrorID && responses == 1);
    logged = true;
    e->ErrorID = -1; // A receiver can modify its copy without changing login state.
    if (detach) return;
    CThostFtdcQryNoticeField notice{};
    std::strcpy(notice.BrokerID, "9999");
    assert(api->ReqQryNotice(&notice, 3) == 0);
    std::strcpy(notice.BrokerID, "8888");
    assert(api->ReqQryNotice(&notice, 4) == 0);
    CThostFtdcQryTradingNoticeField query{};
    std::strcpy(query.BrokerID, "9999");
    std::strcpy(query.InvestorID, "11");
    assert(api->ReqQryTradingNotice(&query, 5) == 0);
    std::strcpy(query.InvestorID, "10");
    assert(api->ReqQryTradingNotice(&query, 6) == 0);
  }
  void OnRtnBulletin(CThostFtdcBulletinField* r) override {
    assert(logged && wantPublic && bulletin.empty() && r && r->BulletinID > 0);
    assert(!std::strcmp(r->ExchangeID, "SIM") && !std::strcmp(r->TradingDay, api->GetTradingDay()));
    assert(std::strstr(r->Content, "offline simulation"));
    bulletin = r->Content;
    r->Content[0] = 0;
    if (detach) {
      api->RegisterSpi(nullptr);
      done.set_value();
    }
  }
#ifdef GTRADER_CTP_SEQUENCE
  void OnRtnPrivateSeqNo(int seq) override {
    assert(logged && wantPrivate && seq == 1 && !message.SequenceNo);
    if (detach) {
      api->RegisterSpi(nullptr);
      if (reattach) api->RegisterSpi(this);
      done.set_value();
    }
  }
#endif
  void OnRtnTradingNotice(CThostFtdcTradingNoticeInfoField* r) override {
    assert(logged && wantPrivate && !detach && !message.SequenceNo && r && r->SequenceNo > 0);
    assert(!std::strcmp(r->BrokerID, "9999") && !std::strcmp(r->InvestorID, "10"));
    assert(std::strstr(r->FieldContent, "offline simulation"));
    message = *r;
    r->FieldContent[0] = 0;
    r->SequenceNo = 0;
  }
  void OnRspQryNotice(CThostFtdcNoticeField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    assert(last && e);
    if (id == 3) {
      assert(responses == 1 && r && !e->ErrorID && !std::strcmp(r->BrokerID, "9999"));
      assert(std::strstr(r->Content, "offline simulation") && r->SequenceLabel[0]);
      assert(wantPublic == !bulletin.empty());
      if (wantPublic) assert(bulletin == r->Content);
    } else {
      assert((id == 1 && !responses) || (id == 4 && responses == 2));
      assert(!r && e->ErrorID);
    }
    ++responses;
  }
  void OnRspQryTradingNotice(CThostFtdcTradingNoticeField* r, CThostFtdcRspInfoField* e,
                             int id, bool last) override {
    assert(last && e);
    if (id == 5) {
      assert(responses == 3 && !r && e->ErrorID);
      ++responses;
      return;
    }
    assert(id == 6 && responses == 4 && r && !e->ErrorID);
    assert(!std::strcmp(r->BrokerID, "9999") && !std::strcmp(r->InvestorID, "10"));
    assert(r->InvestorRange == THOST_FTDC_IR_Single && std::strstr(r->FieldContent, "offline simulation"));
    assert(wantPrivate == bool(message.SequenceNo));
    if (wantPrivate) {
      assert(!std::strcmp(message.FieldContent, r->FieldContent) && !std::strcmp(message.SendTime, r->SendTime));
      assert(message.SequenceSeries == r->SequenceSeries && message.SequenceNo == r->SequenceNo);
    }
    done.set_value();
  }
};

void run(bool publicStream, bool privateStream, bool detach = false, bool reattach = false) {
  Client client;
  client.wantPublic = publicStream;
  client.wantPrivate = privateStream;
  client.detach = detach;
  client.reattach = reattach;
  auto done = client.done.get_future();
  auto* api = client.api;
  char front[] = "sim://offline";
  api->RegisterSpi(&client);
  api->RegisterFront(front);
  api->SubscribePublicTopic(publicStream ? THOST_TERT_QUICK : THOST_TERT_NONE);
  api->SubscribePrivateTopic(privateStream ? THOST_TERT_QUICK : THOST_TERT_NONE);
  api->Init();
  const auto status = done.wait_for(std::chrono::seconds(5));
  api->RegisterSpi(nullptr);
  api->Release();
  assert(status == std::future_status::ready);
}
} // namespace

int main() {
  run(true, true);
  run(true, false);
  run(false, true);
  run(false, false);
  run(true, true, true);
#ifdef GTRADER_CTP_SEQUENCE
  run(false, true, true, true); // A new registration can reuse the same address.
  run(false, true, true); // Detach from the sequence callback before the notice.
#endif
}
