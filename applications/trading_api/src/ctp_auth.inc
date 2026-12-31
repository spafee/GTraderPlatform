  // Only named simulation fixtures can be selected. Never store client passwords,
  // telephone numbers or challenge responses in the worker queue or SPI replies.
  int userPassword{}, fundPassword{}, textSequence{};
  bool captchaIssued{}, textIssued{}, otpUsed{};
  static int demoPassword(Text value) {
    if (value.empty()) return 0;
    if (value == "SIM-PASS-1") return 1;
    if (value == "SIM-PASS-2") return 2;
    return -1;
  }
  template<class T> static Error loginIdentity(const T& r) {
    if (readField(r.BrokerID) != broker || readField(r.UserID) != account) return Error::WrongAccount;
    if constexpr (requires { r.TradingDay; })
      if (!matches(readField(r.TradingDay), day)) return Error::InvalidOrder;
    return Error::Ok;
  }
  template<class T> int changePassword(T* input, int id, int& current, auto callback) {
    if (!input) return -1;
    T clean{};
    Error identity = Error::Ok;
    if constexpr (requires { clean.AccountID; }) {
      if (readField(input->BrokerID) != broker || readField(input->AccountID) != account ||
          !matches(readField(input->CurrencyID), currency)) identity = Error::WrongAccount;
      put(clean.AccountID, account);
      put(clean.CurrencyID, currency);
    } else {
      identity = loginIdentity(*input);
      put(clean.UserID, account);
    }
    put(clean.BrokerID, broker);
    const int before = demoPassword(readField(input->OldPassword));
    const int after = demoPassword(readField(input->NewPassword));
    return enqueue([this, clean, id, identity, before, after, &current, callback]() mutable {
      auto e = logged ? identity : Error::NotLoggedIn;
      if (e == Error::Ok && current != before) e = Error::WrongAccount;
      if (e == Error::Ok && (after <= 0 || after == before)) e = Error::InvalidOrder;
      if (e == Error::Ok) current = after;
      respondOne(clean, e, true, callback, id);
    });
  }
  // CUSTOM_REQUEST(UserPasswordUpdate)
  int ReqUserPasswordUpdate(CThostFtdcUserPasswordUpdateField* r, int id) override {
    return changePassword(r, id, userPassword, &CThostFtdcTraderSpi::OnRspUserPasswordUpdate);
  }
  // CUSTOM_REQUEST(TradingAccountPasswordUpdate)
  int ReqTradingAccountPasswordUpdate(CThostFtdcTradingAccountPasswordUpdateField* r, int id) override {
    return changePassword(r, id, fundPassword, &CThostFtdcTraderSpi::OnRspTradingAccountPasswordUpdate);
  }
  REQUEST(UserAuthMethod, ReqUserAuthMethod)
  REQUEST(GenUserCaptcha, ReqGenUserCaptcha)
  REQUEST(GenUserText, ReqGenUserText)
  void handle(CThostFtdcReqUserAuthMethodField& r, int id) {
    CThostFtdcRspUserAuthMethodField row{};
    row.UsableAuthMethod = 1 | 2 | 4; // image, OTP, text
    respondOne(row, loginIdentity(r), true, &CThostFtdcTraderSpi::OnRspUserAuthMethod, id);
  }
  void handle(CThostFtdcReqGenUserCaptchaField& r, int id) {
    CThostFtdcRspGenUserCaptchaField row{};
    put(row.BrokerID, broker);
    put(row.UserID, account);
    // A small valid monochrome BMP lets a client run its normal image decoder.
    constexpr unsigned char header[62] = {'B','M',106,0,0,0,0,0,0,0,62,0,0,0,
      40,0,0,0,32,0,0,0,11,0,0,0,1,0,1,0,0,0,0,0,44,0,0,0,
      0,0,0,0,0,0,0,0,2,0,0,0,0,0,0,0,0,0,0,0,255,255,255,0};
    constexpr unsigned char glyphs[7][4] = {
      {14,2,14,14},{17,6,16,17},{1,10,16,17},{2,18,30,14},
      {4,31,17,17},{8,2,17,17},{31,2,14,14}};
    row.CaptchaInfoLen = 106;
    std::memcpy(row.CaptchaInfo, header, sizeof header);
    std::memset(row.CaptchaInfo + 62, 255, 44);
    for (int y=0; y<7; ++y) for (int x=0; x<4; ++x)
      row.CaptchaInfo[62 + (8-y)*4 + x] = char(~(glyphs[y][x] << 1));
    auto e = loginIdentity(r);
    if (e == Error::Ok) captchaIssued = true;
    respondOne(row, e, true, &CThostFtdcTraderSpi::OnRspGenUserCaptcha, id);
  }
  void handle(CThostFtdcReqGenUserTextField& r, int id) {
    CThostFtdcRspGenUserTextField row{};
    auto e = loginIdentity(r);
    if (e == Error::Ok) {
      if (textSequence == 999999) textSequence = 0;
      row.UserTextSeq = ++textSequence;
      textIssued = true;
    }
    respondOne(row, e, true, &CThostFtdcTraderSpi::OnRspGenUserText, id);
  }
