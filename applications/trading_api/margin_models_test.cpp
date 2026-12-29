// Standalone C++17 consumer. Include no GTrader implementation headers.
#include <ThostFtdcTraderApi.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cfloat>
#include <chrono>
#include <cstring>
#include <future>

namespace {
using Info = CThostFtdcRspInfoField;
bool same(const char* a, const char* b) { return std::strcmp(a, b) == 0; }

template<class T> T investor() {
  T r{};
  std::strcpy(r.BrokerID, "9999");
  std::strcpy(r.InvestorID, "10");
  return r;
}

struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;
  int next = 1, count{};
  CThostFtdcTradingAccountField funds{};

  // The simulator serializes these requests. Check IDs, row counts, errors
  // and the final packet independently for every supported response type.
  void check(int expected, const void* row, Info* e, int id, bool last, int rows = 1, bool error = false) {
    assert(id == expected && id == next && e && bool(e->ErrorID) == error);
    assert(bool(row) == (rows != 0));
    if (row) ++count;
    assert(last == (count == rows));
    if (last) { count = 0; ++next; }
  }
  void OnFrontConnected() override {
    CThostFtdcQryRiskSettleProductStatusField status{};
    assert(api->ReqQryRiskSettleProductStatus(&status, 1) == 0);
    CThostFtdcReqUserLoginField r{};
    std::strcpy(r.BrokerID, "9999");
    std::strcpy(r.UserID, "10");
    assert(api->ReqUserLogin(&r, 2) == 0);
  }
  void insert(bool sell) {
    auto r = investor<CThostFtdcInputOrderField>();
    std::strcpy(r.InstrumentID, "TEST99");
    std::strcpy(r.OrderRef, sell ? "000043" : "000042");
    r.Direction = sell ? THOST_FTDC_D_Sell : THOST_FTDC_D_Buy;
    r.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    r.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
    r.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    r.LimitPrice = sell ? 105 : 100;
    r.VolumeTotalOriginal = sell ? 2 : 3;
    r.TimeCondition = THOST_FTDC_TC_GFD;
    r.VolumeCondition = THOST_FTDC_VC_AV;
    r.MinVolume = 1;
    r.ContingentCondition = THOST_FTDC_CC_Immediately;
    r.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
    assert(api->ReqOrderInsert(&r, sell ? 102 : 101) == 0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, Info* e, int id, bool last) override {
    check(2, r, e, id, last);
    auto group = investor<CThostFtdcQryInvestorProductGroupMarginField>();
    std::strcpy(group.InvestorID, "11");
    assert(api->ReqQryInvestorProductGroupMargin(&group, 3) == 0);
    std::strcpy(group.InvestorID, "10");
    std::strcpy(group.InvestUnitID, "UNIT2");
    assert(api->ReqQryInvestorProductGroupMargin(&group, 4) == 0);
    auto pos = investor<CThostFtdcQryRiskSettleInvstPositionField>();
    assert(api->ReqQryRiskSettleInvstPosition(&pos, 5) == 0);
    CThostFtdcQrySPBMFutureParameterField future{};
    std::strcpy(future.ExchangeID, "OTHER");
    assert(api->ReqQrySPBMFutureParameter(&future, 6) == 0);
    CThostFtdcQrySPBMPortfDefinitionField def{};
    def.PortfolioDefID = 99;
    assert(api->ReqQrySPBMPortfDefinition(&def, 7) == 0);
    CThostFtdcQryRULEInterParameterField inter{};
    inter.CommodityGroupID = 2;
    assert(api->ReqQryRULEInterParameter(&inter, 8) == 0);
    CThostFtdcQrySPBMInterParameterField pair{};
    std::strcpy(pair.Leg2ProdFamilyCode, "OTHER");
    assert(api->ReqQrySPBMInterParameter(&pair, 9) == 0);

    insert(false);
    insert(true);
    auto a = investor<CThostFtdcQryTradingAccountField>();
    assert(api->ReqQryTradingAccount(&a, 10) == 0);
    requestModels();
  }
  void OnRspQryTradingAccount(CThostFtdcTradingAccountField* r, Info* e, int id, bool last) override {
    check(10, r, e, id, last);
    assert(r->CurrMargin == 2000 && r->FrozenMargin == 3000 && r->PositionProfit == 5);
    assert(r->Commission == 2 && r->FrozenCommission == 3);
    funds = *r;
  }
  void requestModels() {
    auto q11 = investor<CThostFtdcQryInvestorProductGroupMarginField>();
    std::strcpy(q11.InvestUnitID, "UNIT1");
    std::strcpy(q11.ProductGroupID, "TEST");
    assert(api->ReqQryInvestorProductGroupMargin(&q11, 11) == 0);
    auto q12 = investor<CThostFtdcQryRiskSettleInvstPositionField>();
    std::strcpy(q12.InstrumentID, "TEST99");
    assert(api->ReqQryRiskSettleInvstPosition(&q12, 12) == 0);
    CThostFtdcQryRiskSettleProductStatusField q13{};
    assert(api->ReqQryRiskSettleProductStatus(&q13, 13) == 0);
    CThostFtdcQrySPBMFutureParameterField q14{};
    assert(api->ReqQrySPBMFutureParameter(&q14, 14) == 0);
    CThostFtdcQrySPBMOptionParameterField q15{};
    std::strcpy(q15.InstrumentID, "TEST99-C-100");
    assert(api->ReqQrySPBMOptionParameter(&q15, 15) == 0);
    CThostFtdcQrySPBMIntraParameterField q16{};
    assert(api->ReqQrySPBMIntraParameter(&q16, 16) == 0);
    CThostFtdcQrySPBMInterParameterField q17{};
    assert(api->ReqQrySPBMInterParameter(&q17, 17) == 0);
    CThostFtdcQrySPBMPortfDefinitionField q18{};
    std::strcpy(q18.ProdFamilyCode, "TEST");
    assert(api->ReqQrySPBMPortfDefinition(&q18, 18) == 0);
    auto q19 = investor<CThostFtdcQrySPBMInvestorPortfDefField>();
    assert(api->ReqQrySPBMInvestorPortfDef(&q19, 19) == 0);
    auto q20 = investor<CThostFtdcQryInvestorPortfMarginRatioField>();
    assert(api->ReqQryInvestorPortfMarginRatio(&q20, 20) == 0);
    auto q21 = investor<CThostFtdcQryInvestorProdSPBMDetailField>();
    assert(api->ReqQryInvestorProdSPBMDetail(&q21, 21) == 0);
    auto q22 = investor<CThostFtdcQryInvestorCommoditySPMMMarginField>();
    std::strcpy(q22.CommodityID, "TEST");
    assert(api->ReqQryInvestorCommoditySPMMMargin(&q22, 22) == 0);
    auto q23 = investor<CThostFtdcQryInvestorCommodityGroupSPMMMarginField>();
    std::strcpy(q23.CommodityGroupID, "TEST");
    assert(api->ReqQryInvestorCommodityGroupSPMMMargin(&q23, 23) == 0);
    CThostFtdcQrySPMMInstParamField q24{};
    std::strcpy(q24.InstrumentID, "TEST98");
    assert(api->ReqQrySPMMInstParam(&q24, 24) == 0);
    CThostFtdcQrySPMMProductParamField q25{};
    assert(api->ReqQrySPMMProductParam(&q25, 25) == 0);
    CThostFtdcQrySPBMAddOnInterParameterField q26{};
    std::strcpy(q26.Leg1ProdFamilyCode, "TEST");
    std::strcpy(q26.Leg2ProdFamilyCode, "TEST98");
    assert(api->ReqQrySPBMAddOnInterParameter(&q26, 26) == 0);
    CThostFtdcQryRCAMSCombProductInfoField q27{};
    assert(api->ReqQryRCAMSCombProductInfo(&q27, 27) == 0);
    CThostFtdcQryRCAMSInstrParameterField q28{};
    assert(api->ReqQryRCAMSInstrParameter(&q28, 28) == 0);
    CThostFtdcQryRCAMSIntraParameterField q29{};
    std::strcpy(q29.CombProductID, "TEST-SPD");
    assert(api->ReqQryRCAMSIntraParameter(&q29, 29) == 0);
    CThostFtdcQryRCAMSInterParameterField q30{};
    std::strcpy(q30.CombProduct1, "TEST-SPD");
    assert(api->ReqQryRCAMSInterParameter(&q30, 30) == 0);
    CThostFtdcQryRCAMSShortOptAdjustParamField q31{};
    assert(api->ReqQryRCAMSShortOptAdjustParam(&q31, 31) == 0);
    auto q32 = investor<CThostFtdcQryRCAMSInvestorCombPositionField>();
    std::strcpy(q32.CombInstrumentID, "TEST-SPD");
    assert(api->ReqQryRCAMSInvestorCombPosition(&q32, 32) == 0);
    auto q33 = investor<CThostFtdcQryInvestorProdRCAMSMarginField>();
    std::strcpy(q33.ProductGroupID, "TEST");
    assert(api->ReqQryInvestorProdRCAMSMargin(&q33, 33) == 0);
    CThostFtdcQryRULEInstrParameterField q34{};
    assert(api->ReqQryRULEInstrParameter(&q34, 34) == 0);
    CThostFtdcQryRULEIntraParameterField q35{};
    assert(api->ReqQryRULEIntraParameter(&q35, 35) == 0);
    CThostFtdcQryRULEInterParameterField q36{};
    assert(api->ReqQryRULEInterParameter(&q36, 36) == 0);
    auto q37 = investor<CThostFtdcQryInvestorProdRULEMarginField>();
    q37.CommodityGroupID = 1;
    assert(api->ReqQryInvestorProdRULEMargin(&q37, 37) == 0);
    auto q38 = investor<CThostFtdcQryInvestorPortfSettingField>();
    assert(api->ReqQryInvestorPortfSetting(&q38, 38) == 0);
    auto q39 = investor<CThostFtdcQryInvestorInfoCommRecField>();
    std::strcpy(q39.InstrumentID, "TEST99");
    assert(api->ReqQryInvestorInfoCommRec(&q39, 39) == 0);
  }
  void OnRspQryInvestorProductGroupMargin(CThostFtdcInvestorProductGroupMarginField* r,
      Info* e, int id, bool last) override {
    if (id == 3) return check(3, r, e, id, last, 0, true);
    if (id == 4) return check(4, r, e, id, last, 0, true);
    check(id == 11 ? 11 : 45, r, e, id, last);
    assert(same(r->InvestUnitID, "UNIT1") && same(r->ProductGroupID, "TEST"));
    assert(r->UseMargin == funds.CurrMargin && r->ExchMargin == funds.ExchangeMargin);
    assert(r->LongUseMargin == 1000 && r->ShortUseMargin == 1000);
    assert(r->LongFrozenMargin == 2000 && r->ShortFrozenMargin == 1000);
    assert(r->FrozenMargin == funds.FrozenMargin && r->PositionProfit == funds.PositionProfit);
    assert(r->FrozenCommission == funds.FrozenCommission && r->Commission == funds.Commission);
    if (id == 45) done.set_value();
  }
  void OnRspQryRiskSettleInvstPosition(CThostFtdcRiskSettleInvstPositionField* r,
      Info* e, int id, bool last) override {
    if (id == 5) return check(5, r, e, id, last, 0);
    check(12, r, e, id, last, 2);
    assert(r->Position == 1 && r->UseMargin == 1000 && r->SettlementPrice == DBL_MAX);
    assert(r->PosiDirection == (last ? THOST_FTDC_PD_Short : THOST_FTDC_PD_Long));
    assert(r->FrozenMargin == (last ? 1000 : 2000) && r->FrozenCommission == (last ? 1 : 2));
    assert(r->PositionProfit == (last ? 0 : 5) && r->OpenCost == (last ? 105 : 100));
  }
  void OnRspQryRiskSettleProductStatus(CThostFtdcRiskSettleProductStatusField* r,
      Info* e, int id, bool last) override {
    if (id == 1) return check(1, r, e, id, last, 0, true);
    check(13, r, e, id, last, 1);
    assert(same(r->ProductID, "TEST") && r->ProductStatus == THOST_FTDC_PS_tradeable);
  }
  void OnRspQrySPBMFutureParameter(CThostFtdcSPBMFutureParameterField* r,
      Info* e, int id, bool last) override {
    if (id == 6) return check(6, r, e, id, last, 0);
    check(14, r, e, id, last, 2);
    assert(same(r->InstrumentID, last ? "TEST98" : "TEST99"));
    assert(r->Cvf == 1 && r->MarginRate > 0 && r->PreSettlementPrice == DBL_MAX);
  }
  void OnRspQrySPBMOptionParameter(CThostFtdcSPBMOptionParameterField* r,
      Info* e, int id, bool last) override {
    check(15, r, e, id, last, 1);
    assert(same(r->InstrumentID, "TEST99-C-100") && r->Cvf == 1 && r->Delta == 0.5);
  }
  void OnRspQrySPBMIntraParameter(CThostFtdcSPBMIntraParameterField* r,
      Info* e, int id, bool last) override {
    check(16, r, e, id, last, 1);
    assert(same(r->ProdFamilyCode, "TEST") && r->IntraRateY == 1);
  }
  void OnRspQrySPBMInterParameter(CThostFtdcSPBMInterParameterField* r,
      Info* e, int id, bool last) override {
    if (id == 9) return check(9, r, e, id, last, 0);
    check(17, r, e, id, last, 1);
    assert(same(r->Leg1ProdFamilyCode, "TEST") && same(r->Leg2ProdFamilyCode, "TEST98"));
  }
  void OnRspQrySPBMPortfDefinition(CThostFtdcSPBMPortfDefinitionField* r,
      Info* e, int id, bool last) override {
    if (id == 7) return check(7, r, e, id, last, 0);
    check(18, r, e, id, last, 1);
    assert(r->PortfolioDefID == 1 && same(r->ProdFamilyCode, "TEST") && !r->IsSPBM);
  }
  void OnRspQrySPBMInvestorPortfDef(CThostFtdcSPBMInvestorPortfDefField* r,
      Info* e, int id, bool last) override {
    check(19, r, e, id, last, 1);
    assert(r->PortfolioDefID == 1 && same(r->InvestorID, "10"));
  }
  void OnRspQryInvestorPortfMarginRatio(CThostFtdcInvestorPortfMarginRatioField* r,
      Info* e, int id, bool last) override {
    check(20, r, e, id, last, 1);
    assert(r->MarginRatio == 1 && same(r->ProductGroupID, "TEST"));
  }
  void OnRspQryInvestorProdSPBMDetail(CThostFtdcInvestorProdSPBMDetailField* r,
      Info* e, int id, bool last) override {
    check(21, r, e, id, last, 1);
    assert(r->Margin == funds.CurrMargin && r->ExchMargin == funds.ExchangeMargin);
    assert(r->BCollectingMargin == 1000 && r->SCollectingMargin == 1000);
  }
  void OnRspQryInvestorCommoditySPMMMargin(CThostFtdcInvestorCommoditySPMMMarginField* r,
      Info* e, int id, bool last) override {
    check(22, r, e, id, last, 1);
    assert(r->LongPosRisk == 1000 && r->ShortPosRisk == 1000);
    assert(r->LongOpenFrozenRisk == 2000 && r->ShortOpenFrozenRisk == 1000);
    assert(r->NetRisk == funds.CurrMargin + funds.FrozenMargin && r->Commission == funds.Commission);
  }
  void OnRspQryInvestorCommodityGroupSPMMMargin(CThostFtdcInvestorCommodityGroupSPMMMarginField* r,
      Info* e, int id, bool last) override {
    check(23, r, e, id, last, 1);
    assert(r->InvestorMargin == funds.CurrMargin + funds.FrozenMargin);
    assert(r->LongRisk == 3000 && r->ShortRisk == 2000 && r->FrozenCommission == funds.FrozenCommission);
  }
  void OnRspQrySPMMInstParam(CThostFtdcSPMMInstParamField* r,
      Info* e, int id, bool last) override {
    check(24, r, e, id, last, 1);
    assert(same(r->InstrumentID, "TEST98") && r->InstMarginCalID == THOST_FTDC_IMID_BothSide);
  }
  void OnRspQrySPMMProductParam(CThostFtdcSPMMProductParamField* r,
      Info* e, int id, bool last) override {
    check(25, r, e, id, last, 1);
    assert(same(r->CommodityID, "TEST") && same(r->CommodityGroupID, "TEST"));
  }
  void OnRspQrySPBMAddOnInterParameter(CThostFtdcSPBMAddOnInterParameterField* r,
      Info* e, int id, bool last) override {
    check(26, r, e, id, last, 1);
    assert(r->SpreadId == 1 && r->AddOnInterRateZ2 == 1);
  }
  void OnRspQryRCAMSCombProductInfo(CThostFtdcRCAMSCombProductInfoField* r,
      Info* e, int id, bool last) override {
    check(27, r, e, id, last, 1);
    assert(same(r->CombProductID, "TEST-SPD") && same(r->ProductGroupID, "TEST"));
  }
  void OnRspQryRCAMSInstrParameter(CThostFtdcRCAMSInstrParameterField* r,
      Info* e, int id, bool last) override {
    check(28, r, e, id, last, 1);
    assert(same(r->ProductID, "TEST") && r->HedgeRate == 1);
  }
  void OnRspQryRCAMSIntraParameter(CThostFtdcRCAMSIntraParameterField* r,
      Info* e, int id, bool last) override {
    check(29, r, e, id, last, 1);
    assert(same(r->CombProductID, "TEST-SPD") && r->HedgeRate == 1);
  }
  void OnRspQryRCAMSInterParameter(CThostFtdcRCAMSInterParameterField* r,
      Info* e, int id, bool last) override {
    check(30, r, e, id, last, 1);
    assert(r->Priority == 1 && r->CreditRate == 0 && same(r->CombProduct2, "TEST98"));
  }
  void OnRspQryRCAMSShortOptAdjustParam(CThostFtdcRCAMSShortOptAdjustParamField* r,
      Info* e, int id, bool last) override {
    check(31, r, e, id, last, 1);
    assert(r->HedgeFlag == THOST_FTDC_HF_Speculation && r->AdjustValue == 0);
  }
  void OnRspQryRCAMSInvestorCombPosition(CThostFtdcRCAMSInvestorCombPositionField* r,
      Info* e, int id, bool last) override {
    // Independent long and short orders and a fully unwound combination have no legs.
    if (id == 32 || id == 44) return check(id, r, e, id, last, 0);
    if (id == 41) check(41, r, e, id, last, 2);
    else check(42, r, e, id, last, 1);
    const bool second = last;
    assert(same(r->CombInstrumentID, "TEST-SPD") && r->TotalAmt == 2);
    assert(same(r->InstrumentID, second ? "TEST98" : "TEST99") && r->LegID == (second ? 2 : 1));
    assert(r->PosiDirection == (second ? THOST_FTDC_PD_Short : THOST_FTDC_PD_Long));
    assert(r->Margin == DBL_MAX && r->ExchMargin == DBL_MAX);
    r->TotalAmt = 0; // The filtered repeat must return an independent copy.
  }
  void OnRspQryInvestorProdRCAMSMargin(CThostFtdcInvestorProdRCAMSMarginField* r,
      Info* e, int id, bool last) override {
    check(33, r, e, id, last, 1);
    assert(r->UseMargin == funds.CurrMargin && r->UseFrozenMargin == funds.FrozenMargin);
    assert(r->BPosRisk == 1000 && r->SPosRisk == 1000 && r->OpenFrozenMargin == 3000);
  }
  void OnRspQryRULEInstrParameter(CThostFtdcRULEInstrParameterField* r,
      Info* e, int id, bool last) override {
    check(34, r, e, id, last, 2);
    assert(same(r->InstrumentID, last ? "TEST98" : "TEST99") && same(r->StdInstrumentID, "TEST99"));
  }
  void OnRspQryRULEIntraParameter(CThostFtdcRULEIntraParameterField* r,
      Info* e, int id, bool last) override {
    check(35, r, e, id, last, 1);
    assert(r->StdInstrMargin == 1000 && same(r->StdInstrumentID, "TEST99"));
  }
  void OnRspQryRULEInterParameter(CThostFtdcRULEInterParameterField* r,
      Info* e, int id, bool last) override {
    if (id == 8) return check(8, r, e, id, last, 0);
    check(36, r, e, id, last, 1);
    assert(r->CommodityGroupID == 1 && r->Leg1PropFactor == 1 && r->Leg2PropFactor == 1);
  }
  void OnRspQryInvestorProdRULEMargin(CThostFtdcInvestorProdRULEMarginField* r,
      Info* e, int id, bool last) override {
    check(37, r, e, id, last, 1);
    assert(r->BStdPosition == 1 && r->SStdPosition == 1);
    assert(r->BStdOpenFrozen == 2 && r->SStdOpenFrozen == 1);
    assert(r->Margin == funds.CurrMargin && r->FrozenMargin == funds.FrozenMargin);
  }
  void OnRspQryInvestorPortfSetting(CThostFtdcInvestorPortfSettingField* r,
      Info* e, int id, bool last) override {
    check(38, r, e, id, last, 1);
    assert(!r->UsePortf && r->HedgeFlag == THOST_FTDC_HF_Speculation);
  }
  void OnRspQryInvestorInfoCommRec(CThostFtdcInvestorInfoCommRecField* r,
      Info* e, int id, bool last) override {
    check(39, r, e, id, last, 1);
    assert(r->OrderCount == 2 && !r->OrderActionCount && r->InfoCnt == 2 && r->InfoComm == 0);
    auto action = investor<CThostFtdcInputCombActionField>();
    std::strcpy(action.InstrumentID, "TEST-SPD");
    std::strcpy(action.CombActionRef, "44");
    action.Direction = THOST_FTDC_D_Buy;
    action.CombDirection = THOST_FTDC_CMDR_Comb;
    action.Volume = 2;
    action.HedgeFlag = THOST_FTDC_HF_Speculation;
    assert(api->ReqCombActionInsert(&action, 40) == 0);
    auto query = investor<CThostFtdcQryRCAMSInvestorCombPositionField>();
    std::strcpy(query.CombInstrumentID, "TEST-SPD");
    assert(api->ReqQryRCAMSInvestorCombPosition(&query, 41) == 0);
    std::strcpy(query.InstrumentID, "TEST98");
    assert(api->ReqQryRCAMSInvestorCombPosition(&query, 42) == 0);
    std::strcpy(action.CombActionRef, "45");
    action.CombDirection = THOST_FTDC_CMDR_UnComb;
    assert(api->ReqCombActionInsert(&action, 43) == 0);
    query.InstrumentID[0] = 0;
    assert(api->ReqQryRCAMSInvestorCombPosition(&query, 44) == 0);
    auto group = investor<CThostFtdcQryInvestorProductGroupMarginField>();
    assert(api->ReqQryInvestorProductGroupMargin(&group, 45) == 0);
  }
  void OnRspCombActionInsert(CThostFtdcInputCombActionField* r, Info* e, int id, bool last) override {
    check(id == 40 ? 40 : 43, r, e, id, last);
  }

};
} // namespace

int main() {
  Client client;
  auto* api = client.api;
  auto done = client.done.get_future();
  char front[] = "sim://partial";
  api->RegisterSpi(&client);
  api->RegisterFront(front);
  api->SubscribePrivateTopic(THOST_TERT_QUICK);
  api->Init();
  const auto status = done.wait_for(std::chrono::seconds(5));
  api->RegisterSpi(nullptr);
  api->Release();
  return status == std::future_status::ready ? 0 : 1;
}
