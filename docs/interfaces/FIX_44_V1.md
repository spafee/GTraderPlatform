# 其他柜台的 FIX 4.4 离线接入

[FixProtocol](../../applications/execution_projection/include/gtrader/execution_projection/fix_protocol_v1.hpp) 与其他柜台共用 [ContinuousCounterV1](OFFLINE_COUNTERS_V1.md) 的订单所有者、风险预占与只读查询。这里实现单账户、单合约、单交易日、单腿期货、整手、正价、DAY 限价开仓的消息子集。测试在内存中注入完整的 ASCII 报文。接入其他柜台前，先核准该柜台的会话配置、数据字典、账户权限和消息样例。

## 接入一个新对手方

1. 使用 `Vendor::Fix`。以 `Binding.user` 作为本端 SenderCompID，`broker` 作为对端 TargetCompID，两者必须不同。日内只用一个已绑定的交易及资金账户。Symbol 必须唯一指向当月合约，SecurityType 为 FUT，SecurityExchange 对应绑定市场。无法唯一识别的代码需要先适配合约字典。
2. 按对端约定配置 `fix::Login` 的独立收发起始序号、心跳间隔、模拟 UTC 时钟、最小价位与可交易状态两个自定义标签。两个标签都须至少为 5000 且互异。示例用 9001/9002，另一组测试用 9201/9202。最小价位是十进制数，可交易状态为 Y/N。这些编号只用于测试，不能默认其他柜台支持。收发时间只接受 UTC 的 `YYYYMMDD-HH:MM:SS` 或 `YYYYMMDD-HH:MM:SS.sss`。每个数字位置均检查 ASCII 十进制字符，日期按交易日历的公历规则核验，小时限 00 至 23，分秒限 00 至 59。
3. 将带 SOH 分隔符的完整 Logon 响应交给 `login`。离线驱动可读取本端 Logon 样本。逐条把消息交给相应入口，驱动负责按会话顺序分发，查询应答带原请求的 `Page`。合约资料通过后，应用桥接还需独立模拟许可。
4. 一次成功的出站操作产生一帧。立即读取 `protocol().outbound()`，若需保留则复制。返回值只在下一次构帧或会话重置前有效。失败和重入不能触发重新发送。入站的 `Text` 只在该次同步调用中借用。
5. 为新的柜台准备去标识样例，逐项检查合约识别、客户引用、回报状态、成交更正、查询完成和断线行为。对端仅提供增量行情、独立行情会话、不同开平字段或其他协议版本时，先增加相应的映射和测试。

## 支持的报文

| 场景 | 出站与入站 | 本版本核验的主要内容 |
|---|---|---|
| 会话 | A、0、1、5 | CompID、MsgSeqNum、SendingTime、心跳间隔。TestRequest 触发带原 TestReqID 的 Heartbeat。Logout 后断开 |
| 订阅及退订 | V / W | MDReqID、合约、两条连续的买卖一档价量组，只接收完整快照 |
| 报单与撤单 | D、F / 8 | 客户引用最多 50 字节，保留 C 前缀给独立撤单号。核对 OrigClOrdID、OrderID、方向、限价、生效总量及交易日 |
| 原子改单 | G / 8、9 | 一次原生请求，按前后客户引用及不变的系统单号关联。只有确认生效后才切换价量和客户引用 |
| 成交 | 8，ExecType 为 F | ExecID 与委托状态回报共享命名空间。核对 LastQty、LastPx、CumQty、LeavesQty 和已入账数量。逐笔入账，累计量不能代替逐笔 |
| 合约 | c / d | SecurityReqID、SecurityResponseType、乘数、币种和两个约定标签，单条应答 |
| 资金 | BB / BA | CollInquiryID、账户、币种、账务日、已分配状态。TotalNetValue 与 MarginExcess 分开保留，余额和可用资金缺失 |
| 持仓 | AN / AP | PosReqID、账户、合约、账务日，单条单向 SOD 期初持仓。不能据此推算实时持仓、今仓或冻结量 |
| 委托 | AF / 8 | MassStatusReqID 与 ExecType I，独立于交易推送 |
| 成交查询 | AD / AE | TradeRequestID、此前已报、单边、原始成交。拒绝撤销和更正 |

资金、委托、成交查询的 912 与调用方末页标志必须一致。只接受携带数据的最后一页。空行、人工结束或未知的零结果协议不会交付部分数据。所有查询只读，不能证明共同恢复截止。

## 原子改单

