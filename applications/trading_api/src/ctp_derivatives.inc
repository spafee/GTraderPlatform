  // Session-local instructions. No route, funds, fills or futures positions
  // are created by this book. References survive cancellation and re-login.
  REQUEST(ExecOrderInsert, InputExecOrder)
  REQUEST(ExecOrderAction, InputExecOrderAction)
  REQUEST(QryExecOrder, QryExecOrder)
  REQUEST(ForQuoteInsert, InputForQuote)
  REQUEST(QryForQuote, QryForQuote)
  REQUEST(QuoteInsert, InputQuote)
  REQUEST(QuoteAction, InputQuoteAction)
  REQUEST(QryQuote, QryQuote)
  REQUEST(OptionSelfCloseInsert, InputOptionSelfClose)
  REQUEST(OptionSelfCloseAction, InputOptionSelfCloseAction)
  REQUEST(QryOptionSelfClose, QryOptionSelfClose)
  REQUEST(CombActionInsert, InputCombAction)
  REQUEST(QryCombAction, QryCombAction)
  REQUEST(OffsetSetting, InputOffsetSetting)
  REQUEST(QryOffsetSetting, QryOffsetSetting)
  // CUSTOM_REQUEST(CancelOffsetSetting)
  int ReqCancelOffsetSetting(CThostFtdcInputOffsetSettingField* r, int id) override {
    // SDK uses the same input type for both operations.
    if (!r) return -1;
    return enqueue([this, value = *r, id]() mutable { cancelOffset(value, id); });
  }
#ifdef GTRADER_CTP_SPD
  REQUEST(SpdApply, InputSpdApply)
  REQUEST(SpdApplyAction, InputSpdApplyAction)
  REQUEST(QrySpdApply, QrySpdApply)
  REQUEST(HedgeCfm, InputHedgeCfm)
  REQUEST(HedgeCfmAction, InputHedgeCfmAction)
  REQUEST(QryHedgeCfm, QryHedgeCfm)
  std::deque<CThostFtdcSpdApplyField> spreads;
  std::deque<CThostFtdcHedgeCfmField> hedgeApplications;
