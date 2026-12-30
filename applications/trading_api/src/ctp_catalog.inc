  REQUEST(BatchOrderAction, InputBatchOrderAction)
  REQUEST(QryDepthMarketData, QryDepthMarketData)
  REQUEST(QryTraderOffer, QryTraderOffer)
  REQUEST(QrySettlementInfo, QrySettlementInfo)
  REQUEST(QryCFMMCTradingAccountKey, QryCFMMCTradingAccountKey)
  REQUEST(QueryCFMMCTradingAccountToken, QueryCFMMCTradingAccountToken)
  REQUEST(QryEWarrantOffset, QryEWarrantOffset)
  REQUEST(QryInvestUnit, QryInvestUnit)
  REQUEST(QryCombLeg, QryCombLeg)
  REQUEST(QryCombInstrumentGuard, QryCombInstrumentGuard)
  REQUEST(QryCombPromotionParam, QryCombPromotionParam)
  REQUEST(QryBrokerTradingParams, QryBrokerTradingParams)
  REQUEST(QryBrokerTradingAlgos, QryBrokerTradingAlgos)

  template<class T> Error brokerScope(const T& r) const {
    if (!logged) return Error::NotLoggedIn;
    return readField(r.BrokerID) == broker ? Error::Ok : Error::WrongAccount;
  }
  // Only known working futures orders go through the normal cancellation
  // path. Do not release the reservation while late fills remain unresolved.
  void handle(CThostFtdcInputBatchOrderActionField& r, int id) {
    auto* receiver = spi;
    auto e = scope(r);
    if (e == Error::Ok && (!matches(readField(r.UserID), account) ||
        readField(r.ExchangeID) != exchange ||
        ((r.FrontID || r.SessionID) && (r.FrontID != 1 || r.SessionID != 1)))) e = Error::InvalidOrder;
    if (e == Error::Ok) for (const auto& row : orders) {
      if (row.OrderStatus != THOST_FTDC_OST_NoTradeQueueing &&
          row.OrderStatus != THOST_FTDC_OST_PartTradedQueueing) continue;
      const auto ref = number(readField(row.OrderRef));
      e = dispatch(engine->ReqOrderAction(ref, 1));
      if (e != Error::Ok) break;
      if (engine->ConfirmCancel(ref, row.VolumeTotal) != Delivery::Applied) {
        e = Error::Frozen;
        break;
      }
    }
    if (spi == receiver) respondOne(r, e, true, &CThostFtdcTraderSpi::OnRspBatchOrderAction, id);
  }
  static void addLevel(CThostFtdcDepthMarketDataField& row, bool bid, double price, int volume) {
    double* prices[] = {&row.BidPrice1, &row.BidPrice2, &row.BidPrice3, &row.BidPrice4, &row.BidPrice5,
                        &row.AskPrice1, &row.AskPrice2, &row.AskPrice3, &row.AskPrice4, &row.AskPrice5};
    int* sizes[] = {&row.BidVolume1, &row.BidVolume2, &row.BidVolume3, &row.BidVolume4, &row.BidVolume5,
                    &row.AskVolume1, &row.AskVolume2, &row.AskVolume3, &row.AskVolume4, &row.AskVolume5};
    const int base = bid ? 0 : 5;
    for (int i=base; i<base+5; ++i) {
      if (*prices[i] == price) { *sizes[i] += volume; return; }
      if (!*sizes[i] || (bid ? price > *prices[i] : price < *prices[i])) {
        std::swap(price, *prices[i]);
        std::swap(volume, *sizes[i]);
        if (!volume) return;
      }
    }
  }
  void handle(CThostFtdcQryDepthMarketDataField& r, int id) {
    std::array<CThostFtdcDepthMarketDataField,4> rows{};
    for (std::size_t i=0; i<rows.size(); ++i) {
      auto& row = rows[i];
      put(row.InstrumentID, symbols[i]);
      put(row.ExchangeInstID, symbols[i]);
      put(row.ExchangeID, exchange);
      put(row.TradingDay, day);
      put(row.ActionDay, day);
      put(row.UpdateTime, confirmationTime);
      row.PreSettlementPrice = row.PreClosePrice = row.SettlementPrice = row.ClosePrice = DBL_MAX;
      row.UpperLimitPrice = row.LowerLimitPrice = row.PreDelta = row.CurrDelta = DBL_MAX;
      row.BandingUpperPrice = row.BandingLowerPrice = row.PreOpenInterest = row.OpenInterest = DBL_MAX;
      row.LastPrice = row.OpenPrice = row.HighestPrice = row.LowestPrice = row.AveragePrice = DBL_MAX;
      row.BidPrice1 = row.AskPrice1 = row.BidPrice2 = row.AskPrice2 = row.BidPrice3 = row.AskPrice3 =
          row.BidPrice4 = row.AskPrice4 = row.BidPrice5 = row.AskPrice5 = DBL_MAX;
    }
    auto& main = rows[0];
    for (const auto& t : trades) {
      if (!main.Volume) main.OpenPrice = main.HighestPrice = main.LowestPrice = t.Price;
      main.LastPrice = t.Price;
      main.HighestPrice = std::max(main.HighestPrice, t.Price);
      main.LowestPrice = std::min(main.LowestPrice, t.Price);
      main.Turnover += t.Volume * t.Price;
      main.Volume += t.Volume;
    }
    if (main.Volume) main.AveragePrice = main.Turnover / main.Volume;
    for (const auto& o : orders) {
      if (o.OrderStatus == THOST_FTDC_OST_NoTradeQueueing ||
          o.OrderStatus == THOST_FTDC_OST_PartTradedQueueing)
        addLevel(main, o.Direction == THOST_FTDC_D_Buy, o.LimitPrice, o.VolumeTotal);
    }
    for (const auto& q : quotes) {
      if (q.QuoteStatus != THOST_FTDC_OST_NoTradeQueueing) continue;
      addLevel(rows[2], true, q.BidPrice, q.BidVolume);
      addLevel(rows[2], false, q.AskPrice, q.AskVolume);
    }
    query(rows, [&](const auto& row) {
      return matches(readField(r.InstrumentID), readField(row.InstrumentID)) &&
        matches(readField(r.ExchangeID), exchange) &&
        (!r.ProductClass || r.ProductClass == productClass(readField(row.InstrumentID)));
    }, &CThostFtdcTraderSpi::OnRspQryDepthMarketData, sessionStatus(), id);
  }
  void handle(CThostFtdcQryTraderOfferField& r, int id) {
    CThostFtdcTraderOfferField row{};
    put(row.ExchangeID, exchange);
    put(row.TraderID, "TRADER1");
    put(row.ParticipantID, broker);
    put(row.BrokerID, broker);
    put(row.TradingDay, day);
    put(row.ConnectDate, day);
    put(row.ConnectTime, confirmationTime);
    row.TraderConnectStatus = THOST_FTDC_TCS_Connected;
    row.OrderCancelAlg = THOST_FTDC_OAC_OrigFirst;
    row.InstallID = 1;
    put(row.MaxTradeID, std::to_string(nextTrade));
    respondOne(row, sessionStatus(), matches(readField(r.ExchangeID), exchange) &&
      matches(readField(r.TraderID), readField(row.TraderID)) && matches(readField(r.ParticipantID), broker),
      &CThostFtdcTraderSpi::OnRspQryTraderOffer, id);
  }
  void handle(CThostFtdcQrySettlementInfoField& r, int id) {
    // A labelled intraday snapshot, not a certified end-of-day settlement.
    const auto a = accountSnapshot();
    std::array<CThostFtdcSettlementInfoField,3> rows{};
    int seq = 0;
    for (auto& row : rows) {
      put(row.BrokerID, broker);
      put(row.InvestorID, account);
      put(row.AccountID, account);
      put(row.CurrencyID, currency);
      put(row.TradingDay, day);
      row.SequenceNo = ++seq;
      row.SettlementID = 1;
    }
    put(rows[0].Content, "SIM INTRADAY 20261229 Account=10 Currency=CNY\n");
    put(rows[1].Content, "PreBalance=" + std::to_string(a.PreBalance) + " Deposit=" +
        std::to_string(a.Deposit) + " Withdraw=" + std::to_string(a.Withdraw) + " Profit=" +
        std::to_string(a.PositionProfit) + " Commission=" + std::to_string(a.Commission) + "\n");
    put(rows[2].Content, "Balance=" + std::to_string(a.Balance) + " Available=" +
        std::to_string(a.Available) + " Margin=" + std::to_string(a.CurrMargin) +
        " FrozenMargin=" + std::to_string(a.FrozenMargin) + " FrozenCommission=" +
        std::to_string(a.FrozenCommission) + "\n");
    query(rows, [&](const auto&) { return matches(readField(r.TradingDay), day); },
          &CThostFtdcTraderSpi::OnRspQrySettlementInfo, scope(r), id);
  }
  void handle(CThostFtdcQryCFMMCTradingAccountKeyField& r, int id) {
    CThostFtdcCFMMCTradingAccountKeyField row{};
    put(row.BrokerID, broker);
    put(row.ParticipantID, broker);
    put(row.AccountID, account);
    row.KeyID = 1;
    put(row.CurrentKey, "SIM-ONLY-KEY");
    respondOne(row, scope(r), true, &CThostFtdcTraderSpi::OnRspQryCFMMCTradingAccountKey, id);
  }
  void handle(CThostFtdcQueryCFMMCTradingAccountTokenField& r, int id) {
    auto e = scope(r);
    if (e == Error::Ok && !privateStream) e = Error::Unavailable;
    auto* receiver = spi;
    respondOne(r, e, true, &CThostFtdcTraderSpi::OnRspQueryCFMMCTradingAccountToken, id);
    if (e != Error::Ok || !privateStream || receiver != spi) return;
    CThostFtdcCFMMCTradingAccountTokenField row{};
    put(row.BrokerID, broker);
    put(row.ParticipantID, broker);
    put(row.AccountID, account);
    row.KeyID = 1;
    put(row.Token, "SIM-ONLY-TOKEN");
    spi->OnRtnCFMMCTradingAccountToken(&row);
  }
  void handle(CThostFtdcQryEWarrantOffsetField& r, int id) {
    // One simulated receipt on the secondary contract, outside the futures ledger.
    CThostFtdcEWarrantOffsetField row{};
    identify(row);
    put(row.InstrumentID, "TEST98");
    put(row.TradingDay, day);
    put(row.InvestUnitID, "UNIT1");
    row.Direction = THOST_FTDC_D_Sell;
    row.HedgeFlag = THOST_FTDC_HF_Hedge;
    row.Volume = 1;
    respondOne(row, scope(r), matches(readField(r.ExchangeID), exchange) &&
        matches(readField(r.InstrumentID), readField(row.InstrumentID)),
        &CThostFtdcTraderSpi::OnRspQryEWarrantOffset, id);
  }
  void handle(CThostFtdcQryInvestUnitField& r, int id) {
    CThostFtdcInvestUnitField row{};
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.InvestUnitID, "UNIT1");
    put(row.InvestorUnitName, "Offline Unit");
    put(row.InvestorGroupID, "TEST");
    put(row.CommModelID, "SIM");
    put(row.MarginModelID, "SIM");
    put(row.AccountID, account);
    put(row.CurrencyID, currency);
    auto e = brokerScope(r);
    if (e == Error::Ok && readField(r.InvestorID) != account) e = Error::WrongAccount;
    respondOne(row, e, matches(readField(r.InvestUnitID), "UNIT1"),
               &CThostFtdcTraderSpi::OnRspQryInvestUnit, id);
  }
  static std::array<CThostFtdcCombLegField,2> legs() {
    std::array<CThostFtdcCombLegField,2> rows{};
    for (int i=0; i<2; ++i) {
      put(rows[i].CombInstrumentID, spreadContract);
      put(rows[i].LegInstrumentID, symbols[i]);
      rows[i].Direction = i ? THOST_FTDC_D_Sell : THOST_FTDC_D_Buy;
      rows[i].LegID = i+1;
      rows[i].LegMultiple = 1;
    }
    return rows;
  }
  void handle(CThostFtdcQryCombLegField& r, int id) {
    query(legs(), [&](const auto& leg) { return matches(readField(r.LegInstrumentID), readField(leg.LegInstrumentID)); },
          &CThostFtdcTraderSpi::OnRspQryCombLeg, sessionStatus(), id);
  }
  void handle(CThostFtdcQryCombInstrumentGuardField& r, int id) {
    CThostFtdcCombInstrumentGuardField row{};
    put(row.ExchangeID, exchange);
    put(row.BrokerID, broker);
    put(row.InstrumentID, spreadContract);
    row.GuarantRatio = 1;
    respondOne(row, brokerScope(r), matches(readField(r.InstrumentID), spreadContract) &&
        matches(readField(r.ExchangeID), exchange), &CThostFtdcTraderSpi::OnRspQryCombInstrumentGuard, id);
  }
  void handle(CThostFtdcQryCombPromotionParamField& r, int id) {
    CThostFtdcCombPromotionParamField row{};
    put(row.ExchangeID, exchange);
    put(row.InstrumentID, spreadContract);
    row.CombHedgeFlag[0] = row.CombHedgeFlag[1] = THOST_FTDC_HF_Speculation;
    row.Xparameter = 1;
    respondOne(row, sessionStatus(), matches(readField(r.InstrumentID), spreadContract) &&
        matches(readField(r.ExchangeID), exchange), &CThostFtdcTraderSpi::OnRspQryCombPromotionParam, id);
  }
  void handle(CThostFtdcQryBrokerTradingParamsField& r, int id) {
    CThostFtdcBrokerTradingParamsField row{};
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.AccountID, account);
    put(row.CurrencyID, currency);
    row.MarginPriceType = THOST_FTDC_MPT_OpenPrice;
    row.Algorithm = THOST_FTDC_AG_All;
    row.AvailIncludeCloseProfit = THOST_FTDC_ICP_Include;
    row.OptionRoyaltyPriceType = THOST_FTDC_ORPT_OpenPrice;
    respondOne(row, scope(r), true, &CThostFtdcTraderSpi::OnRspQryBrokerTradingParams, id);
  }
  void handle(CThostFtdcQryBrokerTradingAlgosField& r, int id) {
    CThostFtdcBrokerTradingAlgosField row{};
    put(row.BrokerID, broker);
    put(row.ExchangeID, exchange);
    put(row.InstrumentID, instrument);
    row.HandlePositionAlgoID = THOST_FTDC_HPA_Base;
    row.FindMarginRateAlgoID = THOST_FTDC_FMRA_Base;
    row.HandleTradingAccountAlgoID = THOST_FTDC_HTAA_Base;
    respondOne(row, brokerScope(r), contractMatches(r), &CThostFtdcTraderSpi::OnRspQryBrokerTradingAlgos, id);
  }
