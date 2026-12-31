# 五柜台离线支持、拒绝与未决矩阵

对应 [#480](https://github.com/spafee/GTraderPlatform/issues/480) 和 [#481](https://github.com/spafee/GTraderPlatform/issues/481)。[统一接口](OFFLINE_COUNTERS_V1.md)覆盖单腿期货、正价、整手、当日限价单及一档行情。下表的支持范围指本项目的离线适配器。柜台产品的其他能力、模拟账号权限、网络连通和实际受理均待单独验证。默认应用继续使用模拟柜台。

## 会话与原始身份

每个实例绑定单个账户、合约、交易日、交易段和行情来源。客户引用、柜台委托号、成交号分别保存，前导空格和零有意义。统一柜台委托号与成交号上限均为 80 字节，原生字段更短时按原生上限拒绝。报价时间与交易日分开核对。

| 协议 | 会话、账户与交易日 | 市场与合约 | 客户引用、委托与撤单定位 | 逐笔成交 |
|---|---|---|---|---|
| [CTP](../../applications/execution_projection/include/gtrader/execution_projection/ctp_protocol_v1.hpp) | 认证、交易和行情登录、结算确认。分别校验 BrokerID、UserID、InvestorID、AccountID、TradingDay | ExchangeID、ProductID、InstrumentID，核对 PriceTick、VolumeMultiple | 原 FrontID、SessionID 与递增的 1 至 12 位十进制 OrderRef，撤单核对 OrderSysID 和 OrderActionRef | TradeID，另核对 OrderRef、OrderSysID |
| [境外易盛 TAP](../../applications/execution_projection/include/gtrader/execution_projection/tap_protocol_v1.hpp) | 交易与行情分别就绪，核对 UserNo、AccountNo、TradeDate、账户状态和权限 | ExchangeNo、CommodityType、CommodityNo、ContractNo，核对币种、乘数、最小价位和开平模式 | RefString 关联原单，撤单使用 ServerFlag 与 OrderNo | MatchNo，成交无客户引用，按 ServerFlag 和 OrderNo 归属 |
| [IBKR TWS](IBKR_V1.md) | 单个 clientId、managedAccount、nextValidId。交易日、空仓起点和独占方向由上游提供 | FUT、conId、localSymbol、symbol、exchange、currency | 递增 orderId 与原 orderRef 对应，permId 核对柜台身份，撤单用原 orderId | 完整 execId，仅接受首版或测试数字编号 |
| [CQG WebAPI 2.303](CQG_V1.md) | 模拟登录校验协议版本、经纪商、用户、账号与 account_id、交易日和快照完成 | contract_id、合约代码、品种、MIC、价格比例 | cl_order_id、order_id、chain_order_id，撤单引用 orig_cl_order_id，撤单号保留 C- 前缀 | 正常成交事务中的 trade_id，核对缩放价格和原价 |
| [FIX 4.4](FIX_44_V1.md) | 本端及对端 CompID、账户 1、币种 15、交易日 75 或账务日 715 | Symbol 55、FUT、SecurityExchange 207，最小价位与交易状态标签需双边约定 | ClOrdID 11、OrderID 37，撤单带 OrigClOrdID 41 和独立 C 前缀撤单号 | ExecID 17，状态回报与逐笔共享编号空间。成交取 ExecType F |

## 交易能力与拒绝条件

下表列出协议能表达的最大范围。还需匹配交易段、当前授权、合约可交易状态、持仓规则、额度与容量。显式指定的开平动作不允许降级。五种适配器均可离线表达[原子改单](COUNTER_AMEND_V1.md)。需逐市场、逐账户另行授权，禁止用自动撤单后重报代替。协议编码、持仓预占和连续交易的端到端验证分别留证。单独通过字段转换测试不能证明某个平仓动作已获交易权限。

| 协议 | 可表达的动作 | 明确拒绝的例子 | 保留冻结、需进一步核实的例子 |
|---|---|---|---|
| CTP | 开、平、平今、平昨。实际按市场与持仓规则收窄 | 旧会话撤单、非绑定投资单元、无效报单引用、未知开平码 | 报撤请求只有错误信息、回调身份不符、累计成交与已收逐笔不一致 |
| 境外易盛 TAP | [N 不分开平、C 开平、T 另支持平今](TAP_TRADER_MODES_V1.md)，支持按交易员意图单笔转换 | 跨模式拆单、显式平昨、模式 C 下平今、未知或未核准净仓模式、缺少 ServerFlag 的撤单 | 原生会话号无对应请求、错误应答与原单冲突、快照期间交错的通知 |
| IBKR | 独占空仓起点，限定方向开仓 | 非指定方向、非整手、组合、分配账户、不匹配的 clientId | 缺少明确拒绝依据的 Inactive、成交更正、状态和原始条款无法配对 |
| CQG | 明确开仓指令，改单保留链号并核对新订单号 | 链号变化、未支持的开平指令、非整手、价格未对齐 | 未合并增量、失效字段、冲销或更正事件、快照范围不全 |
| FIX 4.4 | 本地约定子集的开仓、原单撤单 | 客户引用占用撤单前缀、账户或合约不符、坏帧、缺扩展字段 | 序号缺口、重传请求、冲突的 ExecID、无法配对的撤拒或更正 |

**拒绝与未决分开处理。** 本地拒绝不等于柜台拒绝。已有预占或可能外发的请求缺少确证时，保留未决。撤拒不代表撤成，累计量不能替代逐笔，重复逐笔不能产生第二次经济效果。核对报撤错误时保留原错误码并区分以下路径。

- [原生请求映射](../../applications/execution_projection/include/gtrader/execution_projection/counter_native_events_v1.hpp)按绑定、连接代号和原生编号查找平台事件。平台报单事件号与撤单请求号对应不同操作。即时失败可以没有原生编号。异步错误必须能关联原请求，歧义编号停用。
- CTP 的 OnRspOrderInsert 和 OnRspOrderAction 可使用回调请求号。OnErrRtnOrderInsert 和 OnErrRtnOrderAction 需使用单据中的 RequestID。所附单据与原始身份或条款不符时不交付可归属的错误。
- TAP 的 OnRspOrderAction 可能只有 sessionID 与错误码。须保留 SDK 返回的 sessionID，按本次连接映射原请求。若带操作类型、委托或账户，须一并匹配。订单通知与请求应答分别处理。
- [网关](../../applications/execution_projection/include/gtrader/execution_projection/offline_gateway_v1.hpp)收到归属一致的错误后记录 Pending 并限制新增风险。完全相同的重复错误不重复处理。错误不能代替终态委托或逐笔成交，身份冲突需要隔离。

撤单登记前核实原票、受理回报、柜台单号、未成交余量与撤单号。尚未受理时，即使 Pending 通知带有柜台单号，也不占撤单号。全成、已撤或撤单中通知早于对应逐笔时，暂不接收首次撤单。已有撤单的同号重试只允许幂等核对。

首次入账前用同一持仓规则预检交易回报与更正。独立终结凭证生效后，原成交的完全重复通知仍可去重。新的矛盾成交触发隔离，冻结和已入账数量维持原值，不能先修改资金和净仓再让持仓投影单独拒绝。按独立来源和原成交版本核准的更正另行处理。

## 五类只读查询

| 协议 | 合约 | 资金 | 持仓 | 委托和成交 |
|---|---|---|---|---|
| CTP | 合约、品种、最小价位、乘数和可交易状态 | 余额、可用、保证金、冻结明细及手续费 | 多空、今仓、期初昨仓、冻结量 | 逐类请求，按请求号和末页核对。允许查询原会话旧单 |
| 境外易盛 TAP | 品种和合约信息，另需可交易状态 | 币种组和币种分流，保留权益、余额、可用、总冻结等 | 按合约及 PositionNo 分明细，保留历史仓标志 | 委托与成交独立查询，平台请求号映射原生 sessionID，末页仅接受 Y 或 N |
| IBKR | reqContractDetails | 只取对应币种的 AvailableFunds | 有符号净仓，缺少今昨和冻结明细 | 委托需区分未结和已完成委托的结束通知，成交核对 execDetailsEnd |
| CQG | symbol_resolution_request | 当前余额、购买力、可选持仓保证金 | PositionStatus 内的 OpenPosition | 两类均来自订单范围，核对 TradeSnapshotCompletion 的订阅编号和范围 |
| FIX 4.4 | c / d | BB / BA，净值和保证金超额 | AN / AP，仅限单侧期初持仓 | AF / 8 和 AD / AE。Tag 912 须与末页一致，单独结束标志无效 |

TAP 每次登录对资金、持仓、委托、成交各发起一次初始化查询。驱动用 TapQueryMapV1 记录请求关系，核实完整末页并由消费方确认。账户级资金与持仓用 route 区分本绑定、同账户其他绑定和无效行。后续 update 只交付对应订阅的资金或持仓通知。快照期间收到的通知须另行留存核对。分流与解码不证明多账户全量快照及增量已合并。

缺失的金额和数量保持不可用。购买力、可用、权益、保证金超额不得相互填补。每次仅有一个统一查询在途，错页、超限或未完成结果不能作为完整数据交付。五类查询各自完成不证明[恢复所需的共同截止](../architecture/COUNTER-RECOVERY-ADAPTER.md)，只读重连也不恢复发送权。

## 风险与联合验收边界

| 责任 | 需要单列的证据 |
|---|---|
| [网关隔离](../../tests/counter_guard_v1_test.cpp) | 交易段与订单号相同时仍须匹配签发实例。错投提交、错投撤单不改变目标订单。资金查询错误时限制新增风险，保留有权撤单及可信回报处理 |
| [持仓风险](../../applications/execution_projection/include/gtrader/execution_projection/counter_position_risk_v1.hpp) | 买平使用空仓，卖平使用多仓。平今、平昨分别占用对应可平量。普通平仓必须有核准的今昨优先顺序。拒绝、撤余和冲销不单独解除未决，核对终结、数量、截止及迟报窗口 |
| [原单保护](../../tests/memory_business_group_v1_test.cpp) | 全成冲销、旧槽复用后，恢复预占、原单在场和本次保护性撤单授权须分别证明。只允许对原单申请一次。记录请求不证明柜台已撤成 |
| [成交容量](../../applications/execution_projection/include/gtrader/execution_projection/offline_order_v1.hpp) | 旧候选每单固定 32 条。本轮使用绑定内预分配的成交账，按每手一条的保守边界预留，FIX 状态容量按订单容量的 8 倍另计。分别测试第 32、33 笔、配置边界和耗尽时在途保护。不能混同核心活跃槽、累计委托和成交明细预算 |
| [跨段联合验收](https://github.com/spafee/GTraderPlatform/issues/482) | [联合路由](COUNTER_ROUTES_V1.md)按同批样本核对各柜台回报、费用和结算，单独验证共享额度、原单映射、日切和迟报。核心模拟负载结果不能代替五柜台验收 |

## 验证层次

| 层次 | 可复验的内容 | 尚需独立验证 |
|---|---|---|
| 默认构建 | 公共模型、模拟网关、IBKR 与 CQG 类型投影、FIX ASCII 帧和应用消息 | 缺少厂商文件时，不能计入对应 SDK 的覆盖 |
| CTP 和 TAP | 分别配置 GTRADER_CTP_INCLUDE 与 GTRADER_TAP_INCLUDE，运行 CTP_offline 和 TAP_offline，使用外部数据头和合成报文 | 厂商二进制、认证、实际字段、请求调度、回调时序与账号权限 |
| IBKR | 配置 GTRADER_IBKR_INCLUDE 核验 C++ 数据类型。GTRADER_TEST_IBKR_ORDER 可额外构造关闭发送的 Order 预览 | 授权版本、Decimal 库、TWS 或 IB Gateway 进程、原生回调配对 |
| CQG | GTRADER_CQG_DESCRIPTOR 加本地 Protobuf 工具链，核对九类出站消息，解析带完成标志的单帧资金或单条持仓样本 | WebSocket、真实登录、其他原始消息、多帧与增量合并 |
| FIX 4.4 | 单帧编解码、约定的会话和应用消息、交易及五类查询 | 每个对手方的字典、认证、网络、自动心跳与超时、持久会话和恢复认证 |

按 [#337](https://github.com/spafee/GTraderPlatform/issues/337) 的依赖顺序先复核 [#476](https://github.com/spafee/GTraderPlatform/pull/476)，再以合后的实际主干复验 [#478](https://github.com/spafee/GTraderPlatform/pull/478) 及后续增量。按提交分别留存默认构建、可选 SDK、未运行项与主干复验结果。性能验收仅采用 GitHub 托管 Ubuntu Release 上实际执行的适用门槛。