#endif
  std::deque<CThostFtdcExecOrderField> exercises;
  std::deque<CThostFtdcForQuoteField> inquiries;
  std::deque<CThostFtdcQuoteField> quotes;
  std::deque<CThostFtdcOptionSelfCloseField> selfCloses;
  std::deque<CThostFtdcCombActionField> combinations;
  std::deque<CThostFtdcOffsetSettingField> offsets;
  static constexpr Text optionContract = "TEST99-C-100", spreadContract = "TEST-SPD";
  int specialSequence{};
  int specialLots{};
  int combinedLots(bool sell) const {
    int sum{};
    for (const auto& row : combinations)
      if ((row.Direction == THOST_FTDC_D_Sell) == sell)
        sum += row.CombDirection == THOST_FTDC_CMDR_Comb ? row.Volume : -row.Volume;
    return sum;
  }
  int combinedLots() const { return combinedLots(false) + combinedLots(true); }

  template<class T> static Text specialRef(const T& r) {
    if constexpr (requires { r.ExecOrderRef; }) return readField(r.ExecOrderRef);
    else if constexpr (requires { r.QuoteRef; }) return readField(r.QuoteRef);
    else if constexpr (requires { r.ForQuoteRef; }) return readField(r.ForQuoteRef);
    else if constexpr (requires { r.OptionSelfCloseRef; }) return readField(r.OptionSelfCloseRef);
    else if constexpr (requires { r.CombActionRef; }) return readField(r.CombActionRef);
    else if constexpr (requires { r.OrderRef; }) return readField(r.OrderRef);
    else return {};
  }
  template<class T> static Text specialSys(const T& r) {
    if constexpr (requires { r.ExecOrderSysID; }) return readField(r.ExecOrderSysID);
    else if constexpr (requires { r.QuoteSysID; }) return readField(r.QuoteSysID);
    else if constexpr (requires { r.OptionSelfCloseSysID; }) return readField(r.OptionSelfCloseSysID);
    else if constexpr (requires { r.OrderSysID; }) return readField(r.OrderSysID);
    else return {};
  }
  Error specialOwner(const auto& r) const {
    const auto e = scope(r);
    if (e != Error::Ok) return e;
    if (!matches(readField(r.UserID), account)) return Error::WrongAccount;
    if constexpr (requires { r.ClientID; })
      if (!matches(readField(r.ClientID), account)) return Error::WrongAccount;
    if (!matches(readField(r.ExchangeID), exchange)) return Error::InvalidOrder;
    return Error::Ok;
  }
  static bool specialSide(char side) {
    return side == THOST_FTDC_D_Buy || side == THOST_FTDC_D_Sell;
  }
  static bool specialPrice(double price) {
    return std::isfinite(price) && price >= 1 && price <= 1e9 && std::trunc(price) == price;
  }
  template<class T, class Row>
  Error admitSpecial(const T& r, const std::deque<Row>& rows, Text symbol, int qty) const {
    const auto e = specialOwner(r);
    if (e != Error::Ok) return e;
    if constexpr (requires { r.InstrumentID; })
      if (readField(r.InstrumentID) != symbol) return Error::InvalidOrder;
    if constexpr (requires { r.FrontID; })
      if ((r.FrontID || r.SessionID) && (r.FrontID != 1 || r.SessionID != 1)) return Error::InvalidOrder;
    if constexpr (requires { r.OffsetType; }) {
      if (r.RequestID <= 0) return Error::InvalidOrder;
      for (const auto& row : rows)
        if (row.RequestID == r.RequestID) return Error::DuplicateRef;
    } else {
      const auto key = number(specialRef(r));
      if (!key) return Error::InvalidOrder;
      for (const auto& row : rows)
        if (number(specialRef(row)) == key) return Error::DuplicateRef;
    }
    if (rows.size() >= 128) return Error::Capacity;
    if (qty < 1 || qty > maxOrderLots || qty > 512 - specialLots) return Error::RiskLimit;
    return Error::Ok;
  }
  template<class T, class Callback>
  bool rejectSpecial(T& r, Error e, int id, Callback callback) {
    if (e == Error::Ok) return false;
    auto err = info(e);
    (spi->*callback)(&r, &err, id, true);
    return true;
  }
  template<class Row, class T>
  Row& appendSpecial(std::deque<Row>& rows, const T& r, Text symbol, int qty) {
    auto& row = rows.emplace_back();
    specialLots += qty;
    ++specialSequence;
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.UserID, account);
    put(row.ExchangeID, exchange);
    put(row.ExchangeInstID, symbol);
    if constexpr (requires { row.InsertDate; }) put(row.InsertDate, day);
    if constexpr (requires { row.InsertTime; }) put(row.InsertTime, confirmationTime);
    row.FrontID = row.SessionID = 1;
    if constexpr (requires { row.TradingDay; }) put(row.TradingDay, day);
    if constexpr (requires { row.InstrumentID; }) put(row.InstrumentID, symbol);
    if constexpr (requires { row.InvestUnitID; }) put(row.InvestUnitID, "UNIT1");
    if constexpr (requires { row.AccountID; }) {
      put(row.AccountID, account);
      put(row.CurrencyID, currency);
    }
    if constexpr (requires { row.BusinessUnit; }) put(row.BusinessUnit, readField(r.BusinessUnit));
    if constexpr (requires { row.ClientID; }) put(row.ClientID, account);
    if constexpr (requires { row.RequestID; }) row.RequestID = r.RequestID;
    if constexpr (requires { row.Volume; }) row.Volume = r.Volume;
    if constexpr (requires { row.Direction; }) row.Direction = r.Direction;
    if constexpr (requires { row.HedgeFlag; }) row.HedgeFlag = r.HedgeFlag;
    if constexpr (requires { row.OrderSubmitStatus; }) row.OrderSubmitStatus = THOST_FTDC_OSS_Accepted;
    if constexpr (requires { row.SequenceNo; }) row.SequenceNo = specialSequence;
    if constexpr (requires { row.ExecResult; }) row.ExecResult = THOST_FTDC_OER_NoExec;
