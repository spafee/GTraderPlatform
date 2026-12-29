# Trading API v1 · CTP 客户端离线接入

已有 CTP 客户端使用自己的 `ThostFtdcTraderApi.h`、`ThostFtdcUserApiStruct.h` 和 `ThostFtdcUserApiDataType.h`。保持原来的 `CThostFtdcTraderApi`、`CThostFtdcTraderSpi`、字段名、枚举、虚函数顺序和调用形式。参考[完整 C++17 客户端](ctp_client_example.cpp)。此版本用于离线联调，不能连接交易前置。请单独部署，不要覆盖实盘目录或同时加载两套同名库。

## 构建与运行

在项目根目录执行，SDK 指向三份头文件所在目录。构建机需要支持 C++20 的编译器、CMake 和 Python 3，客户端示例使用 C++17。

```sh
build="$HOME/Library/Caches/GTraderPlatform/trading-api/client"
cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DGTRADER_TRADER_API_INCLUDE="$SDK"
cmake --build "$build" --target thosttraderapi_se ctp_client_example gtrader_trading_api_test ctp_query_test ctp_portfolio_test ctp_parked_test ctp_negative_test ctp_notice_test ctp_empty_queries_test ctp_replay_test
ctest --test-dir "$build" -R '^(ctp_(client_example|query|portfolio|parked|negative|notice|empty_queries|replay)|gtrader_trading_api)$' --output-on-failure
"$build/applications/trading_api/ctp_client_example"
```

Linux 生成 `thosttraderapi_se.so`，macOS 生成 `thosttraderapi_se.dylib`。CMake 客户端链接 `GTrader::TradingApi`，它是 `thosttraderapi_se` 的别名。Linux 可用 `-L目录 -l:thosttraderapi_se.so`，确保运行时搜索路径也指向隔离目录。构建只读 SDK 头文件，不链接厂商库。未提供 SDK 时仍可构建内存模拟器和内核回归。

按目标 SDK 单独构建和链接。已对照 Linux 6.7.10 和 macOS 6.7.13，两者的工厂参数与私有流订阅签名有差别。变更头文件或编译器后需重建。仅有同名库和符号无法保证任意已编译客户端可以直接替换。

## 资金与持仓推送

已有客户端继续继承 `CThostFtdcTraderSpi`。需要主动推送的客户端改为继承 [CThostFtdcTraderSpiEx](include/ThostFtdcTraderApiEx.h)，保持相同的 `RegisterSpi`。扩展使用 RTTI，不修改原版 SPI 虚函数顺序。以下回调直接接收 CTP 结构体。详见[双向持仓与资金核对示例](portfolio_test.cpp)。

```cpp
#include <ThostFtdcTraderApiEx.h>

struct Client : CThostFtdcTraderSpiEx {
  void OnRtnTradingAccount(CThostFtdcTradingAccountField* pTradingAccount) override {
    // 复制资金快照。按 BrokerID、AccountID、CurrencyID、TradingDay 更新。
  }
  void OnRtnInvestorPosition(CThostFtdcInvestorPositionField* pInvestorPosition) override {
    // 复制持仓快照。区分合约、PosiDirection、HedgeFlag、PositionDate。
  }
};
```

在 Init 前调用 `SubscribePrivateTopic(THOST_TERT_QUICK)`。登录成功先返回登录应答，再推送资金及已有的非空持仓。报单受理时推送冻结后的资金与受影响的已有持仓。模拟成交先回报成交和委托，再推送资金和多空持仓。快照覆盖旧值，不可与查询结果累加。空仓无持仓推送，重登后可用完整查询的空末包清除旧视图。显式指定 `THOST_TERT_NONE` 可关闭私有推送并保留查询。公共流 QUICK 或 RESTART 会在登录后发送 `OnRtnInstrumentStatus`。

### 离线算例

固定初始资金 1,000,000 CNY，合约乘数为 1，每手保证金 1,000 元，每手开仓手续费 1 元。最近一笔模拟成交价用于多空持仓盯市，不作为结算价。账户权益为期初资金加持仓盈亏减成交手续费，可用资金再减持仓保证金、冻结保证金及冻结手续费。缺少结算价时返回 DBL_MAX。只模拟开仓，每笔成交对应一条持仓明细，可按 TradeID 对照。最大报单量同时受内存风险预占、剩余容量和可用资金约束。

