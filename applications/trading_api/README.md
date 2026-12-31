# Trading API v1 · CTP 客户端离线接入

[UAT 1.0 双柜台报撤核对](../../docs/interfaces/UAT_ORDERS_V1.md) 包含独立离线会话、客户端私有回报、平台封存事件与管理端只读核对。管理员可在「交易查询」按固定批次比对三份记录。外部模拟站点、桌面操作和正式业务入账分别验收。

已有 CTP 客户端使用自己的 `ThostFtdcTraderApi.h`、`ThostFtdcUserApiStruct.h` 和 `ThostFtdcUserApiDataType.h`。保持原来的 `CThostFtdcTraderApi`、`CThostFtdcTraderSpi`、字段名、枚举、虚函数顺序和调用形式。参考[完整 C++17 客户端](ctp_client_example.cpp)。支持[远程离线网关](../client_gateway/README.md)和本地模拟，不连接真实柜台。请单独部署，不要覆盖实盘目录或同时加载两套同名库。

## 构建与运行

### Linux 和 Windows 独立构建

只部署交易和行情客户端库时，在仓库根目录开启 `-DGTRADER_CTP_CLIENT_ONLY=ON`，用 `-DGTRADER_CTP_INCLUDE` 指向同一平台、同一版本的四份原始头文件所在目录。除交易接口使用的三份文件外，还需要 `ThostFtdcMdApi.h`。两套接口使用独立会话。详见[行情接口和两库构建步骤](../market_data_api/README.md)。

| 平台 | 交易库 | 客户端接入 |
| --- | --- | --- |
| Linux | `thosttraderapi_se.so` | 链接 `-L目录 -l:thosttraderapi_se.so`，运行时搜索路径指向隔离目录 |
| Windows MSVC | `thosttraderapi_se.dll` | 链接同一次构建的 `thosttraderapi_se.lib`，将 DLL 与测试程序放在同一目录 |
| Windows LLVM-MinGW | `thosttraderapi_se.dll` | 链接同一次构建的 `libthosttraderapi_se.dll.a`，将 DLL 与测试程序放在同一目录 |

同一 CMake 工程中直接链接 `GTrader::TradingApi`。手工集成 Windows 客户端时，定义 `WIN32` 和 `ISLIB`，仅在编译交易 DLL 时定义 `LIB_TRADER_API_EXPORT`。客户端、动态库和导入库的架构及 C++ ABI 必须匹配。MSVC 和 MinGW 的 C++ 导入库不能混用。

### 完整平台中的交易接口

在项目根目录执行以下命令，SDK 指向三份交易头文件所在目录。构建机需要支持 C++20 的编译器、CMake 和 Python 3，客户端示例使用 C++17。

```sh
build="$HOME/Library/Caches/GTraderPlatform/trading-api/client"
cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DGTRADER_TRADER_API_INCLUDE="$SDK"
cmake --build "$build" --target trading_api_tests
ctest --test-dir "$build" -R '^(ctp_|gtrader_trading_api$)' --output-on-failure --no-tests=error
"$build/applications/trading_api/ctp_client_example"
```

macOS 生成 `thosttraderapi_se.dylib`。构建只读 SDK 头文件，不链接厂商库。完整平台未提供 SDK 时仍可构建内存模拟器和内核回归。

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

要接收私有推送，请在 `Init()` 前调用 `SubscribePrivateTopic(THOST_TERT_QUICK)`。省略订阅或显式指定 `THOST_TERT_NONE` 时，不推送委托、成交、交易通知、资金或持仓。普通报单仍按模拟规则处理，登录应答与主动查询仍可用。公共流单独订阅，QUICK 或 RESTART 会在登录后发送 `OnRtnInstrumentStatus`。

订阅后，登录成功先返回登录应答，再推送资金及已有的非空持仓。报单受理时推送冻结后的资金与受影响的已有持仓。模拟成交先回报成交和委托，再推送资金和多空持仓。快照覆盖旧值，不可与查询结果累加。空仓无持仓推送，重登后可用完整查询的空末包清除旧视图。