#ifdef GTRADER_CTP_SPD
    if constexpr (requires { row.ApplyStatus; }) {
      row.ApplyStatus = THOST_FTDC_AS2_Suspended;
      put(row.OrderRef, specialRef(r));
      put(row.OrderSysID, std::to_string(specialSequence));
    }
#endif
    return row;
  }
  template<class T, class Row, class Response, class Event>
  void reportSpecial(T& input, int id, Row row, Response response, Event event) {
    auto ok = info(Error::Ok);
    auto* receiver = spi;
    (receiver->*response)(&input, &ok, id, true);
    if (spi == receiver && privateStream) {
      (receiver->*event)(&row);
      if (spi == receiver) notifySequence();
    }
  }
  template<class T, class Row, class Response, class Event>
  void cancelSpecial(T& r, int id, std::deque<Row>& rows, Response response, Event event) {
    auto e = specialOwner(r);
    const Text ref = specialRef(r), sys = specialSys(r);
    if constexpr (requires { r.ActionFlag; })
      if (e == Error::Ok && r.ActionFlag != THOST_FTDC_AF_Delete) e = Error::InvalidOrder;
    if (e == Error::Ok && ((sys.empty() && ref.empty()) ||
        (!sys.empty() && readField(r.ExchangeID) != exchange) ||
        ((sys.empty() || r.FrontID || r.SessionID) && (r.FrontID != 1 || r.SessionID != 1))))
      e = Error::InvalidOrder;
    if (rejectSpecial(r, e, id, response)) return;
    for (auto& row : rows) {
      if (!matches(ref, specialRef(row)) || !matches(sys, specialSys(row))) continue;
      if constexpr (requires { r.InstrumentID; })
        if (!matches(readField(r.InstrumentID), readField(row.InstrumentID))) break;
      if (row.CancelTime[0]) {
        rejectSpecial(r, Error::NotCancellable, id, response);
        return;
      }
      put(row.CancelTime, confirmationTime);
      if constexpr (requires { row.QuoteStatus; }) row.QuoteStatus = THOST_FTDC_OST_Canceled;
#ifdef GTRADER_CTP_SPD
      else if constexpr (requires { row.ApplyStatus; }) row.ApplyStatus = THOST_FTDC_AS2_Canceled;
#endif
      else row.ExecResult = THOST_FTDC_OER_Canceled;
      reportSpecial(r, id, row, response, event);
      return;
    }
    rejectSpecial(r, Error::UnknownOrder, id, response);
  }

  static bool specialTime(Text value) {
    if (value.empty()) return true;
    if (value.size() != 8 || value[2] != ':' || value[5] != ':') return false;
    for (int i : {0, 1, 3, 4, 6, 7}) if (value[i] < '0' || value[i] > '9') return false;
    return value.substr(0, 2) <= "23" && value[3] < '6' && value[6] < '6';
  }
  template<class T, class Row, class Callback>
  void specialQuery(T& r, int id, const std::deque<Row>& rows, Callback callback) {
    auto e = scope(r);
    Text first, last;
    if constexpr (requires { r.InsertTimeStart; }) {
      first = readField(r.InsertTimeStart);
      last = readField(r.InsertTimeEnd);
      if (e == Error::Ok && (!specialTime(first) || !specialTime(last) ||
          (!last.empty() && first > last))) e = Error::InvalidOrder;
    }
    query(rows, [&](const auto& row) {
      if constexpr (requires { r.ExchangeID; })
        if (!matches(readField(r.ExchangeID), exchange)) return false;
      if constexpr (requires { r.InstrumentID; })
        if (!matches(readField(r.InstrumentID), readField(row.InstrumentID))) return false;
      if constexpr (requires { r.FirstLegInstrumentID; })
        if (!matches(readField(r.FirstLegInstrumentID), readField(row.FirstLegInstrumentID)) ||
            !matches(readField(r.SecondLegInstrumentID), readField(row.SecondLegInstrumentID))) return false;
      if constexpr (requires { r.OffsetType; })
        if (!matches(readField(r.ProductID), readField(row.ProductID)) ||
            (r.OffsetType && r.OffsetType != row.OffsetType)) return false;
      if constexpr (requires { r.InsertTimeStart; }) {
        const Text time = readField(row.InsertTime);
        if (time < first || (!last.empty() && time > last)) return false;
      }
      return matches(specialSys(r), specialSys(row));
    }, callback, e, id);
  }

  void handle(CThostFtdcInputExecOrderField& r, int id) {
    auto e = admitSpecial(r, exercises, optionContract, r.Volume);
    if (e == Error::Ok && (r.HedgeFlag != THOST_FTDC_HF_Speculation ||
        r.OffsetFlag != THOST_FTDC_OF_Close || r.PosiDirection != THOST_FTDC_PD_Long ||
        (r.ActionType != THOST_FTDC_ACTP_Exec && r.ActionType != THOST_FTDC_ACTP_Abandon) ||
        (r.ReservePositionFlag != THOST_FTDC_EOPF_Reserve && r.ReservePositionFlag != THOST_FTDC_EOPF_UnReserve) ||
        (r.CloseFlag != THOST_FTDC_EOCF_AutoClose && r.CloseFlag != THOST_FTDC_EOCF_NotToClose)))
      e = Error::InvalidOrder;
    const auto reply = &CThostFtdcTraderSpi::OnRspExecOrderInsert;
    if (rejectSpecial(r, e, id, reply)) return;
    auto& row = appendSpecial(exercises, r, optionContract, r.Volume);
    put(row.ExecOrderRef, specialRef(r));
    put(row.ExecOrderSysID, std::to_string(specialSequence));
    row.OffsetFlag = r.OffsetFlag;
    row.ActionType = r.ActionType;
    row.PosiDirection = r.PosiDirection;
    row.ReservePositionFlag = r.ReservePositionFlag;
    row.CloseFlag = r.CloseFlag;
    reportSpecial(r, id, row, reply, &CThostFtdcTraderSpi::OnRtnExecOrder);
  }
  void handle(CThostFtdcInputExecOrderActionField& r, int id) {
    cancelSpecial(r, id, exercises, &CThostFtdcTraderSpi::OnRspExecOrderAction, &CThostFtdcTraderSpi::OnRtnExecOrder);
  }
  void handle(CThostFtdcQryExecOrderField& r, int id) {
    specialQuery(r, id, exercises, &CThostFtdcTraderSpi::OnRspQryExecOrder);
  }
  void handle(CThostFtdcInputForQuoteField& r, int id) {
    const auto reply = &CThostFtdcTraderSpi::OnRspForQuoteInsert;
    if (rejectSpecial(r, admitSpecial(r, inquiries, optionContract, 1), id, reply)) return;
    auto& row = appendSpecial(inquiries, r, optionContract, 1);
    put(row.ForQuoteRef, specialRef(r));
    put(row.ForQuoteLocalID, std::to_string(specialSequence));
    row.ForQuoteStatus = THOST_FTDC_FQST_Accepted;
    CThostFtdcForQuoteRspField event{};
    put(event.ForQuoteSysID, readField(row.ForQuoteLocalID));
    put(event.InstrumentID, optionContract);
    put(event.ExchangeID, exchange);
    put(event.TradingDay, day);
    put(event.ActionDay, day);
    put(event.ForQuoteTime, confirmationTime);
    reportSpecial(r, id, event, reply, &CThostFtdcTraderSpi::OnRtnForQuoteRsp);
  }
  void handle(CThostFtdcQryForQuoteField& r, int id) {
    specialQuery(r, id, inquiries, &CThostFtdcTraderSpi::OnRspQryForQuote);
  }
  void handle(CThostFtdcInputQuoteField& r, int id) {
    auto e = admitSpecial(r, quotes, optionContract, r.AskVolume);
    if (e == Error::Ok && (r.BidVolume <= 0 || r.BidVolume > maxOrderLots - r.AskVolume ||
        r.BidVolume > 512 - specialLots - r.AskVolume)) e = Error::RiskLimit;
    if (e == Error::Ok && (!specialPrice(r.AskPrice) || !specialPrice(r.BidPrice) ||
        r.AskPrice <= r.BidPrice || r.AskHedgeFlag != THOST_FTDC_HF_Speculation ||
        r.BidHedgeFlag != THOST_FTDC_HF_Speculation || r.AskOffsetFlag != THOST_FTDC_OF_Open ||
        r.BidOffsetFlag != THOST_FTDC_OF_Open || r.ReplaceSysID[0] ||
        (r.TimeCondition && r.TimeCondition != THOST_FTDC_TC_GFD))) e = Error::InvalidOrder;
    const auto ask = readField(r.AskOrderRef), bid = readField(r.BidOrderRef);
    if (e == Error::Ok && ((!ask.empty() && !number(ask)) || (!bid.empty() && !number(bid)) ||
        (!ask.empty() && number(ask) == number(bid)))) e = Error::InvalidOrder;
    if (e == Error::Ok && r.ForQuoteSysID[0] && std::none_of(inquiries.begin(), inquiries.end(),
        [&](const auto& q) { return readField(q.ForQuoteLocalID) == readField(r.ForQuoteSysID); }))
      e = Error::UnknownOrder;
    const auto reply = &CThostFtdcTraderSpi::OnRspQuoteInsert;
    if (rejectSpecial(r, e, id, reply)) return;
    auto& row = appendSpecial(quotes, r, optionContract, r.AskVolume + r.BidVolume);
    put(row.QuoteRef, specialRef(r));
    put(row.QuoteSysID, std::to_string(specialSequence));
    put(row.AskOrderRef, readField(r.AskOrderRef));
    put(row.BidOrderRef, readField(r.BidOrderRef));
    put(row.ForQuoteSysID, readField(r.ForQuoteSysID));
    put(row.OrderMemo, readField(r.OrderMemo));
    row.SessionReqSeq = r.SessionReqSeq;
    row.AskPrice = r.AskPrice;
    row.BidPrice = r.BidPrice;
    row.AskVolume = r.AskVolume;
    row.BidVolume = r.BidVolume;
    row.AskOffsetFlag = r.AskOffsetFlag;
    row.BidOffsetFlag = r.BidOffsetFlag;
    row.AskHedgeFlag = r.AskHedgeFlag;
    row.BidHedgeFlag = r.BidHedgeFlag;
    row.TimeCondition = THOST_FTDC_TC_GFD;
    row.QuoteStatus = THOST_FTDC_OST_NoTradeQueueing;
    reportSpecial(r, id, row, reply, &CThostFtdcTraderSpi::OnRtnQuote);
  }
  void handle(CThostFtdcInputQuoteActionField& r, int id) {
    cancelSpecial(r, id, quotes, &CThostFtdcTraderSpi::OnRspQuoteAction, &CThostFtdcTraderSpi::OnRtnQuote);
  }
  void handle(CThostFtdcQryQuoteField& r, int id) {
    specialQuery(r, id, quotes, &CThostFtdcTraderSpi::OnRspQryQuote);
  }
  void handle(CThostFtdcInputOptionSelfCloseField& r, int id) {
    auto e = admitSpecial(r, selfCloses, optionContract, r.Volume);
    if (e == Error::Ok && (r.HedgeFlag != THOST_FTDC_HF_Speculation ||
        (r.OptSelfCloseFlag != THOST_FTDC_OSCF_CloseSelfOptionPosition &&
         r.OptSelfCloseFlag != THOST_FTDC_OSCF_ReserveOptionPosition &&
         r.OptSelfCloseFlag != THOST_FTDC_OSCF_SellCloseSelfFuturePosition &&
         r.OptSelfCloseFlag != THOST_FTDC_OSCF_ReserveFuturePosition))) e = Error::InvalidOrder;
    const auto reply = &CThostFtdcTraderSpi::OnRspOptionSelfCloseInsert;
    if (rejectSpecial(r, e, id, reply)) return;
    auto& row = appendSpecial(selfCloses, r, optionContract, r.Volume);
    put(row.OptionSelfCloseRef, specialRef(r));
    put(row.OptionSelfCloseSysID, std::to_string(specialSequence));
    row.OptSelfCloseFlag = r.OptSelfCloseFlag;
    reportSpecial(r, id, row, reply, &CThostFtdcTraderSpi::OnRtnOptionSelfClose);
  }
  void handle(CThostFtdcInputOptionSelfCloseActionField& r, int id) {
    cancelSpecial(r, id, selfCloses, &CThostFtdcTraderSpi::OnRspOptionSelfCloseAction,
                  &CThostFtdcTraderSpi::OnRtnOptionSelfClose);
  }
  void handle(CThostFtdcQryOptionSelfCloseField& r, int id) {
    specialQuery(r, id, selfCloses, &CThostFtdcTraderSpi::OnRspQryOptionSelfClose);
  }
  void handle(CThostFtdcInputCombActionField& r, int id) {
    auto e = admitSpecial(r, combinations, spreadContract, r.Volume);
    if (e == Error::Ok && (!specialSide(r.Direction) || r.HedgeFlag != THOST_FTDC_HF_Speculation ||
        (r.CombDirection != THOST_FTDC_CMDR_Comb && r.CombDirection != THOST_FTDC_CMDR_UnComb)))
      e = Error::InvalidOrder;
    if (e == Error::Ok && r.CombDirection == THOST_FTDC_CMDR_UnComb &&
        combinedLots(r.Direction == THOST_FTDC_D_Sell) < r.Volume) e = Error::RiskLimit;
    const auto reply = &CThostFtdcTraderSpi::OnRspCombActionInsert;
    if (rejectSpecial(r, e, id, reply)) return;
    auto& row = appendSpecial(combinations, r, spreadContract, r.Volume);
    put(row.CombActionRef, specialRef(r));
    put(row.ActionLocalID, std::to_string(specialSequence));
    row.CombDirection = r.CombDirection;
    row.ActionStatus = THOST_FTDC_OAS_Accepted;
    reportSpecial(r, id, row, reply, &CThostFtdcTraderSpi::OnRtnCombAction);
  }
  void handle(CThostFtdcQryCombActionField& r, int id) {
    specialQuery(r, id, combinations, &CThostFtdcTraderSpi::OnRspQryCombAction);
  }
  void handle(CThostFtdcInputOffsetSettingField& r, int id) {
    const Text symbol = r.OffsetType == THOST_FTDC_OT_FUT_OFFSET ? Text(instrument) : optionContract;
    auto e = admitSpecial(r, offsets, symbol, r.Volume);
    if (e == Error::Ok && ((r.OffsetType != THOST_FTDC_OT_OPT_OFFSET && r.OffsetType != THOST_FTDC_OT_FUT_OFFSET &&
        r.OffsetType != THOST_FTDC_OT_EXEC_OFFSET && r.OffsetType != THOST_FTDC_OT_PERFORM_OFFSET) ||
        (r.IsOffset != 0 && r.IsOffset != 1) || !matches(readField(r.ProductID), "TEST") ||
        !matches(readField(r.UnderlyingInstrID), instrument))) e = Error::InvalidOrder;
    const auto reply = &CThostFtdcTraderSpi::OnRspOffsetSetting;
    if (rejectSpecial(r, e, id, reply)) return;
    auto& row = appendSpecial(offsets, r, symbol, r.Volume);
    put(row.ProductID, "TEST");
    put(row.ExchangeProductID, "TEST");
    put(row.UnderlyingInstrID, instrument);
    put(row.ExchangeSerialNo, std::to_string(specialSequence));
    row.OffsetType = r.OffsetType;
    row.IsOffset = r.IsOffset;
    reportSpecial(r, id, row, reply, &CThostFtdcTraderSpi::OnRtnOffsetSetting);
  }
  void cancelOffset(CThostFtdcInputOffsetSettingField& r, int id) {
    const auto reply = &CThostFtdcTraderSpi::OnRspCancelOffsetSetting;
    if (rejectSpecial(r, specialOwner(r), id, reply)) return;
    for (auto& row : offsets) {
      if (row.RequestID != r.RequestID || row.OffsetType != r.OffsetType || row.IsOffset != r.IsOffset ||
          r.Volume != row.Volume || readField(r.InstrumentID) != readField(row.InstrumentID) ||
          !matches(readField(r.ProductID), "TEST") || !matches(readField(r.UnderlyingInstrID), instrument)) continue;
      if (rejectSpecial(r, row.CancelTime[0] ? Error::NotCancellable : Error::Ok, id, reply)) return;
      put(row.CancelTime, confirmationTime);
      row.ExecResult = THOST_FTDC_OER_Canceled;
      reportSpecial(r, id, row, reply, &CThostFtdcTraderSpi::OnRtnOffsetSetting);
      return;
    }
    rejectSpecial(r, Error::UnknownOrder, id, reply);
  }
  void handle(CThostFtdcQryOffsetSettingField& r, int id) {
    specialQuery(r, id, offsets, &CThostFtdcTraderSpi::OnRspQryOffsetSetting);
  }
