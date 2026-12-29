  REQUEST(QryNotice, QryNotice)
  REQUEST(QryTradingNotice, QryTradingNotice)

  // The same synthetic records are returned on every login to this session.
  static constexpr Text systemMessage = "GTrader offline simulation. No live exchange connection.";
  template<class T> static T tradingMessage() {
    T row{};
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.SendTime, confirmationTime);
    put(row.FieldContent, "GTrader offline simulation. Orders remain in the simulator.");
    row.SequenceSeries = 1;
    row.SequenceNo = 1;
    return row;
  }
  void emitNotices() {
    auto* receiver = spi;
    if (!receiver || !logged) return;
    if (publicStream) {
      CThostFtdcBulletinField row{};
      put(row.ExchangeID, exchange);
      put(row.TradingDay, day);
      put(row.SendTime, confirmationTime);
      put(row.ComeFrom, "GTrader offline");
      put(row.Abstract, "GTrader offline simulation");
      put(row.Content, systemMessage);
      row.BulletinID = row.SequenceNo = 1;
      receiver->OnRtnBulletin(&row);
    }
    if (privateStream && spi == receiver) {
      auto row = tradingMessage<CThostFtdcTradingNoticeInfoField>();
      receiver->OnRtnTradingNotice(&row);
      if (spi == receiver) notifySequence();
    }
  }
  void handle(CThostFtdcQryNoticeField& r, int id) {
    auto e = sessionStatus();
    if (e == Error::Ok && readField(r.BrokerID) != broker) e = Error::WrongAccount;
    CThostFtdcNoticeField row{};
    put(row.BrokerID, broker);
    put(row.Content, systemMessage);
    put(row.SequenceLabel, "1");
    respondOne(row, e, true, &CThostFtdcTraderSpi::OnRspQryNotice, id);
  }
  void handle(CThostFtdcQryTradingNoticeField& r, int id) {
    auto row = tradingMessage<CThostFtdcTradingNoticeField>();
    row.InvestorRange = THOST_FTDC_IR_Single;
    put(row.UserID, account);
    respondOne(row, scope(r), true, &CThostFtdcTraderSpi::OnRspQryTradingNotice, id);
  }