6.7.13 在每条原版私有回报前调用 `OnRtnPrivateSeqNo`。若在序号回调中注销或更换 SPI，本条回报停止投递，即使注销后立即用原地址重新注册。资金和持仓扩展快照不另占序号。6.7.10 没有序号回调。

### 离线算例

固定初始资金 1,000,000 CNY，合约乘数为 1，每手保证金 1,000 元，每手开仓手续费 1 元。最近一笔模拟成交价用于多空持仓盯市，不作为结算价。账户权益为期初资金加净入金及持仓盈亏，再减成交手续费，可用资金再减持仓保证金、冻结保证金及冻结手续费。缺少结算价时返回 DBL_MAX。只模拟开仓，每笔成交对应一条持仓明细，可按 TradeID 对照。最大报单量同时受内存风险预占、剩余容量和可用资金约束。

| 模拟事件 | 权益 | 可用 | 持仓保证金 | 冻结保证金 | 冻结手续费 | 持仓盈亏 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 登录 | 1,000,000 | 1,000,000 | 0 | 0 | 0 | 0 |
| 买入 3 手已受理 | 1,000,000 | 996,997 | 0 | 3,000 | 3 | 0 |
| 以 100 成交 1 手 | 999,999 | 996,997 | 1,000 | 2,000 | 2 | 0 |
| 再以 105 卖开并成交 1 手 | 1,000,003 | 996,001 | 2,000 | 2,000 | 2 | 5 |

撤单确认更新委托状态。内核尚未收到关闭迟到成交窗口的独立证明时，未成交余量继续冻结，资金和最大报单量查询保留该预占。

## 接口覆盖与错误处理

开发包的 `ctp_interfaces.md` 随实际使用的 SDK 生成，列出每个请求、输入结构、应答、输出结构及回放入口。两版 SDK 的全部 Req 都有对应处理逻辑。这里的计数按接口入口统计，具体支持的参数、状态转换及数据来源如下。

| SDK | 有离线处理逻辑的请求 | 只返回空集合 | 固定异步拒绝 | 原版 SPI | 只读回放 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 6.7.10 | 117 / 117 | 0 | 0 | 163 | 161 |
| 6.7.13 | 125 / 125 | 0 | 0 | 178 | 176 |

原 81 个固定拒绝和 13 个固定空集合的入口对应以下 6 组。查询会根据登录状态、请求字段和当前记录返回数据、空末包或错误。专项指令和银行流水在首次申请前允许没有记录。

| 6.7.13 增量 | 数量 | 处理规则与验证 |
| --- | ---: | --- |
| 认证、改密及不同登录方式 | 9 | [认证测试](auth_test.cpp)检查挑战签发、消费、错误值和改密后重新登录。6.7.10 无 GenSMSCode。 |
| 期权、组合、对冲、套利及套保 | 22 | [专项指令](DERIVATIVES.md)记录申请、撤销及推送，查询可追溯原单。6.7.10 不含套利和套保的 6 个入口。 |
| 银行及二级代理 | 11 | [银期说明](BANK.md)列出合成账户、资金限额、交易码、余额、流水和代理查询。 |
| 保证金、风险及产品组合 | 29 | [模型数据](MARGIN_MODELS.md)区分模拟参数与内存账簿，组合腿可与普通组合明细交叉核对。 |
| 汇率、费率和期权成本 | 10 | 本币为 CNY，只提供同币种汇率 1。期货保证金和开仓手续费与账簿一致，不收申报及撤单费。 |
| 目录、批撤、深度行情、结算及其他 | 13 | [客户端示例](catalog_test.cpp)覆盖批撤前后盘口变化、多行结算、投资单元、仓单、组合腿、经纪商参数和模拟监管通知。 |

### 认证联调

