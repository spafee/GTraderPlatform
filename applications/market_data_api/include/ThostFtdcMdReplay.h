#pragma once
#include <ThostFtdcMdApi.h>

// Optional input for sim://replay. Borrow via dynamic_cast from a matching API.
// The original MD API and SPI virtual tables are unchanged.
class CThostFtdcMdReplay {
protected:
  ~CThostFtdcMdReplay() = default;
public:
  virtual int ReplayHeartBeatWarning(int nTimeLapse) = 0;
  virtual int ReplayRspError(const CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) = 0;
  // Clears the login and subscriptions, followed by a new connection event.
  virtual int ReplayFrontDisconnected(int nReason) = 0;
  virtual int ReplayRtnDepthMarketData(const CThostFtdcDepthMarketDataField* pDepthMarketData) = 0;
  virtual int ReplayRtnForQuoteRsp(const CThostFtdcForQuoteRspField* pForQuoteRsp) = 0;
};
