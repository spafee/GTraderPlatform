// A C++17 client must be able to name every standard CTP Md entry point and
// every common field directly. Do not include any simulator or replay header.
#include <ThostFtdcMdApi.h>
#include <type_traits>

namespace {
using Api = CThostFtdcMdApi;
using Spi = CThostFtdcMdSpi;
using Factory = decltype(&Api::CreateFtdcMdApi);
#ifdef GTRADER_MD_PRODUCTION_FLAG
static_assert(std::is_same_v<Factory, Api* (*)(const char*, bool, bool, bool)>);
#else
static_assert(std::is_same_v<Factory, Api* (*)(const char*, bool, bool)>);
#endif
static_assert(std::is_same_v<decltype(&Api::GetApiVersion), const char* (*)()>);

#define MD_METHOD(Class, Name, Signature) \
  static_assert(std::is_same_v<decltype(&Class::Name), Signature>, #Class "::" #Name)

MD_METHOD(Api, Release, void (Api::*)());
MD_METHOD(Api, Init, void (Api::*)());
MD_METHOD(Api, Join, int (Api::*)());
MD_METHOD(Api, GetTradingDay, const char* (Api::*)());
MD_METHOD(Api, RegisterFront, void (Api::*)(char*));
MD_METHOD(Api, RegisterNameServer, void (Api::*)(char*));
MD_METHOD(Api, RegisterFensUserInfo, void (Api::*)(CThostFtdcFensUserInfoField*));
MD_METHOD(Api, RegisterSpi, void (Api::*)(CThostFtdcMdSpi*));
MD_METHOD(Api, SubscribeMarketData, int (Api::*)(char**, int));
MD_METHOD(Api, UnSubscribeMarketData, int (Api::*)(char**, int));
MD_METHOD(Api, SubscribeForQuoteRsp, int (Api::*)(char**, int));
MD_METHOD(Api, UnSubscribeForQuoteRsp, int (Api::*)(char**, int));
MD_METHOD(Api, ReqUserLogin, int (Api::*)(CThostFtdcReqUserLoginField*, int));
MD_METHOD(Api, ReqUserLogout, int (Api::*)(CThostFtdcUserLogoutField*, int));
MD_METHOD(Api, ReqQryMulticastInstrument, int (Api::*)(CThostFtdcQryMulticastInstrumentField*, int));

template<class Row> using Response = void (Spi::*)(Row*, CThostFtdcRspInfoField*, int, bool);
MD_METHOD(Spi, OnFrontConnected, void (Spi::*)());
MD_METHOD(Spi, OnFrontDisconnected, void (Spi::*)(int));
MD_METHOD(Spi, OnHeartBeatWarning, void (Spi::*)(int));
MD_METHOD(Spi, OnRspUserLogin, Response<CThostFtdcRspUserLoginField>);
MD_METHOD(Spi, OnRspUserLogout, Response<CThostFtdcUserLogoutField>);
MD_METHOD(Spi, OnRspQryMulticastInstrument, Response<CThostFtdcMulticastInstrumentField>);
MD_METHOD(Spi, OnRspError, void (Spi::*)(CThostFtdcRspInfoField*, int, bool));
MD_METHOD(Spi, OnRspSubMarketData, Response<CThostFtdcSpecificInstrumentField>);
MD_METHOD(Spi, OnRspUnSubMarketData, Response<CThostFtdcSpecificInstrumentField>);
MD_METHOD(Spi, OnRspSubForQuoteRsp, Response<CThostFtdcSpecificInstrumentField>);
MD_METHOD(Spi, OnRspUnSubForQuoteRsp, Response<CThostFtdcSpecificInstrumentField>);
MD_METHOD(Spi, OnRtnDepthMarketData, void (Spi::*)(CThostFtdcDepthMarketDataField*));
MD_METHOD(Spi, OnRtnForQuoteRsp, void (Spi::*)(CThostFtdcForQuoteRspField*));

#undef MD_METHOD

// The baseline is the shared 6.7.10 layout, including the original reserved
// names. Use the SDK typedefs directly so that arrays retain their extents.
#define MD_FIELD(Name, Type) \
  static_assert(std::is_same_v<decltype(Row::Name), Type>, #Name)

namespace RspUserLogin {
using Row = CThostFtdcRspUserLoginField;
MD_FIELD(TradingDay, TThostFtdcDateType);
MD_FIELD(LoginTime, TThostFtdcTimeType);
MD_FIELD(BrokerID, TThostFtdcBrokerIDType);
MD_FIELD(UserID, TThostFtdcUserIDType);
MD_FIELD(SystemName, TThostFtdcSystemNameType);
MD_FIELD(FrontID, TThostFtdcFrontIDType);
MD_FIELD(SessionID, TThostFtdcSessionIDType);
MD_FIELD(MaxOrderRef, TThostFtdcOrderRefType);
MD_FIELD(SHFETime, TThostFtdcTimeType);
MD_FIELD(DCETime, TThostFtdcTimeType);
MD_FIELD(CZCETime, TThostFtdcTimeType);
MD_FIELD(FFEXTime, TThostFtdcTimeType);
MD_FIELD(INETime, TThostFtdcTimeType);
MD_FIELD(SysVersion, TThostFtdcSysVersionType);
MD_FIELD(GFEXTime, TThostFtdcTimeType);
MD_FIELD(LoginDRIdentityID, TThostFtdcDRIdentityIDType);
MD_FIELD(UserDRIdentityID, TThostFtdcDRIdentityIDType);
#ifdef GTRADER_MD_PRODUCTION_FLAG
MD_FIELD(LastLoginTime, TThostFtdcDateTimeType);
MD_FIELD(ReserveInfo, TThostFtdcReserveInfoType);
#endif
}

namespace RspInfo {
using Row = CThostFtdcRspInfoField;
MD_FIELD(ErrorID, TThostFtdcErrorIDType);
MD_FIELD(ErrorMsg, TThostFtdcErrorMsgType);
}

namespace UserLogout {
using Row = CThostFtdcUserLogoutField;
MD_FIELD(BrokerID, TThostFtdcBrokerIDType);
MD_FIELD(UserID, TThostFtdcUserIDType);
}

namespace MulticastInstrument {
using Row = CThostFtdcMulticastInstrumentField;
MD_FIELD(TopicID, TThostFtdcInstallIDType);
MD_FIELD(reserve1, TThostFtdcOldInstrumentIDType);
MD_FIELD(InstrumentNo, TThostFtdcInstallIDType);
MD_FIELD(CodePrice, TThostFtdcPriceType);
MD_FIELD(VolumeMultiple, TThostFtdcVolumeMultipleType);
MD_FIELD(PriceTick, TThostFtdcPriceType);
MD_FIELD(InstrumentID, TThostFtdcInstrumentIDType);
}

namespace SpecificInstrument {
using Row = CThostFtdcSpecificInstrumentField;
MD_FIELD(reserve1, TThostFtdcOldInstrumentIDType);
MD_FIELD(InstrumentID, TThostFtdcInstrumentIDType);
}

namespace DepthMarketData {
using Row = CThostFtdcDepthMarketDataField;
MD_FIELD(TradingDay, TThostFtdcDateType);
MD_FIELD(reserve1, TThostFtdcOldInstrumentIDType);
MD_FIELD(ExchangeID, TThostFtdcExchangeIDType);
MD_FIELD(reserve2, TThostFtdcOldExchangeInstIDType);
MD_FIELD(LastPrice, TThostFtdcPriceType);
MD_FIELD(PreSettlementPrice, TThostFtdcPriceType);
MD_FIELD(PreClosePrice, TThostFtdcPriceType);
MD_FIELD(PreOpenInterest, TThostFtdcLargeVolumeType);
MD_FIELD(OpenPrice, TThostFtdcPriceType);
MD_FIELD(HighestPrice, TThostFtdcPriceType);
MD_FIELD(LowestPrice, TThostFtdcPriceType);
MD_FIELD(Volume, TThostFtdcVolumeType);
MD_FIELD(Turnover, TThostFtdcMoneyType);
MD_FIELD(OpenInterest, TThostFtdcLargeVolumeType);
MD_FIELD(ClosePrice, TThostFtdcPriceType);
MD_FIELD(SettlementPrice, TThostFtdcPriceType);
MD_FIELD(UpperLimitPrice, TThostFtdcPriceType);
MD_FIELD(LowerLimitPrice, TThostFtdcPriceType);
MD_FIELD(PreDelta, TThostFtdcRatioType);
MD_FIELD(CurrDelta, TThostFtdcRatioType);
MD_FIELD(UpdateTime, TThostFtdcTimeType);
MD_FIELD(UpdateMillisec, TThostFtdcMillisecType);
MD_FIELD(BidPrice1, TThostFtdcPriceType);
MD_FIELD(BidVolume1, TThostFtdcVolumeType);
MD_FIELD(AskPrice1, TThostFtdcPriceType);
MD_FIELD(AskVolume1, TThostFtdcVolumeType);
MD_FIELD(BidPrice2, TThostFtdcPriceType);
MD_FIELD(BidVolume2, TThostFtdcVolumeType);
MD_FIELD(AskPrice2, TThostFtdcPriceType);
MD_FIELD(AskVolume2, TThostFtdcVolumeType);
MD_FIELD(BidPrice3, TThostFtdcPriceType);
MD_FIELD(BidVolume3, TThostFtdcVolumeType);
MD_FIELD(AskPrice3, TThostFtdcPriceType);
MD_FIELD(AskVolume3, TThostFtdcVolumeType);
MD_FIELD(BidPrice4, TThostFtdcPriceType);
MD_FIELD(BidVolume4, TThostFtdcVolumeType);
MD_FIELD(AskPrice4, TThostFtdcPriceType);
MD_FIELD(AskVolume4, TThostFtdcVolumeType);
MD_FIELD(BidPrice5, TThostFtdcPriceType);
MD_FIELD(BidVolume5, TThostFtdcVolumeType);
MD_FIELD(AskPrice5, TThostFtdcPriceType);
MD_FIELD(AskVolume5, TThostFtdcVolumeType);
MD_FIELD(AveragePrice, TThostFtdcPriceType);
MD_FIELD(ActionDay, TThostFtdcDateType);
MD_FIELD(InstrumentID, TThostFtdcInstrumentIDType);
MD_FIELD(ExchangeInstID, TThostFtdcExchangeInstIDType);
MD_FIELD(BandingUpperPrice, TThostFtdcPriceType);
MD_FIELD(BandingLowerPrice, TThostFtdcPriceType);
}

namespace ForQuoteRsp {
using Row = CThostFtdcForQuoteRspField;
MD_FIELD(TradingDay, TThostFtdcDateType);
MD_FIELD(reserve1, TThostFtdcOldInstrumentIDType);
MD_FIELD(ForQuoteSysID, TThostFtdcOrderSysIDType);
MD_FIELD(ForQuoteTime, TThostFtdcTimeType);
MD_FIELD(ActionDay, TThostFtdcDateType);
MD_FIELD(ExchangeID, TThostFtdcExchangeIDType);
MD_FIELD(InstrumentID, TThostFtdcInstrumentIDType);
}

namespace FensUserInfo {
using Row = CThostFtdcFensUserInfoField;
MD_FIELD(BrokerID, TThostFtdcBrokerIDType);
MD_FIELD(UserID, TThostFtdcUserIDType);
MD_FIELD(LoginMode, TThostFtdcLoginModeType);
}

namespace ReqUserLogin {
using Row = CThostFtdcReqUserLoginField;
MD_FIELD(TradingDay, TThostFtdcDateType);
MD_FIELD(BrokerID, TThostFtdcBrokerIDType);
MD_FIELD(UserID, TThostFtdcUserIDType);
MD_FIELD(Password, TThostFtdcPasswordType);
MD_FIELD(UserProductInfo, TThostFtdcProductInfoType);
MD_FIELD(InterfaceProductInfo, TThostFtdcProductInfoType);
MD_FIELD(ProtocolInfo, TThostFtdcProtocolInfoType);
MD_FIELD(MacAddress, TThostFtdcMacAddressType);
MD_FIELD(OneTimePassword, TThostFtdcPasswordType);
MD_FIELD(reserve1, TThostFtdcOldIPAddressType);
MD_FIELD(LoginRemark, TThostFtdcLoginRemarkType);
MD_FIELD(ClientIPPort, TThostFtdcIPPortType);
MD_FIELD(ClientIPAddress, TThostFtdcIPAddressType);
#ifdef GTRADER_MD_SMS_CODE
MD_FIELD(SMSCode, TThostFtdcSMSCodeType);
#endif
}

namespace QryMulticastInstrument {
using Row = CThostFtdcQryMulticastInstrumentField;
MD_FIELD(TopicID, TThostFtdcInstallIDType);
MD_FIELD(reserve1, TThostFtdcOldInstrumentIDType);
MD_FIELD(InstrumentID, TThostFtdcInstrumentIDType);
}

#undef MD_FIELD
} // namespace
