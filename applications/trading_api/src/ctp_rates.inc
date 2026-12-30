  REQUEST(QryExchangeMarginRate, QryExchangeMarginRate)
  REQUEST(QryExchangeMarginRateAdjust, QryExchangeMarginRateAdjust)
  REQUEST(QryExchangeRate, QryExchangeRate)
  REQUEST(QryProductExchRate, QryProductExchRate)
  REQUEST(QryProductGroup, QryProductGroup)
  REQUEST(QryMMInstrumentCommissionRate, QryMMInstrumentCommissionRate)
  REQUEST(QryMMOptionInstrCommRate, QryMMOptionInstrCommRate)
  REQUEST(QryInstrumentOrderCommRate, QryInstrumentOrderCommRate)
  REQUEST(QryOptionInstrTradeCost, QryOptionInstrTradeCost)
  REQUEST(QryOptionInstrCommRate, QryOptionInstrCommRate)

  static bool speculative(char hedge) { return !hedge || hedge == THOST_FTDC_HF_Speculation; }
  static void exchangeMargins(auto& row) {
    put(row.BrokerID, broker);
    put(row.InstrumentID, instrument);
    row.HedgeFlag = THOST_FTDC_HF_Speculation;
    row.LongMarginRatioByVolume = row.ShortMarginRatioByVolume = marginPerLot;
  }
  void handle(CThostFtdcQryExchangeMarginRateField& r, int id) {
    CThostFtdcExchangeMarginRateField row{};
    exchangeMargins(row);
    put(row.ExchangeID, exchange);
    respondOne(row, brokerScope(r), contractMatches(r) && speculative(r.HedgeFlag),
               &CThostFtdcTraderSpi::OnRspQryExchangeMarginRate, id);
  }
  void handle(CThostFtdcQryExchangeMarginRateAdjustField& r, int id) {
    CThostFtdcExchangeMarginRateAdjustField row{};
    exchangeMargins(row);
    row.ExchLongMarginRatioByVolume = row.ExchShortMarginRatioByVolume = marginPerLot;
    row.NoLongMarginRatioByVolume = row.NoShortMarginRatioByVolume = marginPerLot;
    respondOne(row, brokerScope(r), matches(readField(r.InstrumentID), instrument) && speculative(r.HedgeFlag),
               &CThostFtdcTraderSpi::OnRspQryExchangeMarginRateAdjust, id);
  }
  void handle(CThostFtdcQryExchangeRateField& r, int id) {
    CThostFtdcExchangeRateField row{};
    put(row.BrokerID, broker);
    put(row.FromCurrencyID, currency);
    put(row.ToCurrencyID, currency);
    row.FromCurrencyUnit = row.ExchangeRate = 1;
    respondOne(row, brokerScope(r), matches(readField(r.FromCurrencyID), currency) &&
        matches(readField(r.ToCurrencyID), currency), &CThostFtdcTraderSpi::OnRspQryExchangeRate, id);
  }
  static bool productMatches(const auto& r) {
    return matches(readField(r.ProductID), "TEST") && matches(readField(r.ExchangeID), exchange);
  }
  void handle(CThostFtdcQryProductExchRateField& r, int id) {
    CThostFtdcProductExchRateField row{};
    put(row.ProductID, "TEST");
    put(row.ExchangeID, exchange);
    put(row.QuoteCurrencyID, currency);
    row.ExchangeRate = 1;
    respondOne(row, sessionStatus(), productMatches(r), &CThostFtdcTraderSpi::OnRspQryProductExchRate, id);
  }
  void handle(CThostFtdcQryProductGroupField& r, int id) {
    CThostFtdcProductGroupField row{};
    put(row.ProductID, "TEST");
    put(row.ProductGroupID, "TEST");
    put(row.ExchangeID, exchange);
    respondOne(row, sessionStatus(), productMatches(r), &CThostFtdcTraderSpi::OnRspQryProductGroup, id);
  }
  static void rateOwner(auto& row, Text symbol) {
    put(row.BrokerID, broker);
    put(row.InvestorID, account);
    put(row.InstrumentID, symbol);
    if constexpr (requires { row.InvestorRange; }) row.InvestorRange = THOST_FTDC_IR_Single;
    if constexpr (requires { row.InvestUnitID; }) put(row.InvestUnitID, "UNIT1");
    if constexpr (requires { row.ExchangeID; }) put(row.ExchangeID, exchange);
  }
  void handle(CThostFtdcQryMMInstrumentCommissionRateField& r, int id) {
    CThostFtdcMMInstrumentCommissionRateField row{};
    rateOwner(row, instrument);
    row.OpenRatioByVolume = feePerLot;
    row.CloseRatioByMoney = row.CloseTodayRatioByMoney = DBL_MAX;
    row.CloseRatioByVolume = row.CloseTodayRatioByVolume = DBL_MAX;
    respondOne(row, scope(r), matches(readField(r.InstrumentID), instrument),
               &CThostFtdcTraderSpi::OnRspQryMMInstrumentCommissionRate, id);
  }
  void handle(CThostFtdcQryInstrumentOrderCommRateField& r, int id) {
    CThostFtdcInstrumentOrderCommRateField row{};
    rateOwner(row, instrument);
    // No per-message or cancellation fees on this simulation account.
    row.HedgeFlag = THOST_FTDC_HF_Speculation;
    respondOne(row, scope(r), matches(readField(r.InstrumentID), instrument),
               &CThostFtdcTraderSpi::OnRspQryInstrumentOrderCommRate, id);
  }
  static void optionFees(auto& row) {
    rateOwner(row, optionContract);
    row.OpenRatioByVolume = row.CloseRatioByVolume = row.CloseTodayRatioByVolume = feePerLot;
    row.StrikeRatioByVolume = 2 * feePerLot;
  }
  void handle(CThostFtdcQryMMOptionInstrCommRateField& r, int id) {
    CThostFtdcMMOptionInstrCommRateField row{};
    optionFees(row);
    respondOne(row, scope(r), matches(readField(r.InstrumentID), optionContract),
               &CThostFtdcTraderSpi::OnRspQryMMOptionInstrCommRate, id);
  }
  static bool optionMatches(const auto& r) {
    return matches(readField(r.InstrumentID), optionContract) && matches(readField(r.ExchangeID), exchange);
  }
  void handle(CThostFtdcQryOptionInstrCommRateField& r, int id) {
    CThostFtdcOptionInstrCommRateField row{};
    optionFees(row);
    respondOne(row, scope(r), optionMatches(r), &CThostFtdcTraderSpi::OnRspQryOptionInstrCommRate, id);
  }
  void handle(CThostFtdcQryOptionInstrTradeCostField& r, int id) {
    CThostFtdcOptionInstrTradeCostField row{};
    rateOwner(row, optionContract);
    row.HedgeFlag = THOST_FTDC_HF_Speculation;
    auto e = scope(r);
    const auto validPrice = [](double p) { return std::isfinite(p) && p >= 0 && p <= 1e9; };
    if (e == Error::Ok && (!validPrice(r.InputPrice) || !validPrice(r.UnderlyingPrice)))
      e = Error::InvalidOrder;
    if (e == Error::Ok) {
      // SIM call, strike 100, multiplier 1. Unquoted premium stays unknown.
      const double underlying = r.UnderlyingPrice ? r.UnderlyingPrice : double(mark);
      row.Royalty = r.InputPrice ? r.InputPrice : DBL_MAX;
      row.MiniMargin = row.ExchMiniMargin = marginPerLot * 0.5;
      row.FixedMargin = row.ExchFixedMargin = underlying ?
          std::max(row.MiniMargin, marginPerLot - std::max(100.0 - underlying, 0.0) * 0.5) : DBL_MAX;
    }
    respondOne(row, e, optionMatches(r) && speculative(r.HedgeFlag),
               &CThostFtdcTraderSpi::OnRspQryOptionInstrTradeCost, id);
  }
