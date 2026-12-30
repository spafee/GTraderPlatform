#pragma once
#include <ThostFtdcTraderApi.h>

// Optional GTrader snapshots. Keep the vendor SPI and all original slots intact.
// Register with RegisterSpi. Borrowed rows expire on return, just like OnRtnOrder.
class CThostFtdcTraderSpiEx : public CThostFtdcTraderSpi {
public:
  virtual void OnRtnTradingAccount(CThostFtdcTradingAccountField* /*pTradingAccount*/) {}
  virtual void OnRtnInvestorPosition(CThostFtdcInvestorPositionField* /*pInvestorPosition*/) {}
};
