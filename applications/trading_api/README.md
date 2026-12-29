# Trading API v1 · CTP 客户端离线接入

已有 CTP 客户端使用自己的 `ThostFtdcTraderApi.h`、`ThostFtdcUserApiStruct.h` 和 `ThostFtdcUserApiDataType.h`。保持原来的 `CThostFtdcTraderApi`、`CThostFtdcTraderSpi`、字段名、枚举、虚函数顺序和调用形式。参考[完整 C++17 客户端](ctp_client_example.cpp)。此版本用于离线联调，不能连接交易前置。请单独部署，不要覆盖实盘目录或同时加载两套同名库。

## 构建与运行

在项目根目录执行，SDK 指向三份头文件所在目录。构建机需要支持 C++20 的编译器、CMake 和 Python 3，客户端示例使用 C++17。

```sh
build="$HOME/Library/Caches/GTraderPlatform/trading-api/client"
cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DGTRADER_TRADER_API_INCLUDE="$SDK"
cmake --build "$build" --target thosttraderapi_se ctp_client_example gtrader_trading_api_test
ctest --test-dir "$build" -R '^(ctp_client_example|gtrader_trading_api)$' --output-on-failure
"$build/applications/trading_api/ctp_client_example"
```

Linux 生成 `thosttraderapi_se.so`，macOS 生成 `thosttraderapi_se.dylib`。CMake 客户端链接 `GTrader::TradingApi`，它是 `thosttraderapi_se` 的别名。Linux 可用 `-L目录 -l:thosttraderapi_se.so`，确保运行时搜索路径也指向隔离目录。构建只读 SDK 头文件，不链接厂商库。未提供 SDK 时仍可构建内存模拟器和内核回归。

按目标 SDK 单独构建和链接。已对照 Linux 6.7.10 和 macOS 6.7.13，两者的工厂参数与私有流订阅签名有差别。变更头文件或编译器后需重建。仅有同名库和符号无法保证任意已编译客户端可以直接替换。

## 客户端结构体与字段

客户代码只需包含 `ThostFtdcTraderApi.h`。请求、应答、推送和查询均使用所选 SDK 声明的 `CThostFtdc…Field`。字段拼写、大小写、类型、数组长度和顺序随该 SDK，不另设转换结构。新增业务优先复用 CTP 原有字段，平台扩展单独提供，避免改变原结构布局。

| 业务 | CTP 结构体 | 常用字段 |
| --- | --- | --- |
| 认证 | `CThostFtdcReqAuthenticateField`、`CThostFtdcRspAuthenticateField` | BrokerID、UserID、AppID、UserProductInfo、AppType（应答） |
| 登录 | `CThostFtdcReqUserLoginField`、`CThostFtdcRspUserLoginField` | BrokerID、UserID、TradingDay、FrontID、SessionID、MaxOrderRef |
| 登出 | `CThostFtdcUserLogoutField` | BrokerID、UserID |
| 结算确认 | `CThostFtdcSettlementInfoConfirmField` | InvestorID、AccountID、CurrencyID、ConfirmDate、ConfirmTime |
| 报单 | `CThostFtdcInputOrderField` | InstrumentID、OrderRef、Direction、CombOffsetFlag、CombHedgeFlag、LimitPrice、VolumeTotalOriginal |
| 撤单 | `CThostFtdcInputOrderActionField` | ActionFlag、FrontID、SessionID、OrderRef、ExchangeID、OrderSysID |
| 委托 | `CThostFtdcQryOrderField` → `CThostFtdcOrderField` | OrderStatus、OrderSubmitStatus、VolumeTraded、VolumeTotal、OrderMemo、SessionReqSeq |
| 成交 | `CThostFtdcQryTradeField` → `CThostFtdcTradeField` | TradeID、OrderSysID、OrderRef、TradeType、OffsetFlag、HedgeFlag、Price、Volume |
| 持仓 | `CThostFtdcQryInvestorPositionField` → `CThostFtdcInvestorPositionField` | PosiDirection、PositionDate、Position、TodayPosition、YdPosition |
| 合约 | `CThostFtdcQryInstrumentField` → `CThostFtdcInstrumentField` | InstrumentID、ExchangeID、ProductID、PriceTick、VolumeMultiple |
| 资金 | `CThostFtdcQryTradingAccountField` → `CThostFtdcTradingAccountField` | 当前返回空行及错误，不能读取余额 |
| 应答信息 | `CThostFtdcRspInfoField` | ErrorID、ErrorMsg |

