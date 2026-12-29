  // Single synthetic bank binding. A replay instance never accepts these requests.
  REQUEST(QryTransferBank, QryTransferBank)
  REQUEST(QryContractBank, QryContractBank)
  REQUEST(QryAccountregister, QryAccountregister)
  REQUEST(QryTransferSerial, QryTransferSerial)
  REQUEST(QrySecAgentACIDMap, QrySecAgentACIDMap)
  REQUEST(QrySecAgentCheckMode, QrySecAgentCheckMode)
  REQUEST(QrySecAgentTradeInfo, QrySecAgentTradeInfo)

  static constexpr Text bankId = "SIM", branchId = "0001", bankAccount = "SIM-10";
  static constexpr Text agentId = "AGENT10";
  static constexpr std::int64_t initialBankCents = 50000000;
  static constexpr std::int64_t transferLimitCents = 100000000;
  std::deque<CThostFtdcTransferSerialField> bankHistory;

  std::int64_t bankBalance() const { return initialBankCents - depositCents + withdrawCents; }
  template<class T> Error bankOwner(const T& r) const {
    if (!logged) return Error::NotLoggedIn;
    if (readField(r.BrokerID) != broker || readField(r.AccountID) != account)
      return Error::WrongAccount;
    if (!matches(readField(r.CurrencyID), currency)) return Error::Unavailable;
    return Error::Ok;
  }
  template<class T> void bankDirectory(T& r, auto row, auto callback, int id) {
    auto e = sessionStatus();
    if constexpr (requires { r.BrokerID; }) {
      if (e == Error::Ok && readField(r.BrokerID) != broker) e = Error::WrongAccount;
      put(row.BrokerID, broker);
    } else row.IsActive = 1;
    put(row.BankID, bankId);
    put(row.BankBrchID, branchId);
    put(row.BankName, "Offline Test Bank");
    respondOne(row, e, matches(readField(r.BankID), bankId) && matches(readField(r.BankBrchID), branchId),
               callback, id);
  }
  void handle(CThostFtdcQryTransferBankField& r, int id) {
    bankDirectory(r, CThostFtdcTransferBankField{}, &CThostFtdcTraderSpi::OnRspQryTransferBank, id);
  }
  void handle(CThostFtdcQryContractBankField& r, int id) {
    bankDirectory(r, CThostFtdcContractBankField{}, &CThostFtdcTraderSpi::OnRspQryContractBank, id);
  }
  static void bankIdentity(auto& row) {
    put(row.BankID, bankId);
    put(row.BankBranchID, branchId);
    put(row.BankAccount, bankAccount);
    put(row.BrokerID, broker);
    put(row.AccountID, account);
    put(row.CurrencyID, currency);
    row.BankAccType = THOST_FTDC_BAT_SavingCard;
  }
  void handle(CThostFtdcQryAccountregisterField& r, int id) {
    CThostFtdcAccountregisterField row{};
    bankIdentity(row);
    put(row.TradeDay, day);
    put(row.RegDate, day);
    row.OpenOrDestroy = THOST_FTDC_OOD_Open;
    row.CustType = THOST_FTDC_CUSTT_Person;
    respondOne(row, bankOwner(r), matches(readField(r.BankID), bankId) &&
               matches(readField(r.BankBranchID), branchId), &CThostFtdcTraderSpi::OnRspQryAccountregister, id);
  }
  void handle(CThostFtdcQryTransferSerialField& r, int id) {
    query(bankHistory, [&](const auto& row) { return matches(readField(r.BankID), readField(row.BankID)); },
          &CThostFtdcTraderSpi::OnRspQryTransferSerial, bankOwner(r), id);
  }

  // Only numeric correlation keys and validated cents cross the queue. Never
  // capture or echo the original bank request, even when returning an error.
  struct BankIntent {
    Error status{Error::Ok};
    int request{}, tid{}, serial{}, fundCode{};
    std::int64_t cents{};
  };
  static BankIntent bankIntent(const auto& r, int id, Text code) {
    BankIntent value;
    value.fundCode = demoPassword(readField(r.Password));
    value.request = r.RequestID ? r.RequestID : id;
    value.tid = r.TID;
    value.serial = r.FutureSerial ? r.FutureSerial : (r.TID ? r.TID : value.request);
    if (readField(r.BrokerID) != broker || readField(r.AccountID) != account ||
        !matches(readField(r.UserID), account) || readField(r.BankID) != bankId ||
        !matches(readField(r.BankBranchID), branchId) || !matches(readField(r.BankAccount), bankAccount) ||
        !matches(readField(r.BankSecuAcc), account) || (r.SessionID && r.SessionID != 1))
      value.status = Error::WrongAccount;
    else if (readField(r.CurrencyID) != currency || !matches(readField(r.TradeCode), code) ||
             !matches(readField(r.TradingDay), day) || !matches(readField(r.TradeDate), day) ||
             r.FutureSerial < 0 || r.TID < 0 || r.RequestID < 0 ||
             (r.LastFragment && r.LastFragment != THOST_FTDC_LF_Yes))
      value.status = Error::Unavailable;
    return value;
  }
  static void bankReceipt(auto& row, const BankIntent& intent, Text code, int plate) {
    bankIdentity(row);
    put(row.TradeCode, code);
    put(row.TradingDay, day);
    put(row.TradeDate, day);
    put(row.TradeTime, confirmationTime);
    row.SessionID = 1;
    row.PlateSerial = plate;
    row.FutureSerial = intent.serial;
    if (plate) put(row.BankSerial, std::to_string(plate));
    if constexpr (requires { row.RequestID; }) {
      put(row.UserID, account);
      row.RequestID = intent.request;
      row.TID = intent.tid;
      row.LastFragment = THOST_FTDC_LF_Yes;
    }
    if constexpr (requires { row.TradeAmount; }) row.TradeAmount = double(intent.cents) / 100;
  }
  int submitTransfer(const CThostFtdcReqTransferField* r, int id, bool deposit) {
    if (!r) return -1;
    const Text code = deposit ? "202001" : "202002";
    auto intent = bankIntent(*r, id, code);
    if (intent.status == Error::Ok) {
      if (!std::isfinite(r->TradeAmount) || r->TradeAmount <= 0 ||
          r->TradeAmount > double(transferLimitCents) / 100 || intent.serial <= 0)
        intent.status = Error::RiskLimit;
      else {
        intent.cents = std::llround(r->TradeAmount * 100);
        if (intent.cents <= 0 || double(intent.cents) / 100 != r->TradeAmount)
          intent.status = Error::Unavailable;
      }
    }
    return enqueue([this, intent, id, deposit, code] {
      auto e = logged ? intent.status : Error::NotLoggedIn;
      if (e == Error::Ok && intent.fundCode != fundPassword) e = Error::WrongAccount;
      if (e == Error::Ok) {
        for (const auto& row : bankHistory)
          if (row.FutureSerial == intent.serial) e = Error::DuplicateRef;
      }
      if (e == Error::Ok && bankHistory.size() >= 256) e = Error::Capacity;
      if (e == Error::Ok) {
        const auto available = accountSnapshot().Available;
        if (deposit ? intent.cents > bankBalance() :
            !std::isfinite(available) || available <= 0 || intent.cents > std::llround(available * 100))
          e = Error::RiskLimit;
      }
      CThostFtdcReqTransferField response{};
      CThostFtdcRspTransferField notification{};
      if (e == Error::Ok) {
        const int plate = int(bankHistory.size()) + 1;
        CThostFtdcTransferSerialField serial{};
        bankReceipt(serial, intent, code, plate);
        put(serial.InvestorID, account);
        serial.AvailabilityFlag = THOST_FTDC_AVAF_Valid;
        bankReceipt(response, intent, code, plate);
        bankReceipt(notification, intent, code, plate);
        response.TransferStatus = notification.TransferStatus = THOST_FTDC_TRFS_Normal;
        // Commit before any callback, including a callback that unregisters.
        bankHistory.push_back(serial);
        (deposit ? depositCents : withdrawCents) += intent.cents;
      }
      auto err = info(e);
      auto* receiver = spi;
      auto* value = e == Error::Ok ? &response : nullptr;
      if (deposit) receiver->OnRspFromBankToFutureByFuture(value, &err, id, true);
      else receiver->OnRspFromFutureToBankByFuture(value, &err, id, true);
      if (e != Error::Ok || !privateStream || spi != receiver) return;
      if (deposit) receiver->OnRtnFromBankToFutureByFuture(&notification);
      else receiver->OnRtnFromFutureToBankByFuture(&notification);
      if (spi == receiver) notifySequence();
      if (spi == receiver) publishBalances();
    });
  }
  // CUSTOM_REQUEST(FromBankToFutureByFuture)
  int ReqFromBankToFutureByFuture(CThostFtdcReqTransferField* r, int id) override {
    return submitTransfer(r, id, true);
  }
  // CUSTOM_REQUEST(FromFutureToBankByFuture)
  int ReqFromFutureToBankByFuture(CThostFtdcReqTransferField* r, int id) override {
    return submitTransfer(r, id, false);
  }
  // CUSTOM_REQUEST(QueryBankAccountMoneyByFuture)
  int ReqQueryBankAccountMoneyByFuture(CThostFtdcReqQueryAccountField* r, int id) override {
    if (!r) return -1;
    return enqueue([this, intent = bankIntent(*r, id, "204002"), id] {
      auto e = logged ? intent.status : Error::NotLoggedIn;
      if (e == Error::Ok && intent.fundCode != fundPassword) e = Error::WrongAccount;
      // The balance is carried by the private notification, never a dummy success.
      if (e == Error::Ok && !privateStream) e = Error::Unavailable;
      auto err = info(e);
      CThostFtdcReqQueryAccountField response{};
      if (e == Error::Ok) bankReceipt(response, intent, "204002", 0);
      auto* receiver = spi;
      receiver->OnRspQueryBankAccountMoneyByFuture(e == Error::Ok ? &response : nullptr, &err, id, true);
      if (e != Error::Ok || spi != receiver) return;
      CThostFtdcNotifyQueryAccountField row{};
      bankReceipt(row, intent, "204002", 0);
      row.BankUseAmount = row.BankFetchAmount = double(bankBalance()) / 100;
      receiver->OnRtnQueryBankBalanceByFuture(&row);
      if (spi == receiver) notifySequence();
    });
  }

  void handle(CThostFtdcQrySecAgentACIDMapField& r, int id) {
    auto e = sessionStatus();
    if (e == Error::Ok && (readField(r.BrokerID) != broker || !matches(readField(r.UserID), account) ||
                            !matches(readField(r.AccountID), account))) e = Error::WrongAccount;
    if (e == Error::Ok && !matches(readField(r.CurrencyID), currency)) e = Error::Unavailable;
    CThostFtdcSecAgentACIDMapField row{};
    put(row.BrokerID, broker);
    put(row.UserID, account);
    put(row.AccountID, account);
    put(row.CurrencyID, currency);
    put(row.BrokerSecAgentID, agentId);
    respondOne(row, e, true, &CThostFtdcTraderSpi::OnRspQrySecAgentACIDMap, id);
  }
  // CUSTOM_REQUEST(QrySecAgentTradingAccount)
  int ReqQrySecAgentTradingAccount(CThostFtdcQryTradingAccountField* r, int id) override {
    if (!r) return -1;
    return enqueue([this, value = *r, id] {
      auto e = scope(value);
      if (e == Error::Ok && value.BizType && value.BizType != THOST_FTDC_BZTP_Future) e = Error::Unavailable;
      respondOne(accountSnapshot(), e, true, &CThostFtdcTraderSpi::OnRspQrySecAgentTradingAccount, id);
    });
  }
  void handle(CThostFtdcQrySecAgentCheckModeField& r, int id) {
    CThostFtdcSecAgentCheckModeField row{};
    put(row.InvestorID, account);
    put(row.BrokerID, broker);
    put(row.CurrencyID, currency);
    put(row.BrokerSecAgentID, agentId);
    row.CheckSelfAccount = 1;
    respondOne(row, scope(r), true, &CThostFtdcTraderSpi::OnRspQrySecAgentCheckMode, id);
  }
  void handle(CThostFtdcQrySecAgentTradeInfoField& r, int id) {
    auto e = sessionStatus();
    if (e == Error::Ok && (readField(r.BrokerID) != broker || !matches(readField(r.BrokerSecAgentID), agentId)))
      e = Error::WrongAccount;
    CThostFtdcSecAgentTradeInfoField row{};
    put(row.InvestorID, account);
    put(row.BrokerID, broker);
    put(row.BrokerSecAgentID, agentId);
    respondOne(row, e, true, &CThostFtdcTraderSpi::OnRspQrySecAgentTradeInfo, id);
  }