| 模拟事件 | 权益 | 可用 | 持仓保证金 | 冻结保证金 | 冻结手续费 | 持仓盈亏 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 登录 | 1,000,000 | 1,000,000 | 0 | 0 | 0 | 0 |
| 买入 3 手已受理 | 1,000,000 | 996,997 | 0 | 3,000 | 3 | 0 |
| 以 100 成交 1 手 | 999,999 | 996,997 | 1,000 | 2,000 | 2 | 0 |
| 再以 105 卖开并成交 1 手 | 1,000,003 | 996,001 | 2,000 | 2,000 | 2 | 5 |

撤单确认更新委托状态。内核尚未收到关闭迟到成交窗口的独立证明时，未成交余量继续冻结，资金和最大报单量查询保留该预占。

## 接口覆盖与错误处理

每版开发包的 `ctp_interfaces.md` 逐项列出请求、输入结构、对应应答、输出结构、业务状态和回放入口。SDK 声明与业务支持分开计数。

| SDK | 全部 Req | 离线处理 | 仅空记录查询 | 异步不可用 | 原版 SPI | 可回放回调 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 6.7.10 | 117 | 30 | 13 | 74 | 163 | 161 |
| 6.7.13 | 125 | 31 | 13 | 81 | 178 | 176 |

离线处理包含报撤单、结算确认、账户及参考数据、预埋单和通知等，6.7.13 多一项用户会话查询。13 项空集合查询只覆盖本模拟账户没有记录的类别，包括组合腿、行权和转账流水。通过登录、作用域和筛选校验后返回空末包，不授予对应操作能力。参见[空记录测试](empty_queries_test.cpp)。其余请求通过各自的 OnRsp 返回空行、非零 ErrorID、原请求编号和末包标志。验证码、短信和 OTP 登录共用 OnRspUserLogin。系统公告与交易通知通过公共流和私有流分别推送，支持 ReqQryNotice 和 ReqQryTradingNotice 查询，见[订阅测试](notice_test.cpp)。

### 枚举和版本

业务代码直接使用原版 `ThostFtdcUserApiDataType.h`。买卖为字符 `'0'` 和 `'1'`，开仓为 `'0'`，限价为 `'2'`。不要把字符型常量转换成同值整数。每版的 `ctp_values.tsv` 记录 THOST_FTDC 常量及 THOST_TERT 订阅枚举。构建从相应头文件生成断言，对多字符字面量只核对原始拼写。6.7.10 有 1,328 个宏和 4 个订阅值，6.7.13 有 1,348 个宏和 5 个订阅值。两版共有值一致。枚举存在不意味着该业务在模拟前置可用。

### 只读回放

用独立 API 实例注册 `sim://replay`，配合**同一版本**的 `ThostFtdcTraderReplay.h`。该实例不创建交易引擎，拒绝普通 Req 请求。正常模拟实例也拒绝回放注入。使用合成数据，切勿输入真实凭据和客户信息。回放只验证客户如何接收消息，不代表柜台、资金或风控已接受事实。

```cpp
#include <ThostFtdcTraderReplay.h>

// api 已经 RegisterSpi、RegisterFront("sim://replay") 并 Init。
auto* replay = dynamic_cast<CThostFtdcTraderReplay*>(api);
CThostFtdcTradeField fill{};
fill.Direction = THOST_FTDC_D_Buy;
fill.OffsetFlag = THOST_FTDC_OF_Open;
fill.Price = 100;
fill.Volume = 1;
int result = replay ? replay->ReplayRtnTrade(&fill) : -4;
```

回放复制入参，在同一工作线程按入队顺序调用对应 SPI。返回 0 表示入队，-2 表示队列满，-4 表示实例类型不匹配。可用 ReplayRsp、ReplayRtn、ReplayErrRtn 系列以及 ReplayHeartBeatWarning。两种连接回调由前置生命周期触发。参见[回放测试](replay_test.cpp)。

### 常用查询

| 查询入口 | 应答 | 数据来源 |
| --- | --- | --- |
| ReqQryTradingAccount | OnRspQryTradingAccount | 单户资金、预占、已收手续费及浮盈 |
| ReqQryInvestorPosition | OnRspQryInvestorPosition | 分列多仓和空仓 |
| ReqQryInvestorPositionDetail | OnRspQryInvestorPositionDetail | 逐笔开仓成交 |
| ReqQryExchange | OnRspQryExchange | SIM |
| ReqQryProduct | OnRspQryProduct | TEST |
| ReqQryInstrument | OnRspQryInstrument | TEST99 |
| ReqQryClassifiedInstrument | OnRspQryClassifiedInstrument | 按合约类别及交易状态筛选 |