#ifdef GTRADER_CTP_SMS
  // CUSTOM_REQUEST(GenSMSCode)
  int ReqGenSMSCode(CThostFtdcReqGenSMSCodeField* r, int id) override {
    if (!r) return -1;
    return enqueue([this, id, e=loginIdentity(*r)] {
      CThostFtdcRspGenSMSCodeField row{};
      put(row.BrokerID, broker);
      put(row.UserID, account);
      put(row.GenTime, confirmationTime);
      if (e == Error::Ok) textIssued = true;
      respondOne(row, e, true, &CThostFtdcTraderSpi::OnRspGenSMSCode, id);
    });
  }
#endif
  enum class Factor { None, Image, TextCode, OTP };
  template<class T> int submitLogin(T* r, int id) {
    if (!r) return -1;
    auto factor = Factor::None;
    bool correct = true;
    if constexpr (requires { r->Captcha; }) {
      factor = Factor::Image;
      correct = readField(r->Captcha) == "2468";
    } else if constexpr (requires { r->Text; }) {
      factor = Factor::TextCode;
      correct = readField(r->Text) == "135790";
    } else if constexpr (requires { r->OTPPassword; }) {
      factor = Factor::OTP;
      correct = readField(r->OTPPassword) == "864200";
    } else {
      if (r->OneTimePassword[0]) {
        factor = Factor::OTP;
        correct = readField(r->OneTimePassword) == "864200";
      }
      if constexpr (requires { r->SMSCode; }) {
        if (r->SMSCode[0]) {
          correct = factor == Factor::None && readField(r->SMSCode) == "135790";
          factor = Factor::TextCode;
        }
      }
    }
    const int password = demoPassword(readField(r->Password));
    return enqueue([this, id, password, factor, correct, e=loginIdentity(*r)]() mutable {
      if (e == Error::Ok && password != userPassword) e = Error::WrongAccount;
      if (e == Error::Ok) {
        bool issued = true;
        if (factor == Factor::Image) { issued = captchaIssued; captchaIssued = false; }
        if (factor == Factor::TextCode) { issued = textIssued; textIssued = false; }
        if (factor == Factor::OTP) { issued = !otpUsed; otpUsed = true; }
        if (!issued || !correct) e = Error::WrongAccount;
      }
      login(id, e);
    });
  }
  // CUSTOM_REQUEST(UserLogin)
  int ReqUserLogin(CThostFtdcReqUserLoginField* r, int id) override {
    if (remote.endpoint.port) return remote.request(r, id);
    if (!front) return submitLogin(r, id);
    if (!r) return -1;
    CThostFtdcReqUserLoginField identity{};
    if (readField(r->BrokerID).size() == sizeof r->BrokerID ||
        readField(r->UserID).size() == sizeof r->UserID) return -1;
    put(identity.BrokerID, readField(r->BrokerID));
    put(identity.UserID, readField(r->UserID));
    return enqueue([this, identity, id] {
      CThostFtdcRspUserLoginField out{};
      const bool ok = !logged && front->login(identity.BrokerID,identity.UserID,out)
                      && readField(out.TradingDay).size() == 8;
      if (ok) {
        put(uatDay,readField(out.TradingDay));
        logged = true;
      }
      auto e = info(ok ? Error::Ok : Error::WrongAccount);
      spi->OnRspUserLogin(ok ? &out : nullptr,&e,id,true);
    }, false, true);
  }
  // CUSTOM_REQUEST(UserLoginWithCaptcha)
  int ReqUserLoginWithCaptcha(CThostFtdcReqUserLoginWithCaptchaField* r, int id) override {
    return submitLogin(r, id);
  }
  // CUSTOM_REQUEST(UserLoginWithText)
  int ReqUserLoginWithText(CThostFtdcReqUserLoginWithTextField* r, int id) override {
    return submitLogin(r, id);
  }
  // CUSTOM_REQUEST(UserLoginWithOTP)
  int ReqUserLoginWithOTP(CThostFtdcReqUserLoginWithOTPField* r, int id) override {
    return submitLogin(r, id);
  }