#ifdef GTRADER_CTP_SPD
  void handle(CThostFtdcInputSpdApplyField& r, int id) {
    auto e = admitSpecial(r, spreads, spreadContract, r.Volume);
    if (e == Error::Ok && (!specialSide(r.Direction) || r.CmbType != THOST_FTDC_ZCECT_SPD ||
        readField(r.FirstLegInstrumentID) != instrument || readField(r.SecondLegInstrumentID) != "TEST98"))
      e = Error::InvalidOrder;
    const auto reply = &CThostFtdcTraderSpi::OnRspSpdApply;
    if (rejectSpecial(r, e, id, reply)) return;
    auto& row = appendSpecial(spreads, r, spreadContract, r.Volume);
    put(row.FirstLegInstrumentID, instrument);
    put(row.SecondLegInstrumentID, "TEST98");
    row.CmbType = r.CmbType;
    reportSpecial(r, id, row, reply, &CThostFtdcTraderSpi::OnRtnSpdApply);
  }
  void handle(CThostFtdcInputSpdApplyActionField& r, int id) {
    cancelSpecial(r, id, spreads, &CThostFtdcTraderSpi::OnRspSpdApplyAction, &CThostFtdcTraderSpi::OnRtnSpdApply);
  }
  void handle(CThostFtdcQrySpdApplyField& r, int id) {
    specialQuery(r, id, spreads, &CThostFtdcTraderSpi::OnRspQrySpdApply);
  }
  void handle(CThostFtdcInputHedgeCfmField& r, int id) {
    auto e = admitSpecial(r, hedgeApplications, instrument, r.Volume);
    if (e == Error::Ok && !specialSide(r.Direction)) e = Error::InvalidOrder;
    const auto reply = &CThostFtdcTraderSpi::OnRspHedgeCfm;
    if (rejectSpecial(r, e, id, reply)) return;
    auto& row = appendSpecial(hedgeApplications, r, instrument, r.Volume);
    put(row.ReqDate, day);
    reportSpecial(r, id, row, reply, &CThostFtdcTraderSpi::OnRtnHedgeCfm);
  }
  void handle(CThostFtdcInputHedgeCfmActionField& r, int id) {
    cancelSpecial(r, id, hedgeApplications, &CThostFtdcTraderSpi::OnRspHedgeCfmAction,
                  &CThostFtdcTraderSpi::OnRtnHedgeCfm);
  }
  void handle(CThostFtdcQryHedgeCfmField& r, int id) {
    specialQuery(r, id, hedgeApplications, &CThostFtdcTraderSpi::OnRspQryHedgeCfm);
  }
#endif