仅使用下表中的合成值。每个实例的交易口令和资金口令各自默认空。登录后可通过 `ReqUserPasswordUpdate` 和 `ReqTradingAccountPasswordUpdate` 将对应口令改成 `SIM-PASS-1` 或 `SIM-PASS-2`。旧口令须匹配，不可改成原值。应答不回显口令。用户可直接走普通登录，验证方式查询返回位掩码 7。三种附加验证入口均回调 `OnRspUserLogin`。

| 请求 | 离线联调行为 |
| --- | --- |
| ReqGenUserCaptcha → ReqUserLoginWithCaptcha | 返回 32×11 单色 BMP，按 CaptchaInfoLen 取原始字节。测试验证码 2468。 |
| ReqGenUserText → ReqUserLoginWithText | 返回递增 UserTextSeq。合成短信验证码 135790。 |
| ReqGenSMSCode → ReqUserLogin | 6.7.13 支持 SMSCode 字段。模拟生成时间为 09:00:00，使用相同短信值。 |
| ReqUserLoginWithOTP | 动态口令字段填入 864200，每实例仅提供一次测试机会。 |

图片和短信在身份与口令校验通过后消费一次，重新生成后可再次使用。普通登录成功也清除未使用的图片和短信。模拟器不调用认证平台、不发短信、不接受真实凭据。监管密钥和令牌接口返回明确带 SIM 标识的无效样例，只用于检查应答、私有推送及 KeyID 关联。令牌通知和银行余额通知需要私有订阅。

### 目录和数据依据

- SIM 交易所下设 TEST 产品组。合约目录包含 TEST99、只作组合腿的 TEST98、看涨期权 TEST99-C-100 和组合 TEST-SPD。交易类请求按各自支持范围受理。投资单元为 UNIT1，投资者 10。TEST98 有 1 手只读模拟仓单抵充记录，不计入普通期货余额。
- `ReqQryDepthMarketData` 按合约、交易所及产品类别筛选。普通限价单和期权双边报价分别按同价聚合前五档，撤销后从盘口移除。成交量、成交额、开高低、最新及均价只统计本实例已发生的普通成交。没有依据的报价、结算价等返回 DBL_MAX。
- `ReqBatchOrderAction` 要求账户与 SIM 交易所匹配。FrontID 和 SessionID 应同时省略或同时匹配。逐笔经过普通撤单路径，保留未决风险冻结。观察每笔 OnRtnOrder 和批次应答，失败前已完成的撤单不会回滚。专项申请需走专用撤销入口。
- `ReqQrySettlementInfo` 按交易日返回标注 SIM INTRADAY 的三段当日快照。按 SequenceNo 拼接 Content，核对资金、手续费、持仓盈亏和占用。无历史日结文件或正式结算效力。
- 期权成本为离线样例。乘数 1，执行价 100，最低保证金 500。按每手 1,000 减去看涨期权虚值额的一半，最低取 500。标的价取请求值或最近的模拟成交价，权利金取请求价格。缺失依据时相应金额为 DBL_MAX。期权开平各 1 元、行权 2 元只用于费率查询，专项申请不发生实际扣款。
- 原版错误码、密钥、短信、凭据、行情和交易所风控数据均未接入。模拟报错使用本地码。接口版本一致不保证覆盖所有原版业务分支。

[请求拒绝测试](negative_test.cpp)用每个原版请求验证空指针同步失败及未登录空请求的异步错误、请求号和末包。[无匹配查询](empty_queries_test.cpp)验证过滤、错户及空记录。[公告与通知](notice_test.cpp)验证公私有订阅、查询和解绑。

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
| ReqQryInstrument | OnRspQryInstrument | TEST99、TEST98、TEST99-C-100、TEST-SPD |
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

