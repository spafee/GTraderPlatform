  REQUEST(QryInvestorProductGroupMargin, QryInvestorProductGroupMargin)
  REQUEST(QryRiskSettleInvstPosition, QryRiskSettleInvstPosition)
  REQUEST(QryRiskSettleProductStatus, QryRiskSettleProductStatus)
  REQUEST(QrySPBMFutureParameter, QrySPBMFutureParameter)
  REQUEST(QrySPBMOptionParameter, QrySPBMOptionParameter)
  REQUEST(QrySPBMIntraParameter, QrySPBMIntraParameter)
  REQUEST(QrySPBMInterParameter, QrySPBMInterParameter)
  REQUEST(QrySPBMPortfDefinition, QrySPBMPortfDefinition)
  REQUEST(QrySPBMInvestorPortfDef, QrySPBMInvestorPortfDef)
  REQUEST(QryInvestorPortfMarginRatio, QryInvestorPortfMarginRatio)
  REQUEST(QryInvestorProdSPBMDetail, QryInvestorProdSPBMDetail)
  REQUEST(QryInvestorCommoditySPMMMargin, QryInvestorCommoditySPMMMargin)
  REQUEST(QryInvestorCommodityGroupSPMMMargin, QryInvestorCommodityGroupSPMMMargin)
  REQUEST(QrySPMMInstParam, QrySPMMInstParam)
  REQUEST(QrySPMMProductParam, QrySPMMProductParam)
  REQUEST(QrySPBMAddOnInterParameter, QrySPBMAddOnInterParameter)
  REQUEST(QryRCAMSCombProductInfo, QryRCAMSCombProductInfo)
  REQUEST(QryRCAMSInstrParameter, QryRCAMSInstrParameter)
  REQUEST(QryRCAMSIntraParameter, QryRCAMSIntraParameter)
  REQUEST(QryRCAMSInterParameter, QryRCAMSInterParameter)
  REQUEST(QryRCAMSShortOptAdjustParam, QryRCAMSShortOptAdjustParam)
  REQUEST(QryRCAMSInvestorCombPosition, QryRCAMSInvestorCombPosition)
  REQUEST(QryInvestorProdRCAMSMargin, QryInvestorProdRCAMSMargin)
  REQUEST(QryRULEInstrParameter, QryRULEInstrParameter)
  REQUEST(QryRULEIntraParameter, QryRULEIntraParameter)
  REQUEST(QryRULEInterParameter, QryRULEInterParameter)
  REQUEST(QryInvestorProdRULEMargin, QryInvestorProdRULEMargin)
  REQUEST(QryInvestorPortfSetting, QryInvestorPortfSetting)
  REQUEST(QryInvestorInfoCommRec, QryInvestorInfoCommRec)

  // Read-only simulation fixtures. Account and position money is taken from
  // the same snapshots used by the ordinary queries, never from model rates.
  static constexpr Text modelProduct = "TEST";
  static constexpr Text modelOther = symbols[1];
  static constexpr int modelGroup = 1; // Numeric RULE CommodityGroupID.
  static constexpr int modelPortfolio = 1;

  template<class Row> static Row modelRow() {
    Row row{};
    if constexpr (requires { row.TradingDay; }) put(row.TradingDay, day);
    if constexpr (requires { row.ExchangeID; }) put(row.ExchangeID, exchange);
    if constexpr (requires { row.BrokerID; }) put(row.BrokerID, broker);
    if constexpr (requires { row.InvestorID; }) put(row.InvestorID, account);
    if constexpr (requires { row.HedgeFlag; }) row.HedgeFlag = THOST_FTDC_HF_Speculation;
    if constexpr (requires { row.ProductID; }) put(row.ProductID, modelProduct);
    if constexpr (requires { row.ProductGroupID; }) put(row.ProductGroupID, modelProduct);
    if constexpr (requires { row.CombProductID; }) put(row.CombProductID, spreadContract);
    if constexpr (requires { row.ProdFamilyCode; }) put(row.ProdFamilyCode, modelProduct);
    if constexpr (requires { row.PortfolioDefID; }) row.PortfolioDefID = modelPortfolio;
    if constexpr (requires { row.SpreadId; }) {
      row.SpreadId = 1;
      put(row.Leg1ProdFamilyCode, modelProduct);
      put(row.Leg2ProdFamilyCode, modelOther);
    }
    return row;
  }
  // SPMM uses a text CommodityGroupID while RULE uses an integer.
  static bool modelKey(int key, int field) { return !key || key == field; }
  template<std::size_t N, std::size_t M>
  static bool modelKey(const char (&key)[N], const char (&field)[M]) {
    return matches(readField(key), readField(field));
  }
  template<class Request, class Row>
  static bool modelMatches(const Request& r, const Row& row) {
    // Tests below are based on the request, so missing response fields are compile errors.
    if constexpr (requires { r.ExchangeID; })
      if (!modelKey(r.ExchangeID, row.ExchangeID)) return false;
    if constexpr (requires { r.InstrumentID; })
      if (!modelKey(r.InstrumentID, row.InstrumentID)) return false;
    if constexpr (requires { r.ProductID; })
      if (!modelKey(r.ProductID, row.ProductID)) return false;
    if constexpr (requires { r.ProductGroupID; })
      if (!modelKey(r.ProductGroupID, row.ProductGroupID)) return false;
    if constexpr (requires { r.CommodityID; })
      if (!modelKey(r.CommodityID, row.CommodityID)) return false;
    if constexpr (requires { r.CommodityGroupID; })
      if (!modelKey(r.CommodityGroupID, row.CommodityGroupID)) return false;
    if constexpr (requires { r.ProdFamilyCode; })
      if (!modelKey(r.ProdFamilyCode, row.ProdFamilyCode)) return false;
    if constexpr (requires { r.PortfolioDefID; })
      if (!modelKey(r.PortfolioDefID, row.PortfolioDefID)) return false;
    if constexpr (requires { r.HedgeFlag; })
      if (!modelKey(r.HedgeFlag, row.HedgeFlag)) return false;
    if constexpr (requires { r.CombProductID; })
      if (!modelKey(r.CombProductID, row.CombProductID)) return false;
    if constexpr (requires { r.CombInstrumentID; })
      if (!modelKey(r.CombInstrumentID, row.CombInstrumentID)) return false;
    if constexpr (requires { r.Leg1ProdFamilyCode; })
      if (!modelKey(r.Leg1ProdFamilyCode, row.Leg1ProdFamilyCode) ||
          !modelKey(r.Leg2ProdFamilyCode, row.Leg2ProdFamilyCode)) return false;
    if constexpr (requires { r.CombProduct1; })
      if (!modelKey(r.CombProduct1, row.CombProduct1) ||
          !modelKey(r.CombProduct2, row.CombProduct2)) return false;
    return true;
  }
  Error modelScope(const auto& r) const {
    if constexpr (requires { r.InvestorID; }) return scope(r);
    return sessionStatus();
  }
  void modelSingle(const auto& r, int id, auto callback, const auto& row) {
    respondOne(row, modelScope(r), modelMatches(r, row), callback, id);
  }
  template<class Row, std::size_t N>
  void modelMany(const auto& r, int id, auto callback, const std::array<Row, N>& rows,
                 std::size_t count = N) {
    const auto* receiver = spi;
    query(rows, [&](const auto& row) {
      return spi == receiver && &row < rows.data() + count && modelMatches(r, row);
    }, callback, modelScope(r), id);
  }

  void handle(CThostFtdcQryInvestorProductGroupMarginField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorProductGroupMarginField>();
    const auto a = accountSnapshot();
    const auto buy = positionSnapshot(0);
    const auto sell = positionSnapshot(1);
    put(row.InvestUnitID, "UNIT1");
    row.LongFrozenMargin = buy.FrozenMargin;
    row.ShortFrozenMargin = sell.FrozenMargin;
    row.FrozenMargin = a.FrozenMargin;
    row.LongUseMargin = buy.UseMargin;
    row.ShortUseMargin = sell.UseMargin;
    row.UseMargin = a.CurrMargin;
    row.LongExchMargin = buy.ExchangeMargin;
    row.ShortExchMargin = sell.ExchangeMargin;
    row.ExchMargin = a.ExchangeMargin;
    row.CloseProfit = a.CloseProfit;
    row.PositionProfit = a.PositionProfit;
    row.FrozenCommission = a.FrozenCommission;
    row.Commission = a.Commission;
    row.FrozenCash = a.FrozenCash;
    row.CashIn = a.CashIn;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorProductGroupMargin, row);
  }

  void handle(CThostFtdcQryRiskSettleInvstPositionField& r, int id) {
    std::array<CThostFtdcRiskSettleInvstPositionField, 2> rows{};
    std::size_t count = 0;
    for (int side = 0; side < 2; ++side) {
      const auto p = positionSnapshot(side);
      if (!p.Position && !p.FrozenMargin) continue;
      auto& row = rows[count++];
      row = modelRow<CThostFtdcRiskSettleInvstPositionField>();
      put(row.InstrumentID, readField(p.InstrumentID));
      put(row.InvestUnitID, readField(p.InvestUnitID));
      row.PosiDirection = p.PosiDirection;
      row.PositionDate = p.PositionDate;
      row.Position = p.Position;
      row.TodayPosition = p.TodayPosition;
      row.OpenVolume = p.OpenVolume;
      row.OpenAmount = p.OpenAmount;
      row.OpenCost = p.OpenCost;
      row.PositionCost = p.PositionCost;
      row.PositionProfit = p.PositionProfit;
      row.FrozenMargin = p.FrozenMargin;
      row.FrozenCommission = p.FrozenCommission;
      row.Commission = p.Commission;
      row.UseMargin = p.UseMargin;
      row.ExchangeMargin = p.ExchangeMargin;
      row.MarginRateByVolume = p.MarginRateByVolume;
      row.PreSettlementPrice = p.PreSettlementPrice;
      row.SettlementPrice = p.SettlementPrice;
    }
    modelMany(r, id, &CThostFtdcTraderSpi::OnRspQryRiskSettleInvstPosition, rows, count);
  }

  void handle(CThostFtdcQryRiskSettleProductStatusField& r, int id) {
    auto row = modelRow<CThostFtdcRiskSettleProductStatusField>();
    row.ProductStatus = THOST_FTDC_PS_tradeable;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryRiskSettleProductStatus, row);
  }

  void handle(CThostFtdcQrySPBMFutureParameterField& r, int id) {
    std::array<CThostFtdcSPBMFutureParameterField, 2> rows{};
    for (auto& row : rows) {
      row = modelRow<CThostFtdcSPBMFutureParameterField>();
      row.Cvf = 1;
      row.TimeRange = THOST_FTDC_ETR_USUAL;
      row.MarginRate = 0.10;
      row.LockRateX = row.AddOnLockRateX2 = 1;
      row.PreSettlementPrice = DBL_MAX;
    }
    put(rows[0].InstrumentID, instrument);
    put(rows[1].InstrumentID, modelOther);
    put(rows[1].ProdFamilyCode, modelOther);
    modelMany(r, id, &CThostFtdcTraderSpi::OnRspQrySPBMFutureParameter, rows);
  }

  void handle(CThostFtdcQrySPBMOptionParameterField& r, int id) {
    auto row = modelRow<CThostFtdcSPBMOptionParameterField>();
    put(row.InstrumentID, optionContract);
    row.Cvf = 1;
    row.DownPrice = 5;
    row.Delta = 0.50;
    row.SlimiDelta = 0.10;
    row.PreSettlementPrice = DBL_MAX;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQrySPBMOptionParameter, row);
  }

  void handle(CThostFtdcQrySPBMIntraParameterField& r, int id) {
    auto row = modelRow<CThostFtdcSPBMIntraParameterField>();
    row.IntraRateY = row.AddOnIntraRateY2 = 1;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQrySPBMIntraParameter, row);
  }

  void handle(CThostFtdcQrySPBMInterParameterField& r, int id) {
    auto row = modelRow<CThostFtdcSPBMInterParameterField>();
    row.InterRateZ = 1;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQrySPBMInterParameter, row);
  }

  void handle(CThostFtdcQrySPBMPortfDefinitionField& r, int id) {
    std::array rows{modelRow<CThostFtdcSPBMPortfDefinitionField>(),
                    modelRow<CThostFtdcSPBMPortfDefinitionField>()};
    put(rows[1].ProdFamilyCode, modelOther);
    // The definitions are queryable but no portfolio discount is enabled.
    rows[0].IsSPBM = rows[1].IsSPBM = 0;
    modelMany(r, id, &CThostFtdcTraderSpi::OnRspQrySPBMPortfDefinition, rows);
  }

  void handle(CThostFtdcQrySPBMInvestorPortfDefField& r, int id) {
    auto row = modelRow<CThostFtdcSPBMInvestorPortfDefField>();
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQrySPBMInvestorPortfDef, row);
  }

  void handle(CThostFtdcQryInvestorPortfMarginRatioField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorPortfMarginRatioField>();
    row.InvestorRange = THOST_FTDC_IR_Single;
    row.MarginRatio = 1;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorPortfMarginRatio, row);
  }

  void handle(CThostFtdcQryInvestorProdSPBMDetailField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorProdSPBMDetailField>();
    const auto a = accountSnapshot();
    row.BCollectingMargin = positionSnapshot(0).UseMargin;
    row.SCollectingMargin = positionSnapshot(1).UseMargin;
    row.SingleMargin = row.NetMargin = row.Margin = a.CurrMargin;
    row.ExchMargin = a.ExchangeMargin;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorProdSPBMDetail, row);
  }

  void handle(CThostFtdcQryInvestorCommoditySPMMMarginField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorCommoditySPMMMarginField>();
    const auto a = accountSnapshot();
    const auto buy = positionSnapshot(0);
    const auto sell = positionSnapshot(1);
    put(row.CommodityID, modelProduct);
    row.LongPosRisk = buy.UseMargin;
    row.ShortPosRisk = sell.UseMargin;
    row.LongOpenFrozenRisk = buy.FrozenMargin;
    row.ShortOpenFrozenRisk = sell.FrozenMargin;
    row.IntraCommodityRate = row.OptionDiscountRate = 1;
    row.MarginNoDiscount = row.NetRisk = a.CurrMargin + a.FrozenMargin;
    row.FrozenCommission = a.FrozenCommission;
    row.Commission = a.Commission;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorCommoditySPMMMargin, row);
  }

  void handle(CThostFtdcQryInvestorCommodityGroupSPMMMarginField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorCommodityGroupSPMMMarginField>();
    const auto a = accountSnapshot();
    const auto buy = positionSnapshot(0);
    const auto sell = positionSnapshot(1);
    put(row.CommodityGroupID, modelProduct);
    row.LongRisk = buy.UseMargin + buy.FrozenMargin;
    row.ShortRisk = sell.UseMargin + sell.FrozenMargin;
    row.InterCommodityRate = row.MiniMarginRatio = row.AdjustRatio = 1;
    row.MarginNoDiscount = row.InvestorMargin = a.CurrMargin + a.FrozenMargin;
    row.ExchMargin = a.ExchangeMargin + a.FrozenMargin;
    row.FrozenCommission = a.FrozenCommission;
    row.Commission = a.Commission;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorCommodityGroupSPMMMargin, row);
  }

  void handle(CThostFtdcQrySPMMInstParamField& r, int id) {
    std::array<CThostFtdcSPMMInstParamField, 3> rows{};
    for (auto& row : rows) {
      row = modelRow<CThostFtdcSPMMInstParamField>();
      row.InstMarginCalID = THOST_FTDC_IMID_BothSide;
      put(row.CommodityID, modelProduct);
      put(row.CommodityGroupID, modelProduct);
    }
    put(rows[0].InstrumentID, instrument);
    put(rows[1].InstrumentID, modelOther);
    put(rows[2].InstrumentID, optionContract);
    modelMany(r, id, &CThostFtdcTraderSpi::OnRspQrySPMMInstParam, rows);
  }

  void handle(CThostFtdcQrySPMMProductParamField& r, int id) {
    auto row = modelRow<CThostFtdcSPMMProductParamField>();
    put(row.CommodityID, modelProduct);
    put(row.CommodityGroupID, modelProduct);
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQrySPMMProductParam, row);
  }

  void handle(CThostFtdcQrySPBMAddOnInterParameterField& r, int id) {
    auto row = modelRow<CThostFtdcSPBMAddOnInterParameterField>();
    row.AddOnInterRateZ2 = 1;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQrySPBMAddOnInterParameter, row);
  }

  void handle(CThostFtdcQryRCAMSCombProductInfoField& r, int id) {
    auto row = modelRow<CThostFtdcRCAMSCombProductInfoField>();
    // Product, group and combination codes are bound in modelRow().
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryRCAMSCombProductInfo, row);
  }

  void handle(CThostFtdcQryRCAMSInstrParameterField& r, int id) {
    auto row = modelRow<CThostFtdcRCAMSInstrParameterField>();
    row.HedgeRate = 1;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryRCAMSInstrParameter, row);
  }

  void handle(CThostFtdcQryRCAMSIntraParameterField& r, int id) {
    auto row = modelRow<CThostFtdcRCAMSIntraParameterField>();
    row.HedgeRate = 1;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryRCAMSIntraParameter, row);
  }

  void handle(CThostFtdcQryRCAMSInterParameterField& r, int id) {
    auto row = modelRow<CThostFtdcRCAMSInterParameterField>();
    row.Priority = 1;
    put(row.CombProduct1, spreadContract);
    put(row.CombProduct2, modelOther);
    row.CreditRate = 0;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryRCAMSInterParameter, row);
  }

  void handle(CThostFtdcQryRCAMSShortOptAdjustParamField& r, int id) {
    auto row = modelRow<CThostFtdcRCAMSShortOptAdjustParamField>();
    row.AdjustValue = 0;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryRCAMSShortOptAdjustParam, row);
  }

  void handle(CThostFtdcQryRCAMSInvestorCombPositionField& r, int id) {
    std::array<CThostFtdcRCAMSInvestorCombPositionField, 4> rows{};
    std::size_t count = 0;
    for (bool sell : {false, true}) {
      const int lots = combinedLots(sell);
      if (lots <= 0) continue;
      for (const auto& leg : legs()) {
        auto& row = rows[count++];
        row = modelRow<CThostFtdcRCAMSInvestorCombPositionField>();
        put(row.InstrumentID, readField(leg.LegInstrumentID));
        put(row.CombInstrumentID, readField(leg.CombInstrumentID));
        put(row.ExchangeInstID, readField(leg.CombInstrumentID));
        const bool shortLeg = sell != (leg.Direction == THOST_FTDC_D_Sell);
        row.PosiDirection = shortLeg ? THOST_FTDC_PD_Short : THOST_FTDC_PD_Long;
        row.LegID = leg.LegID;
        row.TotalAmt = lots * leg.LegMultiple;
        // No exchange or investor margin allocation exists at leg granularity.
        row.ExchMargin = row.Margin = DBL_MAX;
      }
    }
    modelMany(r, id, &CThostFtdcTraderSpi::OnRspQryRCAMSInvestorCombPosition, rows, count);
  }

  void handle(CThostFtdcQryInvestorProdRCAMSMarginField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorProdRCAMSMarginField>();
    const auto a = accountSnapshot();
    row.BPosRisk = positionSnapshot(0).UseMargin;
    row.SPosRisk = positionSnapshot(1).UseMargin;
    row.RiskBeforeDiscount = row.NetRisk = row.UseMargin = a.CurrMargin;
    row.OpenFrozenMargin = row.UseFrozenMargin = a.FrozenMargin;
    row.ExchMargin = a.ExchangeMargin;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorProdRCAMSMargin, row);
  }

  void handle(CThostFtdcQryRULEInstrParameterField& r, int id) {
    std::array<CThostFtdcRULEInstrParameterField, 2> rows{};
    for (auto& row : rows) {
      row = modelRow<CThostFtdcRULEInstrParameterField>();
      row.InstrumentClass = THOST_FTDC_EIC_Usual;
      row.CommodityGroupID = modelGroup;
      row.BSpecRatio = row.SSpecRatio = row.BHedgeRatio = row.SHedgeRatio = 1;
      put(row.StdInstrumentID, instrument);
    }
    put(rows[0].InstrumentID, instrument);
    put(rows[1].InstrumentID, modelOther);
    modelMany(r, id, &CThostFtdcTraderSpi::OnRspQryRULEInstrParameter, rows);
  }

  void handle(CThostFtdcQryRULEIntraParameterField& r, int id) {
    auto row = modelRow<CThostFtdcRULEIntraParameterField>();
    put(row.StdInstrumentID, instrument);
    row.StdInstrMargin = marginPerLot;
    row.UsualIntraRate = row.DeliveryIntraRate = 1;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryRULEIntraParameter, row);
  }

  void handle(CThostFtdcQryRULEInterParameterField& r, int id) {
    auto row = modelRow<CThostFtdcRULEInterParameterField>();
    row.CommodityGroupID = modelGroup;
    put(row.CommodityGroupName, modelProduct);
    row.InterRate = 1;
    row.Leg1PropFactor = row.Leg2PropFactor = 1;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryRULEInterParameter, row);
  }

  void handle(CThostFtdcQryInvestorProdRULEMarginField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorProdRULEMarginField>();
    const auto a = accountSnapshot();
    const auto buy = positionSnapshot(0);
    const auto sell = positionSnapshot(1);
    row.InstrumentClass = THOST_FTDC_EIC_Usual;
    row.CommodityGroupID = modelGroup;
    row.BStdPosition = buy.Position;
    row.SStdPosition = sell.Position;
    row.BStdOpenFrozen = buy.FrozenMargin / marginPerLot;
    row.SStdOpenFrozen = sell.FrozenMargin / marginPerLot;
    row.NetStdPosition = row.SingleStdPosition = buy.Position + sell.Position;
    row.SingleMargin = row.Margin = a.CurrMargin;
    row.ExchMargin = a.ExchangeMargin;
    row.OpenFrozenMargin = row.FrozenMargin = a.FrozenMargin;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorProdRULEMargin, row);
  }

  void handle(CThostFtdcQryInvestorPortfSettingField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorPortfSettingField>();
    row.UsePortf = 0;
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorPortfSetting, row);
  }

  void handle(CThostFtdcQryInvestorInfoCommRecField& r, int id) {
    auto row = modelRow<CThostFtdcInvestorInfoCommRecField>();
    put(row.InstrumentID, instrument);
    for (const auto& o : orders) {
      if (readField(o.InstrumentID) != instrument) continue;
      ++row.OrderCount;
      if (o.OrderStatus == THOST_FTDC_OST_Canceled ||
          o.OrderSubmitStatus == THOST_FTDC_OSS_CancelSubmitted) ++row.OrderActionCount;
    }
    row.InfoCnt = row.OrderCount + row.OrderActionCount;
    row.InfoComm = 0; // No message fee in the offline account.
    modelSingle(r, id, &CThostFtdcTraderSpi::OnRspQryInvestorInfoCommRec, row);
  }