`RequestID` 随原委托保存，方法参数 `nRequestID` 关联请求和应答，两者独立。模拟资金账号为 `10`，币种为 `CNY`。输入留空时按此绑定返回，明确指定不匹配的值时拒绝请求。结算确认使用模拟时间 `09:00:00`。字段名一致不代表模拟器能够提供所有业务数据。

## 最小联调流程

1. 通过 `CreateFtdcTraderApi()` 创建实例，使用 `RegisterSpi` 注册对象。用 `RegisterFront` 选择 `sim://offline`（挂单）或 `sim://partial`（每笔受理后按限价成交一手）。其他地址触发 `OnFrontDisconnected`，不会发起网络请求。版本串为 `GTrader Offline Trader v1`。
2. 在 `Init()` 前订阅 `THOST_TERT_QUICK`。新实例没有历史私有流，RESTART 从空会话开始。RESUME 和指定序号恢复不可用。流目录、生产模式参数、公共流订阅、FENS 不授予交易权限。
3. 在 `OnFrontConnected` 中可先 `ReqAuthenticate`，再 `ReqUserLogin`。仅校验合成身份 `BrokerID=9999`、`UserID=InvestorID=10`，不校验口令或授权码。不要传入真实凭据。交易日固定为 20261229。可调用 `ReqSettlementInfoConfirm` 验证消息流程，无真实结算效力。
4. `ReqQryInstrument` 返回模拟合约 TEST99，交易所 SIM，最小变动价位和合约乘数均为 1。报单使用 1 至 12 位正十进制 OrderRef，保留前导零，按数值去重。首版只接受投机、立即、当日有效、任意数量成交的限价开仓，买卖均支持。限价为 1 至 10 亿的整数，账户预占上限 100 手。
5. `ReqOrderInsert` 成功后观察 `OnRtnOrder` 和 `OnRtnTrade`，业务错误走 `OnRspOrderInsert`。撤单用 `ReqOrderAction`，指定 Delete，提供 FrontID、SessionID、OrderRef 或 ExchangeID、OrderSysID。两组都给出时必须一致。撤单请求与确认分开回报。失败走 `OnRspOrderAction`。
6. `ReqQryOrder`、`ReqQryTrade`、`ReqQryInvestorPosition` 返回内存明细，空结果回调空指针且 bIsLast 为真。持仓按多空分列，只包含当前实例的开仓成交。缺少估值依据的持仓金额、价格、比率为 DBL_MAX。资金查询返回空行及非零 ErrorID。时间范围过滤、投资单元和历史查询不支持。
7. `ReqUserLogout` 不清空内存账簿。同实例重登后主动查询，勿重发在途委托。结束前停止提交、注销 SPI，调用一次 `Release()`。正常连接的 `Join()` 会等待线程退出。SPI 指针需保持有效至注销完成，回调参数只在本次回调有效。Qt 客户端复制字段后以排队连接交给 UI 线程。

请求返回 0 仅表示入队。-1 表示空参数或前置不可用，-2 表示队列已满，-4 表示该 SDK 请求尚未实现。同步失败没有应答。异步错误使用本地 9000 段错误码，非厂商错误码。回调在单一工作线程串行执行，可从回调继续提交。禁止阻塞等待同一线程的下一次回调。

## 适用范围

每实例独立模拟一个账户、一个合约、一个交易日。容量为 128 个排队请求、256 笔已受理委托、累计 4096 手成交预算。内核保留撤单确认后的风险预占以容纳迟到成交。冲突证据冻结实例，仍可查询。没有真实撮合、平仓、跨实例共享风控、异步归档、断点恢复或生产授权。不得将多实例用于同一真实账户。

[内部离线驱动](src/internal/offline_trader_v1.hpp) 用于显式注入成交和撤单确认，复用 PreallocatedRiskOmsV1。其 [C++17 示例](example.cpp) 和 [回归](trading_api_test.cpp) 使用手动分发。CTP 客户端只链接上述动态库，由它管理工作线程。