还可查询投资者、交易编码、费率、最大报单量、结算确认、组合持仓明细。无组合持仓时返回空末包。预埋报单和预埋撤单各支持新增、查询、移除，最多各 256 条，单独存储，永不自动触发。详见[查询测试](query_test.cpp)和[预埋单示例](parked_test.cpp)。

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
| 资金 | `CThostFtdcQryTradingAccountField` → `CThostFtdcTradingAccountField` | AccountID、Balance、Available、CurrMargin、FrozenMargin、Commission、PositionProfit |
| 应答信息 | `CThostFtdcRspInfoField` | ErrorID、ErrorMsg |

`RequestID` 随原委托保存，方法参数 `nRequestID` 关联请求和应答，两者独立。模拟资金账号为 `10`，币种为 `CNY`。输入留空时按此绑定返回，明确指定不匹配的值时拒绝请求。结算确认使用模拟时间 `09:00:00`。字段名一致不代表模拟器能够提供所有业务数据。

## 最小联调流程

1. 通过 `CreateFtdcTraderApi()` 创建实例，使用 `RegisterSpi` 注册对象。交易模式用 `RegisterFront` 选择 `sim://offline`（挂单）或 `sim://partial`（每笔受理后按限价成交一手）。除专用回放地址外，其他地址触发 `OnFrontDisconnected`，不会发起网络请求。版本串为 `GTrader Offline Trader v1`。
2. 在 `Init()` 前订阅 `THOST_TERT_QUICK`。新实例没有历史私有流，RESTART 从空会话开始。RESUME 和指定序号恢复不可用。流目录、生产模式参数、公共流订阅、FENS 不授予交易权限。
3. 在 `OnFrontConnected` 中可先 `ReqAuthenticate`，再 `ReqUserLogin`。仅校验合成身份 `BrokerID=9999`、`UserID=InvestorID=10`，不校验口令或授权码。不要传入真实凭据。交易日固定为 20261229。可调用 `ReqSettlementInfoConfirm` 验证消息流程，无真实结算效力。
4. `ReqQryInstrument` 返回模拟合约 TEST99，交易所 SIM，最小变动价位和合约乘数均为 1。报单使用 1 至 12 位正十进制 OrderRef，保留前导零，按数值去重。首版只接受投机、立即、当日有效、任意数量成交的限价开仓，买卖均支持。限价为 1 至 10 亿的整数，账户预占上限 100 手。
5. `ReqOrderInsert` 成功后观察 `OnRtnOrder` 和 `OnRtnTrade`，业务错误走 `OnRspOrderInsert`。撤单用 `ReqOrderAction`，指定 Delete，提供 FrontID、SessionID、OrderRef 或 ExchangeID、OrderSysID。两组都给出时必须一致。撤单请求与确认分开回报。失败走 `OnRspOrderAction`。
6. `ReqQryOrder`、`ReqQryTrade`、`ReqQryInvestorPosition` 返回内存明细，空结果回调空指针且 bIsLast 为真。持仓按多空分列，只包含当前实例的开仓成交。资金查询与主动推送共用相同快照。时间范围过滤、投资单元和历史查询不支持。
7. `ReqUserLogout` 不清空内存账簿。同实例重登后主动查询，勿重发在途委托。结束前停止提交、注销 SPI，调用一次 `Release()`。正常连接的 `Join()` 会等待线程退出。SPI 指针需保持有效至注销完成，回调参数只在本次回调有效。Qt 客户端复制字段后以排队连接交给 UI 线程。

请求返回 0 仅表示入队。-1 表示空参数或前置不可用，-2 表示队列已满，-4 在交易模拟模式中用于没有对应应答的四个系统信息注册与提交方法。同步失败没有应答。异步错误使用本地 9000 段错误码，非厂商错误码。回调在单一工作线程串行执行，可从回调继续提交。禁止阻塞等待同一线程的下一次回调。

## 适用范围

每实例独立模拟一个账户、一个合约、一个交易日。容量为 128 个排队请求、256 笔已受理委托、累计 4096 手成交预算。内核保留撤单确认后的风险预占以容纳迟到成交。冲突证据冻结实例，仍可查询。没有真实撮合、平仓、跨实例共享风控、异步归档、断点恢复或生产授权。不得将多实例用于同一真实账户。

[内部离线驱动](src/internal/offline_trader_v1.hpp) 用于显式注入成交和撤单确认，复用 PreallocatedRiskOmsV1。其 [C++17 示例](example.cpp) 和 [回归](trading_api_test.cpp) 使用手动分发。CTP 客户端只链接上述动态库，由它管理工作线程。
