#pragma once
#include <ThostFtdcTraderApi.h>
#include <variant>

// Explicit, in-process simulation only. No default endpoint, network or account
// lookup. One Front per API instance, owned by the caller until Release returns.
namespace uat {
using Request=std::variant<CThostFtdcInputOrderField,CThostFtdcInputOrderActionField,
                           CThostFtdcQryOrderField>;
struct Front {
  virtual ~Front()=default;
  // Called on the API worker. No client credential is forwarded.
  virtual bool login(const char* broker,const char* user,CThostFtdcRspUserLoginField& result)=0;
  // A successful insert/cancel yields a private status, a query one snapshot.
  // The API retains exclusive ownership of SPI notification and sequencing.
  virtual int dispatch(const Request&,CThostFtdcOrderField& result)=0;
  virtual void quiesced() {} // Worker thread, once the request loop has ended.
};
TRADER_API_EXPORT CThostFtdcTraderApi* createTrader(Front&);
}