默认关闭。仅在离线驱动为该绑定显式授予 `Permit::atomic_amend` 时，才可通过交易桥接发起改单。每笔订单同时最多有一个未决请求。使用 `working(ticket)` 读取生效版本和累计成交，提交时指定该版本、独立请求号、未使用的新引用、目标总手数及限价跳数。目标总量包含此前成交，必须大于已成且不高于原授权总量，价格不得越过原授权限价。减量不自动释放原预占。

- [G 请求](https://www.onixs.biz/fix-dictionary/4.4/msgType_G_71.html)只发一帧。41 取最近一次生效的客户引用，11 为本次新引用，37 沿用原系统单号。38 和 44 即使只改其一也同时发送。不会拆成先撤后报。
- [8 执行报告](https://www.onixs.biz/fix-dictionary/4.4/msgType_8_8.html)的 150 和 39 同为 E 时只标记待处理，价量仍按原有效条款核对。150 为 5 时，39 必须与累计成交一致，未成交用 0，部分成交用 1。14 是全链累计量，151 等于总量减累计量，17 与状态及逐笔共享唯一标识。确认后再次改单及撤单引用新 41，逐笔引用新 11。已有成交的相同副本仍按原引用去重。
- [9 拒绝](https://www.onixs.biz/fix-dictionary/4.4/msgType_9_9.html)只接收 434 为 2、39 为 0 或 1 的改单拒绝。要求 1、37、11、41 和 102，另可携带 58 及合法的 60。接受原因码 0、2、3、5、6、99。原生 0 代表为时已晚，统一错误值记为 -1。未知原单、批撤或冲突字段无法作为明确结果。

改单回报单独交给 `amend_report`。待处理期间的逐笔仍须按当时生效的引用、价量和 39 为 1 或 2 的成交格式上送。待处理状态和成交混在同一帧、系统单号变化、强制改号、柜台自行调整价格或数量均不在本子集内。证据冲突时隔离并保留风险，不能据此盲重发。

复核[原子改单专项](COUNTER_LOAD_V1.md#原子改单专项)时，单看 `vendor=FIX` 的 40,000 个样本。D→E 包含旧条款核对、模拟确认构帧、入站解析和版本切换，A→E 还包含排队、提交和离线接收。两项分别从原始样本计算，不能相减两个 P99 来估算分段耗时。两者均为离线诊断。

编解码时用位图检查 269 以下的单值标签是否重复，行情组和扩展标签仍按原规则逐项校验。状态和成交共用的 [ExecID 索引](../../applications/execution_projection/include/gtrader/execution_projection/offline_order_v1.hpp)按原始字节顺序比较文本编号的前 8 字节，完整编号仍参与匹配。新状态只需一次插入，重复时须核对归属。即使状态额度耗尽，也能识别同一归属的重放，且不能占用成交预留。

## 限制与验证

[编解码](../../applications/execution_projection/include/gtrader/execution_projection/fix_frame_v1.hpp) 上限为每条 4096 字节、96 个字段，校验 BodyLength、CheckSum、单值标签和行情组次序。仅实现本协议使用的字段约束，没有加载完整对端字典。拒绝二进制字段。会话按订单容量的 8 倍另计状态标识，成交明细按绑定预算预留，保留更正所需空间。未覆盖的状态或成交超限保持未决。

[会话](../../applications/execution_projection/include/gtrader/execution_projection/fix_session_v1.hpp) 只模拟顺序收发。错端点、坏帧、序号缺口、重放标记、重置和 ResendRequest 触发隔离，保留未决。没有 TCP/TLS、真实认证、自动心跳与超时、会话持久化、重传、跨日重建或柜台认证。协议参考 [FIX 会话规范](https://www.fixtrading.org/wp-content/uploads/download-manager-files/FIX_Session_Layer_June_2020.pdf) 和 [QuickFIX 4.4 字典](https://github.com/quickfix/quickfix/blob/master/spec/FIX44.xml)。

参见[帧边界测试](../../tests/fix_frame_v1_test.cpp)、[交易流程](../../tests/fix_counter_v1_test.cpp)、[改单报文](../../tests/fix_amend_v1_test.cpp)、[改单与回演](../../tests/fix_amend_route_v1_test.cpp)、[五类查询和会话](../../tests/fix_query_v1_test.cpp)及[三路同号隔离](../../tests/counter_isolation_v1_test.cpp)。默认测试命令见[统一说明](OFFLINE_COUNTERS_V1.md#编译与复验)。
