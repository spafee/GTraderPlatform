#pragma once
// op, API/SPI suffix, request row, response row.
#define GT_SESSION(X)                             \
  X(login, UserLogin, ReqUserLogin, RspUserLogin) \
  X(logout, UserLogout, UserLogout, UserLogout)
#define GT_ORDERS(X)                                             \
  X(insert, OrderInsert, InputOrder, InputOrder)                 \
  X(cancel, OrderAction, InputOrderAction, InputOrderAction)     \
  X(orders, QryOrder, QryOrder, Order)                           \
  X(trades, QryTrade, QryTrade, Trade)                           \
  X(funds, QryTradingAccount, QryTradingAccount, TradingAccount) \
  X(positions, QryInvestorPosition, QryInvestorPosition, InvestorPosition)
#define GT_TRADING(X) GT_ORDERS(X) GT_DEPTH(X)
#define GT_DEPTH(X) X(depth, QryDepthMarketData, QryDepthMarketData, DepthMarketData)
#define GT_PUSH(X) \
  X(order, Order) X(trade, Trade) X(account, TradingAccount) X(position, InvestorPosition)
#define GT_SUBS(X)                                                    \
  X(subscribe, SubMarketData, SpecificInstrument, SpecificInstrument) \
  X(unsubscribe, UnSubMarketData, SpecificInstrument, SpecificInstrument)
