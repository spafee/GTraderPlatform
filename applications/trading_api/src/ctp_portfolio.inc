  // Session-scoped, open-only futures simulation. All inputs are integral
  // and bounded by the execution budget. Convert to SDK doubles only on output.
  std::int64_t profit(int side) const {
    return (mark * positions[side] - costs[side]) * (side ? -1 : 1);
  }
  CThostFtdcTradingAccountField accountSnapshot() const {
    CThostFtdcTradingAccountField row{};
    put(row.BrokerID, broker);
    put(row.AccountID, account);
    put(row.CurrencyID, currency);
    put(row.TradingDay, day);
    row.BizType = THOST_FTDC_BZTP_Future;
    const int held = reserved[0] + reserved[1];
    const int opened = positions[0] + positions[1];
    row.PreBalance = initialBalance;
    row.Deposit = double(depositCents) / 100;
    row.Withdraw = double(withdrawCents) / 100;
    row.FrozenMargin = held * marginPerLot;
    row.FrozenCommission = held * feePerLot;
    row.ExchangeMargin = row.CurrMargin = opened * marginPerLot;
    row.Commission = opened * feePerLot;
    row.PositionProfit = double(profit(0) + profit(1));
    row.Balance = row.PreBalance + double(depositCents - withdrawCents) / 100 + row.PositionProfit - row.Commission;
    row.Available = row.Balance - row.CurrMargin - row.FrozenMargin - row.FrozenCommission;
    row.WithdrawQuota = std::max(0.0, row.Available);
    return row;
  }
  int affordableLots() const {
    const auto cash = accountSnapshot().Available;
    return int(std::clamp(cash / (marginPerLot + feePerLot), 0.0, double(maxOrderLots)));
  }
  CThostFtdcInvestorPositionField positionSnapshot(int side) const {
    CThostFtdcInvestorPositionField row{};
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.InvestUnitID, "UNIT1");
    put(row.InstrumentID, instrument);
    put(row.ExchangeID, exchange);
    put(row.TradingDay, day);
    row.PosiDirection = side ? THOST_FTDC_PD_Short : THOST_FTDC_PD_Long;
    row.HedgeFlag = THOST_FTDC_HF_Speculation;
    row.PositionDate = THOST_FTDC_PSD_Today;
    row.Position = row.TodayPosition = row.OpenVolume = positions[side];
    row.OpenCost = row.OpenAmount = row.PositionCost = double(costs[side]);
    row.PositionProfit = double(profit(side));
    row.MarginRateByVolume = marginPerLot;
    row.ExchangeMargin = row.UseMargin = positions[side] * marginPerLot;
    row.Commission = positions[side] * feePerLot;
    row.FrozenMargin = reserved[side] * marginPerLot;
    row.FrozenCommission = reserved[side] * feePerLot;
    row.SettlementPrice = row.PreSettlementPrice = DBL_MAX;
    return row;
  }
  void publishBalances(int changedSide = -1) {
    if (!logged || !privateStream) return;
    auto* receiver = dynamic_cast<CThostFtdcTraderSpiEx*>(spi);
    if (!receiver) return;
    auto balance = accountSnapshot();
    receiver->OnRtnTradingAccount(&balance);
    // A new mark can change both sides. A callback may unregister itself.
    for (int side = 0; side < 2 && spi == receiver; ++side) {
      if (!positions[side] || (changedSide >= 0 && side != changedSide)) continue;
      auto position = positionSnapshot(side);
      receiver->OnRtnInvestorPosition(&position);
    }
  }
  void handle(CThostFtdcQryTradingAccountField& r, int id) {
    auto e = scope(r);
    if (e == Error::Ok && r.BizType && r.BizType != THOST_FTDC_BZTP_Future) e = Error::Unavailable;
    auto err = info(e);
    auto row = accountSnapshot();
    spi->OnRspQryTradingAccount(err.ErrorID ? nullptr : &row, &err, id, true);
  }
  void handle(CThostFtdcQryInvestorPositionField& r, int id) {
    const std::array rows{positionSnapshot(0), positionSnapshot(1)};
    query(rows, [&](const auto& row) { return row.Position && contractMatches(r); },
          &CThostFtdcTraderSpi::OnRspQryInvestorPosition, scope(r), id);
  }
  void handle(CThostFtdcQryInvestorPositionDetailField& r, int id) {
    auto err = info(scope(r));
    if (err.ErrorID || !contractMatches(r) || trades.empty()) {
      spi->OnRspQryInvestorPositionDetail(nullptr, &err, id, true);
      return;
    }
    // Every execution opens one lot record. No synthetic aggregation or
    // inferred trade IDs. A later close implementation must allocate lots.
    auto* receiver = spi;
    for (const auto& t : trades) {
      if (spi != receiver) return;
      CThostFtdcInvestorPositionDetailField row{};
      put(row.BrokerID, broker);
      put(row.InvestorID, account);
      put(row.InvestUnitID, "UNIT1");
      put(row.ExchangeID, exchange);
      put(row.InstrumentID, instrument);
      put(row.TradingDay, day);
      put(row.OpenDate, readField(t.TradeDate));
      put(row.TradeID, readField(t.TradeID));
      row.TradeType = t.TradeType;
      row.Direction = t.Direction;
      row.HedgeFlag = t.HedgeFlag;
      row.Volume = t.Volume;
      row.OpenPrice = t.Price;
      row.MarginRateByVolume = marginPerLot;
      row.ExchMargin = row.Margin = row.Volume * marginPerLot;
      row.LastSettlementPrice = row.SettlementPrice = DBL_MAX;
      row.PositionProfitByDate = row.PositionProfitByTrade =
          (double(mark) - row.OpenPrice) * row.Volume * (row.Direction == THOST_FTDC_D_Buy ? 1 : -1);
      auto response = err;
      receiver->OnRspQryInvestorPositionDetail(&row, &response, id, &t == &trades.back());
    }
  }
  void handle(CThostFtdcQryInvestorPositionCombineDetailField& r, int id) {
    std::array<CThostFtdcInvestorPositionCombineDetailField,4> rows{};
    int n = 0;
    for (bool sell : {false, true}) {
      const auto lots = combinedLots(sell);
      if (!lots) continue;
      for (const auto& leg : legs()) {
        auto& row = rows[n++];
        identify(row);
        put(row.InvestUnitID, "UNIT1");
        put(row.InstrumentID, readField(leg.LegInstrumentID));
        put(row.CombInstrumentID, readField(leg.CombInstrumentID));
        put(row.TradingDay, day);
        put(row.OpenDate, day);
        row.TradeGroupID = sell ? 2 : 1;
        row.Direction = (sell != (leg.Direction == THOST_FTDC_D_Sell)) ? THOST_FTDC_D_Sell : THOST_FTDC_D_Buy;
        row.HedgeFlag = THOST_FTDC_HF_Speculation;
        row.LegID = leg.LegID;
        row.LegMultiple = leg.LegMultiple;
        row.TotalAmt = lots * leg.LegMultiple;
        row.Margin = row.ExchMargin = row.MarginRateByMoney = row.MarginRateByVolume = DBL_MAX;
      }
    }
    query(rows, [&](const auto& row) {
      return row.TotalAmt && matches(readField(r.CombInstrumentID), spreadContract) &&
             matches(readField(r.ExchangeID), exchange);
    }, &CThostFtdcTraderSpi::OnRspQryInvestorPositionCombineDetail, scope(r), id);
  }
  void handle(CThostFtdcQryMaxOrderVolumeField& r, int id) {
    auto e = scope(r);
    if (e == Error::Ok && (readField(r.InstrumentID) != instrument || !contractMatches(r) ||
        (r.Direction != THOST_FTDC_D_Buy && r.Direction != THOST_FTDC_D_Sell) ||
        r.OffsetFlag != THOST_FTDC_OF_Open || r.HedgeFlag != THOST_FTDC_HF_Speculation))
      e = Error::InvalidOrder;
    auto err = info(e);
    if (!err.ErrorID) {
      put(r.ExchangeID, exchange);
      r.MaxVolume = std::min(int(engine->RemainingOpenLots()), affordableLots());
    }
    spi->OnRspQryMaxOrderVolume(err.ErrorID ? nullptr : &r, &err, id, true);
  }
  void handle(CThostFtdcQryInstrumentMarginRateField& r, int id) {
    CThostFtdcInstrumentMarginRateField row{};
    identify(row);
    row.InvestorRange = THOST_FTDC_IR_Single;
    row.HedgeFlag = THOST_FTDC_HF_Speculation;
    row.LongMarginRatioByVolume = row.ShortMarginRatioByVolume = marginPerLot;
    respondOne(row, scope(r), contractMatches(r) && (!r.HedgeFlag || r.HedgeFlag == row.HedgeFlag),
               &CThostFtdcTraderSpi::OnRspQryInstrumentMarginRate, id);
  }
  void handle(CThostFtdcQryInstrumentCommissionRateField& r, int id) {
    CThostFtdcInstrumentCommissionRateField row{};
    identify(row);
    row.InvestorRange = THOST_FTDC_IR_Single;
    row.BizType = THOST_FTDC_BZTP_Future;
    row.OpenRatioByVolume = feePerLot;
    row.CloseRatioByVolume = row.CloseTodayRatioByVolume = DBL_MAX;
    row.CloseRatioByMoney = row.CloseTodayRatioByMoney = DBL_MAX;
    respondOne(row, scope(r), contractMatches(r),
               &CThostFtdcTraderSpi::OnRspQryInstrumentCommissionRate, id);
  }
