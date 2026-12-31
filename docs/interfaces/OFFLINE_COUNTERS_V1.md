# 统一柜台接口与期货业务模型 v1

关联 #337、#397、#398、#396。适用范围为 CTP、境外易盛 TAP、IBKR、CQG 和 FIX 4.4 的单腿期货离线模拟。CTP 和 TAP 使用外部数据头。输入为合成的登录响应、行情、查询页和订单回报，输出为内存中的请求结构、协议报文和平台事实。无厂商 API 实例、网络连接、凭据或真实发送权。默认持续应用仍使用原模拟柜台。

独立的 [ReadOnlyMarketV1](../../applications/execution_projection/include/gtrader/execution_projection/readonly_market_v1.hpp) 也实现 `IMarketDataGateway`。它由[模拟行情驱动](../../tools/counter_readonly/README.md#统一行情接口)交付 CTP 与 TAP 行情回调，复用一档模型。它只提供订阅、最新一档和退订，不进入下方交易链路。

## 组件与调用顺序

- [业务模型](../../applications/execution_projection/include/gtrader/execution_projection/counter_model_v1.hpp)统一账户、合约、交易日、订单、成交、持仓与资金。沿用平台的 MarketReferenceV1、MemoryScopeV1、NormalizedTopOfBookV1 和 MemoryRouteFactV1。所有标识原样保留空格与前导零，超过字段上限时拒绝。
- [四类接口](../../applications/execution_projection/include/gtrader/execution_projection/counter_gateway_v1.hpp)分别负责会话、行情、交易和查询。驱动程序按原生类型向 [OfflineGatewayV1](../../applications/execution_projection/include/gtrader/execution_projection/offline_gateway_v1.hpp) 交付回调。SDK 类型仅在具体协议和驱动端使用。
- 应用层选用 [ContinuousCounterV1](../../applications/execution_projection/include/gtrader/execution_projection/continuous_counter_v1.hpp) 并指定 CtpProtocol、TapProtocol、IbkrProtocol、CqgProtocol 或 FixProtocol。它拥有离线网关与连续交易实例，对外只接收行情、订单句柄和原生通知。报撤单命令取自原交易所有者，回报经原句柄与原作用域入账。不得绕开所有者直接构造授权命令。
- [CTP、TAP、IBKR、CQG 共用的完整示例](../../tests/counter_scenario_v1.hpp)和 [FIX 报文示例](../../tests/fix_counter_v1_test.cpp)覆盖以下顺序。下图中的登录、授权与通知全部为测试输入。

```mermaid
sequenceDiagram
  participant S as 离线场景
  participant G as 统一柜台
  participant O as 连续交易核心
  S->>G: 绑定配置、连接代号、交易与行情登录结果
  S->>G: 查询并核对合约，提供独立模拟授权
  S->>G: 订阅并注入原生一档行情
  G->>O: 标准行情、策略判断与风险预占
  O-->>G: 保留订单句柄
  S->>G: 句柄、客户引用
  G->>O: 提交原订单
  O-->>G: 已提交事实
  G-->>S: 原生限价单结构
  S->>G: 委托、成交、撤单结果
  G->>O: 共享来源序号与原始命令关联的事实
  O-->>G: 已处理
  S->>G: 断线、递增连接代号、重新登录
  G-->>S: 只允许查询和观察
```

## 身份与业务口径

柜台标识 `Id` 以固定 80 字节载荷和 1 字节实际长度保存。禁止嵌入 NUL，满长标识不附加结束符。使用 `view()` 的显式长度，客户引用仍受 50 字节及各协议更短的限制。进程内布局已变，须同步重编包含这些类型的库和调用方。柜台流水仍按原有字段格式编码，不能把对象内存当作归档格式。

FIX 解码先按原报文的 BodyLength 确定正文边界，正文内严格检查标签、值和行情组，最后校验固定 7 字节的 CheckSum 字段。视图继续借用原缓冲区，保留长度字段的前导零及每个字段的位置。整帧通过后才能查询任何字段。

每个网关订单槽只保存一份原始报单指令，另存订单票据、原始客户引用和开平标志。调用方提交后可以立即复用输入缓冲区。改单确认会切换生效条款。重复回报与成交更正仍按该笔成交发生时的订单版本核验，例如首次改单前的成交沿用原单限价。

| 领域 | CTP | 境外易盛 TAP |
|---|---|---|
| 会话 | 校验认证、交易和行情登录、结算确认、交易日、前置、会话及 MaxOrderRef | 区分交易和行情就绪，校验交易日、用户、账户状态和交易权限 |
| 账户 | 区分 BrokerID、UserID、InvestorID、AccountID，限空投资单元 | 区分 UserNo、AccountNo，绑定资金账户、币种组及币种 |
| 合约 | ExchangeID、ProductID、InstrumentID、PriceTick、VolumeMultiple | ExchangeNo、CommodityNo、ContractNo，结合品种与合约信息核对最小价位、乘数及开平模式，另需提供可交易状态 |
| 行情 | TradingDay、UpdateTime、UpdateMillisec、一档买卖价量 | 合约、币种、连续交易状态、DateTimeStamp、一档买卖价量。墙上日期可与交易日不同 |
| 委托 | 原会话、1 至 12 位递增十进制 OrderRef。撤单再校验 OrderSysID | RefString 关联，撤单使用 ServerFlag 与 OrderNo |
| 成交 | OrderRef、OrderSysID、TradeID | 无客户引用，按 ServerFlag 与 OrderNo 定位，以 MatchNo 去重 |
| 原生开平字段 | 开、平、平今、平昨 | [N、开、平、平今](TAP_TRADER_MODES_V1.md)。按品种核对，拒绝显式平昨和未核准的净仓规则 |
| 持仓 | 多空、今仓、期初昨仓、冻结量分列 | 按 PositionNo 分明细，保留历史仓标志。缺失冻结量与期初数量保持不可用 |
| 资金 | 余额、可用、保证金、冻结保证金、冻结资金、冻结手续费、手续费 | 另保留独立权益和总冻结。缺少独立冻结资金字段时保持不可用 |

| 适配及复验 | 订单与成交身份 | 资金口径及限制 |
|---|---|---|
| [IBKR TWS API](IBKR_V1.md) | clientId、orderId、orderRef、permId、execId | AvailableFunds，须独占空仓起点和单向开仓 |
| [CQG WebAPI](CQG_V1.md) | account_id、contract_id、cl_order_id、order_id、chain_order_id、trade_id | 当前余额、购买力和可选持仓保证金。改单后按稳定链号与版本委托号核对 |
| [其他柜台的 FIX 4.4](FIX_44_V1.md) | 双方 CompID、ClOrdID、OrigClOrdID、OrderID、ExecID | 净值与保证金超额单列。按柜台约定配置合约扩展标签 |

资金模型中的余额和可用现均为可选值，调用方先检查字段存在性。保留原始柜台委托号与成交号各最多 80 字节。每路绑定拥有独立的会话、请求、索引和回报序号。[三路隔离回归](../../tests/counter_isolation_v1_test.cpp)使用相同订单、委托和成交号交错注入三家回报，验证错账户回报仅隔离对应实例。

所有价格按绑定的最小价位换算为整数跳数，金额按绑定币种换算为有符号最小货币单位。拒绝非有限值、超界或不对齐的值。测试价格、数量、手续费与时间均为合成数据，不可作为交易所合约参数使用。行情序号与纳秒时钟由独立模拟源提供，不从柜台时间猜测时区或合成网络延迟。

## 边界与故障处理

1. [多账户与跨段控制器](COUNTER_ROUTES_V1.md)统一分配策略路由。每个适配器绑定一个交易段、单账户、单合约、单来源序列，支持多笔同时在途。接入时由上游独立核准期初仓位、资金、唯一授权、客户引用及全局不重叠的事件号段。配置与交易核心不一致时拒绝启动。会话成功只进入待同步状态。应用桥接还要求合约核验和匹配的独立模拟许可。已知停牌时拦截新增风险，仍处理撤单及回报。
2. [支持与拒绝矩阵](COUNTER_MATRIX_V1.md)列出五种协议的身份、查询、原始错误及开平权限。策略绑定开平意图，CTP 和 TAP 按市场规则及已核准的多空今昨仓预占。普通平仓须显式指定今昨优先级，超额拒绝。清算前保守沿用统一每手资金和费用预占。单独的平仓终结证明仅解冻可平量，不直接调整现金或恢复权限。[原子改单](COUNTER_AMEND_V1.md)在原审批范围内单独授权。实际计费和汇率折算未覆盖。
3. 每笔预约按整单手数预留独立成交记录，默认容量为订单数乘每单手数，可通过 fill_budget 收紧。更正后新增成交和 FIX 状态另计，早到成交默认缓存 16 条，超限保留未决。跨实例同号句柄不可互用。资金查询异常限制新增风险，保留匹配回报和有权撤单。身份冲突、编码失败、断线等未决不释放冻结。已激活会话断线后只读，禁止重发。
4. 合约、资金、持仓、委托、成交五类查询每次仅有一个在途。按连接代号、查询类型和请求号核对每页，错误、溢出或错页不交付部分结果。TAP 末页必须显式识别 Y 或 N。新请求或失联后原视图失效。查询可读原会话订单，不能把旧推送用于新会话。查询结果不驱动资金更新、复发或解冻。各自末页不证明[恢复所需的共同截止与完整性](../architecture/COUNTER-RECOVERY-ADAPTER.md)。
5. [独立汇总核账](COUNTER_CUT_V1.md)按账户核对全部绑定。资金一户一次，持仓按市场和合约分别核对。委托使用最终生效条款，成交使用各自历史版本。

## 编译与复验

无需 SDK 的新增回归可在仓库根目录执行。IBKR C++ 头文件检查和 CQG 官方描述符验证分别按上表链接启用。

```sh
cmake -S . -B ../global-counter-build -DCMAKE_BUILD_TYPE=Release
cmake --build ../global-counter-build -j4 --target gtrader_counter_isolation_v1_test \
  gtrader_ibkr_counter_v1_test gtrader_cqg_counter_v1_test gtrader_fix_frame_v1_test \
  gtrader_fix_counter_v1_test gtrader_fix_query_v1_test
ctest --test-dir ../global-counter-build --output-on-failure \
  -R '^(counter_isolation|ibkr_counter|cqg_counter|fix_frame|fix_counter|fix_query)_v1$'
```

本机使用 CTP 6.7.10 20250422 Linux64 数据头和 [vnpy_tap 所附外盘头文件](https://github.com/vnpy/vnpy_tap/tree/c05ccfeedcc293befe85ffaafdf39d9e499650a7/vnpy_tap/api/include/tap)。分别指定包含 ThostFtdcUserApiStruct.h 以及 iTapTradeAPIDataType.h、TapQuoteAPIDataType.h 的目录。不提交 SDK 或链接厂商库。可选 CMake 接口目标为 gtrader_CTP_counter_sim 和 gtrader_TAP_counter_sim。

```sh
cmake -S . -B ../counter-build -DCMAKE_BUILD_TYPE=Release \
  -DGTRADER_CTP_INCLUDE="$CTP_HEADERS" -DGTRADER_TAP_INCLUDE="$TAP_HEADERS"
cmake --build ../counter-build -j4 --target gtrader_offline_order_v1_test \
  gtrader_unified_counter_v1_test gtrader_CTP_offline_test gtrader_TAP_offline_test \
  gtrader_continuous_trading_v1_test gtrader_memory_business_group_v1_test
ctest --test-dir ../counter-build --output-on-failure \
  -R '^(offline_order_v1|unified_counter_v1|CTP_offline|TAP_offline|continuous_trading_v1|memory_business_group_v1)$'
```

无 SDK 时另有默认测试 offline_order_v1 和 unified_counter_v1，包含标准模型、控制权、停牌、分页、交错成交、冲突和连续交易桥接。两项厂商测试须单独确认实际注册和执行。验收样本为两笔各 4 手，第二笔全成、第一笔成交 1 手后撤余，最终持仓 5 手、未决冻结 3 手。查询与重连不改变这个结果。未验证厂商二进制兼容、实际回调顺序、网络联调、柜台受理、生产性能或异机接管。
