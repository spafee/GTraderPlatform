  template<class T> static bool contractMatches(const T& r) {
    return matches(readField(r.InstrumentID), instrument) && matches(readField(r.ExchangeID), exchange);
  }
  template<class T> static void identify(T& row) {
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.ExchangeID, exchange);
    put(row.InstrumentID, instrument);
  }
  template<class T, class Callback>
  void respondOne(T row, Error e, bool found, Callback callback, int id) {
    auto err = info(e);
    (spi->*callback)(found && !err.ErrorID ? &row : nullptr, &err, id, true);
  }
  Error sessionStatus() const { return logged ? Error::Ok : Error::NotLoggedIn; }
  void publishContract() {
    if (!publicStream || !spi) return;
    CThostFtdcInstrumentStatusField row{};
    put(row.ExchangeID, exchange);
    put(row.InstrumentID, instrument);
    put(row.ExchangeInstID, instrument);
    put(row.EnterTime, confirmationTime);
    row.InstrumentStatus = THOST_FTDC_IS_Continous;
    row.EnterReason = THOST_FTDC_IER_Automatic;
    row.TradingSegmentSN = 1;
    spi->OnRtnInstrumentStatus(&row);
  }
  static void productTerms(auto& row) {
    put(row.ExchangeID, exchange);
    put(row.ProductID, "TEST");
    row.ProductClass = THOST_FTDC_PC_Futures;
    row.PositionType = THOST_FTDC_PT_Gross;
    row.PositionDateType = THOST_FTDC_PDT_UseHistory;
    row.PriceTick = row.VolumeMultiple = row.MinLimitOrderVolume = 1;
    row.MaxLimitOrderVolume = maxOrderLots;
  }
  void handle(CThostFtdcQryExchangeField& r, int id) {
    CThostFtdcExchangeField row{};
    put(row.ExchangeID, exchange);
    put(row.ExchangeName, "Offline Exchange");
    row.ExchangeProperty = THOST_FTDC_EXP_Normal;
    respondOne(row, sessionStatus(), matches(readField(r.ExchangeID), exchange),
               &CThostFtdcTraderSpi::OnRspQryExchange, id);
  }
  void handle(CThostFtdcQryProductField& r, int id) {
    CThostFtdcProductField row{};
    productTerms(row);
    put(row.ProductName, "Offline Futures");
    put(row.ExchangeProductID, "TEST");
    put(row.TradeCurrencyID, currency);
    respondOne(row, sessionStatus(), matches(readField(r.ProductID), "TEST") &&
               matches(readField(r.ExchangeID), exchange) && (!r.ProductClass || r.ProductClass == row.ProductClass),
               &CThostFtdcTraderSpi::OnRspQryProduct, id);
  }
  static CThostFtdcInstrumentField contractRow() {
    CThostFtdcInstrumentField row{};
    unavailable(row);
    productTerms(row);
    put(row.InstrumentID, instrument);
    put(row.ExchangeInstID, instrument);
    put(row.InstrumentName, "Offline TEST99");
    row.IsTrading = 1;
    row.InstLifePhase = THOST_FTDC_IP_Started;
    row.LongMarginRatio = row.ShortMarginRatio = 0; // fixed per lot
    return row;
  }
  static bool matchesInstrument(const auto& r) {
    return contractMatches(r) && matches(readField(r.ProductID), "TEST") &&
           matches(readField(r.ExchangeInstID), instrument);
  }
  void handle(CThostFtdcQryInstrumentField& r, int id) {
    respondOne(contractRow(), sessionStatus(), matchesInstrument(r),
               &CThostFtdcTraderSpi::OnRspQryInstrument, id);
  }
  void handle(CThostFtdcQryClassifiedInstrumentField& r, int id) {
    const bool found = matchesInstrument(r) &&
        (!r.ClassType || r.ClassType == THOST_FTDC_INS_ALL || r.ClassType == THOST_FTDC_INS_FUTURE) &&
        (!r.TradingType || r.TradingType == THOST_FTDC_TD_ALL || r.TradingType == THOST_FTDC_TD_TRADE);
    respondOne(contractRow(), sessionStatus(), found,
               &CThostFtdcTraderSpi::OnRspQryClassifiedInstrument, id);
  }
  void handle(CThostFtdcQryInvestorField& r, int id) {
    CThostFtdcInvestorField row{};
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.InvestorName, "Offline Investor");
    row.IsActive = 1;
    respondOne(row, scope(r), true, &CThostFtdcTraderSpi::OnRspQryInvestor, id);
  }
  void handle(CThostFtdcQryTradingCodeField& r, int id) {
    CThostFtdcTradingCodeField row{};
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.ClientID, account);
    put(row.ExchangeID, exchange);
    row.IsActive = 1;
    row.ClientIDType = THOST_FTDC_CIDT_Speculation;
    row.BizType = THOST_FTDC_BZTP_Future;
    respondOne(row, scope(r), matches(readField(r.ExchangeID), exchange) &&
               matches(readField(r.ClientID), account) && (!r.ClientIDType || r.ClientIDType == row.ClientIDType),
               &CThostFtdcTraderSpi::OnRspQryTradingCode, id);
  }
  void handle(CThostFtdcQrySettlementInfoConfirmField& r, int id) {
    respondOne(confirmation, scope(r), confirmation.ConfirmDate[0],
               &CThostFtdcTraderSpi::OnRspQrySettlementInfoConfirm, id);
  }
#ifdef GTRADER_CTP_USER_SESSION
  void handle(CThostFtdcQryUserSessionField& r, int id) {
    CThostFtdcUserSessionField row{};
    put(row.BrokerID, broker);
    put(row.UserID, account);
    put(row.LoginDate, day);
    put(row.LoginTime, confirmationTime);
    row.FrontID = row.SessionID = 1;
    respondOne(row, sessionStatus(), matches(readField(r.BrokerID), broker) &&
               matches(readField(r.UserID), account) && (!r.FrontID || r.FrontID == 1) &&
               (!r.SessionID || r.SessionID == 1), &CThostFtdcTraderSpi::OnRspQryUserSession, id);
  }
#endif