1. 通过 `CreateFtdcTraderApi()` 创建实例，使用 `RegisterSpi` 注册对象。交易模式用 `RegisterFront` 选择 `sim://offline`（挂单）或 `sim://partial`（每笔受理后按限价成交一手）。除专用回放和指定的 gt:// 回环网关地址外，其他地址触发 `OnFrontDisconnected`，不会发起网络请求。版本串为 `GTrader Offline Trader v1`。
2. 在 `Init()` 前调用 `SubscribePrivateTopic(THOST_TERT_QUICK)` 才会收到下述交易推送。也可选择 RESTART，新实例从空会话开始。RESUME 和指定序号恢复不可用。流目录、生产模式参数、公共流订阅、FENS 不授予交易权限。
3. 在 `OnFrontConnected` 中可先 `ReqAuthenticate`，再 `ReqUserLogin`。使用合成身份 `BrokerID=9999`、`UserID=InvestorID=10`，新实例口令留空，改密后使用相应模拟值。不要传入真实凭据。交易日固定为 20261229。可调用 `ReqSettlementInfoConfirm` 验证消息流程，无真实结算效力。
4. 普通报单合约为 TEST99，交易所 SIM，最小变动价位和合约乘数均为 1。报单使用 1 至 12 位正十进制 OrderRef，保留前导零，按数值去重。普通期货只接受投机、立即、当日有效、任意数量成交的限价开仓，买卖均支持。限价为 1 至 10 亿的整数，账户预占上限 100 手。
5. `ReqOrderInsert` 成功后观察 `OnRtnOrder` 和 `OnRtnTrade`，业务错误走 `OnRspOrderInsert`。撤单用 `ReqOrderAction`，指定 Delete，提供 FrontID、SessionID、OrderRef 或 ExchangeID、OrderSysID。两组都给出时必须一致。撤单请求与确认分开回报。失败走 `OnRspOrderAction`。
6. `ReqQryOrder`、`ReqQryTrade`、`ReqQryInvestorPosition` 返回内存明细，空结果回调空指针且 bIsLast 为真。持仓按多空分列，只包含当前实例的开仓成交。资金查询与主动推送共用相同快照。报单、成交及支持时间字段的专项查询使用 HH:MM:SS 闭区间，模拟时钟固定为 09:00:00。投资单元留空或指定 UNIT1。无跨日历史。
7. `ReqUserLogout` 不清空内存账簿。同实例重登后主动查询，勿重发在途委托。结束前停止提交、注销 SPI，调用一次 `Release()`。正常连接的 `Join()` 会等待线程退出。SPI 指针需保持有效至注销完成，回调参数只在本次回调有效。Qt 客户端复制字段后以排队连接交给 UI 线程。

请求返回 0 仅表示入队。-1 表示空参数或前置不可用，-2 表示队列已满，-4 在交易模拟模式中用于没有对应应答的四个系统信息注册与提交方法。同步失败没有应答。异步错误使用本地 9000 段错误码，非厂商错误码。回调在单一工作线程串行执行，可从回调继续提交。禁止阻塞等待同一线程的下一次回调。

## 适用范围

每实例独立模拟一个账户、一个交易日。普通开仓仍限 TEST99。容量为 128 个排队请求、256 笔已受理委托、累计 4096 手成交预算。内核保留撤单确认后的风险预占以容纳迟到成交。冲突证据冻结实例，仍可查询。没有真实撮合、平仓、跨实例共享风控、异步归档、断点恢复或生产授权。不得将多实例用于同一真实账户。

[内部离线驱动](src/internal/offline_trader_v1.hpp) 用于显式注入成交和撤单确认，复用 PreallocatedRiskOmsV1。仅模拟宿主可用 `DispatchWithAdmission` 在本次分发中取得新报单的请求号、槽位和预占标识。拒绝、非报单或未分发时清空结果。回执只用于关联，不授予外发权限，客户端接口不变。其 [C++17 示例](example.cpp) 和 [回归](trading_api_test.cpp) 使用手动分发。CTP 客户端只链接上述动态库，由它管理工作线程。
