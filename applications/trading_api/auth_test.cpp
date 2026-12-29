#include <ThostFtdcTraderApi.h>
#include "ctp_features.inc"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>

namespace {
template<class T> T request() {
  T r{};
  std::strcpy(r.BrokerID, "9999");
  std::strcpy(r.UserID, "10");
  return r;
}
struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;
  int next = 1;
  void OnFrontConnected() override {
    auto method = request<CThostFtdcReqUserAuthMethodField>();
    auto captcha = request<CThostFtdcReqGenUserCaptchaField>();
    auto image = request<CThostFtdcReqUserLoginWithCaptchaField>();
    auto change = request<CThostFtdcUserPasswordUpdateField>();
    auto logout = request<CThostFtdcUserLogoutField>();
    auto text = request<CThostFtdcReqGenUserTextField>();
    auto sms = request<CThostFtdcReqUserLoginWithTextField>();
    auto otp = request<CThostFtdcReqUserLoginWithOTPField>();
    auto login = request<CThostFtdcReqUserLoginField>();
    assert(api->ReqUserAuthMethod(&method, 1) == 0);
    std::strcpy(image.Captcha, "2468");
    assert(api->ReqUserLoginWithCaptcha(&image, 2) == 0); // no challenge
    assert(api->ReqGenUserCaptcha(&captcha, 3) == 0);
    assert(api->ReqUserLoginWithCaptcha(&image, 4) == 0);
    std::strcpy(change.NewPassword, "SIM-PASS-1");
    assert(api->ReqUserPasswordUpdate(&change, 5) == 0);
    assert(api->ReqUserPasswordUpdate(&change, 6) == 0); // wrong old value
    assert(api->ReqUserLogout(&logout, 7) == 0);
    assert(api->ReqUserLogin(&login, 8) == 0); // prior value rejected
    std::strcpy(sms.Password, "SIM-PASS-1");
    std::strcpy(sms.Text, "135790");
    assert(api->ReqGenUserText(&text, 9) == 0);
    assert(api->ReqUserLoginWithText(&sms, 10) == 0);
    assert(api->ReqUserLogout(&logout, 11) == 0);
    assert(api->ReqUserLoginWithText(&sms, 12) == 0); // already consumed
    std::strcpy(otp.Password, "SIM-PASS-1");
    std::strcpy(otp.OTPPassword, "864200");
    assert(api->ReqUserLoginWithOTP(&otp, 13) == 0);
    assert(api->ReqUserLogout(&logout, 14) == 0);
    assert(api->ReqUserLoginWithOTP(&otp, 15) == 0);
    std::strcpy(login.Password, "SIM-PASS-1");
#ifdef GTRADER_CTP_SMS
    auto send = request<CThostFtdcReqGenSMSCodeField>();
    assert(api->ReqGenSMSCode(&send, 16) == 0);
    std::strcpy(login.SMSCode, "135790");
#else
    assert(api->ReqUserAuthMethod(&method, 16) == 0);
#endif
    assert(api->ReqUserLogin(&login, 17) == 0);
    std::strcpy(method.TradingDay, "19990101");
    assert(api->ReqUserAuthMethod(&method, 18) == 0);
  }
  void verify(CThostFtdcRspInfoField* e, int id, bool last, bool good) {
    assert(next++ == id && last && e && (e->ErrorID == 0) == good);
  }
  void OnRspUserAuthMethod(CThostFtdcRspUserAuthMethodField* r, CThostFtdcRspInfoField* e,
                           int id, bool last) override {
    verify(e, id, last, id != 18);
    if (id == 18) { assert(!r); done.set_value(); }
    else assert(r && r->UsableAuthMethod == 7);
  }
  void OnRspGenUserCaptcha(CThostFtdcRspGenUserCaptchaField* r, CThostFtdcRspInfoField* e,
                           int id, bool last) override {
    verify(e, id, last, true);
    assert(id == 3 && r && r->CaptchaInfoLen == 106 && !std::memcmp(r->CaptchaInfo, "BM", 2));
  }
  void OnRspUserPasswordUpdate(CThostFtdcUserPasswordUpdateField* r, CThostFtdcRspInfoField* e,
                               int id, bool last) override {
    verify(e, id, last, id == 5);
    if (id == 5) assert(r && !r->OldPassword[0] && !r->NewPassword[0]);
    else assert(id == 6 && !r);
  }
  void OnRspGenUserText(CThostFtdcRspGenUserTextField* r, CThostFtdcRspInfoField* e,
                        int id, bool last) override {
    verify(e, id, last, true);
    assert(id == 9 && r && r->UserTextSeq == 1);
  }
#ifdef GTRADER_CTP_SMS
  void OnRspGenSMSCode(CThostFtdcRspGenSMSCodeField* r, CThostFtdcRspInfoField* e,
                       int id, bool last) override {
    verify(e, id, last, true);
    assert(id == 16 && r && r->GenTime[0]);
  }
#endif
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    const bool ok = id == 4 || id == 10 || id == 13 || id == 17;
    verify(e, id, last, ok);
    assert(bool(r) == ok && bool(api->GetTradingDay()[0]) == ok);
  }
  void OnRspUserLogout(CThostFtdcUserLogoutField*, CThostFtdcRspInfoField* e,
                       int id, bool last) override { verify(e, id, last, true); }
};
}
int main() {
  Client c;
  auto done = c.done.get_future();
  char address[] = "sim://offline";
  c.api->RegisterSpi(&c);
  c.api->RegisterFront(address);
  c.api->Init();
  assert(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  c.api->RegisterSpi(nullptr);
  c.api->Release();
}
