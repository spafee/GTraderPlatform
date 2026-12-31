// Stable field order shared by 6.7.10–13. Login carries simulation identity only.
  void row(CThostFtdcRspInfoField& r) {
    fields(r.ErrorID, r.ErrorMsg);
  }
  void row(CThostFtdcReqUserLoginField& r) {
    fields(r.TradingDay, r.BrokerID, r.UserID);
  }
  void row(CThostFtdcUserLogoutField& r) {
    fields(r.BrokerID, r.UserID);
  }
  void row(CThostFtdcRspUserLoginField& r) {
    fields(r.TradingDay, r.LoginTime, r.BrokerID, r.UserID, r.SystemName, r.FrontID, r.SessionID,
           r.MaxOrderRef, r.SHFETime, r.DCETime, r.CZCETime, r.FFEXTime, r.INETime, r.SysVersion,
           r.GFEXTime, r.LoginDRIdentityID, r.UserDRIdentityID);
  }
  void row(CThostFtdcInputOrderField& r) {
    fields(r.BrokerID, r.InvestorID, r.OrderRef, r.UserID, r.OrderPriceType, r.Direction,
           r.CombOffsetFlag, r.CombHedgeFlag, r.LimitPrice, r.VolumeTotalOriginal, r.TimeCondition,
           r.GTDDate, r.VolumeCondition, r.MinVolume, r.ContingentCondition, r.StopPrice,
           r.ForceCloseReason, r.IsAutoSuspend, r.BusinessUnit, r.RequestID, r.UserForceClose,
           r.IsSwapOrder, r.ExchangeID, r.InvestUnitID, r.AccountID, r.CurrencyID, r.ClientID,
           r.InstrumentID, r.OrderMemo, r.SessionReqSeq);
  }
  void row(CThostFtdcInputOrderActionField& r) {
    fields(r.BrokerID, r.InvestorID, r.OrderActionRef, r.OrderRef, r.RequestID, r.FrontID,
           r.SessionID, r.ExchangeID, r.OrderSysID, r.ActionFlag, r.LimitPrice, r.VolumeChange,
           r.UserID, r.InvestUnitID, r.InstrumentID, r.OrderMemo, r.SessionReqSeq);
  }
  void row(CThostFtdcOrderField& r) {
    fields(r.BrokerID, r.InvestorID, r.OrderRef, r.UserID, r.OrderPriceType, r.Direction,
           r.CombOffsetFlag, r.CombHedgeFlag, r.LimitPrice, r.VolumeTotalOriginal, r.TimeCondition,
           r.GTDDate, r.VolumeCondition, r.MinVolume, r.ContingentCondition, r.StopPrice,
           r.ForceCloseReason, r.IsAutoSuspend, r.BusinessUnit, r.RequestID, r.OrderLocalID,
           r.ExchangeID, r.ParticipantID, r.ClientID, r.TraderID, r.InstallID, r.OrderSubmitStatus,
           r.NotifySequence, r.TradingDay, r.SettlementID, r.OrderSysID, r.OrderSource,
           r.OrderStatus, r.OrderType, r.VolumeTraded, r.VolumeTotal, r.InsertDate, r.InsertTime,
           r.ActiveTime, r.SuspendTime, r.UpdateTime, r.CancelTime, r.ActiveTraderID,
           r.ClearingPartID, r.SequenceNo, r.FrontID, r.SessionID, r.UserProductInfo, r.StatusMsg,
           r.UserForceClose, r.ActiveUserID, r.BrokerOrderSeq, r.RelativeOrderSysID,
           r.ZCETotalTradedVolume, r.IsSwapOrder, r.BranchID, r.InvestUnitID, r.AccountID,
           r.CurrencyID, r.InstrumentID, r.ExchangeInstID, r.OrderMemo, r.SessionReqSeq);
  }
  void row(CThostFtdcTradeField& r) {
    fields(r.BrokerID, r.InvestorID, r.OrderRef, r.UserID, r.ExchangeID, r.TradeID, r.Direction,
           r.OrderSysID, r.ParticipantID, r.ClientID, r.TradingRole, r.OffsetFlag, r.HedgeFlag,
           r.Price, r.Volume, r.TradeDate, r.TradeTime, r.TradeType, r.PriceSource, r.TraderID,
           r.OrderLocalID, r.ClearingPartID, r.BusinessUnit, r.SequenceNo, r.TradingDay,
           r.SettlementID, r.BrokerOrderSeq, r.TradeSource, r.InvestUnitID, r.InstrumentID,
           r.ExchangeInstID);
  }
  void row(CThostFtdcTradingAccountField& r) {
    fields(r.BrokerID, r.AccountID, r.PreMortgage, r.PreCredit, r.PreDeposit, r.PreBalance,
           r.PreMargin, r.InterestBase, r.Interest, r.Deposit, r.Withdraw, r.FrozenMargin,
           r.FrozenCash, r.FrozenCommission, r.CurrMargin, r.CashIn, r.Commission, r.CloseProfit,
           r.PositionProfit, r.Balance, r.Available, r.WithdrawQuota, r.Reserve, r.TradingDay,
           r.SettlementID, r.Credit, r.Mortgage, r.ExchangeMargin, r.DeliveryMargin,
           r.ExchangeDeliveryMargin, r.ReserveBalance, r.CurrencyID, r.PreFundMortgageIn,
           r.PreFundMortgageOut, r.FundMortgageIn, r.FundMortgageOut, r.FundMortgageAvailable,
           r.MortgageableFund, r.SpecProductMargin, r.SpecProductFrozenMargin,
           r.SpecProductCommission, r.SpecProductFrozenCommission, r.SpecProductPositionProfit,
           r.SpecProductCloseProfit, r.SpecProductPositionProfitByAlg, r.SpecProductExchangeMargin,
           r.BizType, r.FrozenSwap, r.RemainSwap, r.OptionValue);
  }
  void row(CThostFtdcInvestorPositionField& r) {
    fields(r.BrokerID, r.InvestorID, r.PosiDirection, r.HedgeFlag, r.PositionDate, r.YdPosition,
           r.Position, r.LongFrozen, r.ShortFrozen, r.LongFrozenAmount, r.ShortFrozenAmount,
           r.OpenVolume, r.CloseVolume, r.OpenAmount, r.CloseAmount, r.PositionCost, r.PreMargin,
           r.UseMargin, r.FrozenMargin, r.FrozenCash, r.FrozenCommission, r.CashIn, r.Commission,
           r.CloseProfit, r.PositionProfit, r.PreSettlementPrice, r.SettlementPrice, r.TradingDay,
           r.SettlementID, r.OpenCost, r.ExchangeMargin, r.CombPosition, r.CombLongFrozen,
           r.CombShortFrozen, r.CloseProfitByDate, r.CloseProfitByTrade, r.TodayPosition,
           r.MarginRateByMoney, r.MarginRateByVolume, r.StrikeFrozen, r.StrikeFrozenAmount,
           r.AbandonFrozen, r.ExchangeID, r.YdStrikeFrozen, r.InvestUnitID, r.PositionCostOffset,
           r.TasPosition, r.TasPositionCost, r.InstrumentID, r.OptionValue);
  }
  void row(CThostFtdcQryOrderField& r) {
    fields(r.BrokerID, r.InvestorID, r.ExchangeID, r.OrderSysID, r.InsertTimeStart, r.InsertTimeEnd,
           r.InvestUnitID, r.InstrumentID);
  }
  void row(CThostFtdcQryTradeField& r) {
    fields(r.BrokerID, r.InvestorID, r.ExchangeID, r.TradeID, r.TradeTimeStart, r.TradeTimeEnd,
           r.InvestUnitID, r.InstrumentID);
  }
  void row(CThostFtdcQryTradingAccountField& r) {
    fields(r.BrokerID, r.InvestorID, r.CurrencyID, r.BizType, r.AccountID);
  }
  void row(CThostFtdcQryInvestorPositionField& r) {
    fields(r.BrokerID, r.InvestorID, r.ExchangeID, r.InvestUnitID, r.InstrumentID);
  }
  void row(CThostFtdcQryDepthMarketDataField& r) {
    fields(r.ExchangeID, r.InstrumentID, r.ProductClass);
  }
  void row(CThostFtdcDepthMarketDataField& r) {
    fields(r.TradingDay, r.ExchangeID, r.LastPrice, r.PreSettlementPrice, r.PreClosePrice,
           r.PreOpenInterest, r.OpenPrice, r.HighestPrice, r.LowestPrice, r.Volume, r.Turnover,
           r.OpenInterest, r.ClosePrice, r.SettlementPrice, r.UpperLimitPrice, r.LowerLimitPrice,
           r.PreDelta, r.CurrDelta, r.UpdateTime, r.UpdateMillisec, r.BidPrice1, r.BidVolume1,
           r.AskPrice1, r.AskVolume1, r.BidPrice2, r.BidVolume2, r.AskPrice2, r.AskVolume2,
           r.BidPrice3, r.BidVolume3, r.AskPrice3, r.AskVolume3, r.BidPrice4, r.BidVolume4,
           r.AskPrice4, r.AskVolume4, r.BidPrice5, r.BidVolume5, r.AskPrice5, r.AskVolume5,
           r.AveragePrice, r.ActionDay, r.InstrumentID, r.ExchangeInstID, r.BandingUpperPrice,
           r.BandingLowerPrice);
  }
  void row(CThostFtdcSpecificInstrumentField& r) {
    fields(r.InstrumentID);
  }
