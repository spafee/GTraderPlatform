# 其他柜台的 FIX 4.4 离线接入

[FixProtocol](../../applications/execution_projection/include/gtrader/execution_projection/fix_protocol_v1.hpp) 与其他柜台共用 [ContinuousCounterV1](OFFLINE_COUNTERS_V1.md) 的订单所有者、风险预占与只读查询。这里实现单账户、单合约、单交易日、单腿期货、整手、正价、DAY 限价开仓的消息子集。测试在内存中注入完整的 ASCII 报文。接入其他柜台前，先核准该柜台的会话配置、数据字典、账户权限和消息样例。

## 接入一个新对手方

1. 使用 `Vendor::Fix`。以 `Binding.user` 作为本端 SenderCompID，`broker` 作为对端 TargetCompID，两者必须不同。日内只用一个已绑定的交易及资金账户。Symbol 必须唯一指向当月合约，SecurityType 为 FUT，SecurityExchange 对应绑定市场。无法唯一识别的代码需要先适配合约字典。
2. 按对端约定配置 `fix::Login` 的独立收发起始序号、心跳间隔、模拟 UTC 时钟、最小价位与可交易状态两个自定义标签。两个标签都须至少为 5000 且互异。示例用 9001/9002，另一组测试用 9201/9202。最小价位是十进制数，可交易状态为 Y/N。这些编号只用于测试，不能默认其他柜台支持。
3. 将带 SOH 分隔符的完整 Logon 响应交给 `login`。离线驱动可读取本端 Logon 样本。逐条把消息交给相应入口，驱动负责按会话顺序分发，查询应答带原请求的 `Page`。合约资料通过后，应用桥接还需独立模拟许可。
4. 一次成功的出站操作产生一帧。立即读取 `protocol().outbound()`，若需保留则复制。返回值只在下一次构帧或会话重置前有效。失败和重入不能触发重新发送。入站的 `Text` 只在该次同步调用中借用。
5. 为新的柜台准备去标识样例，逐项检查合约识别、客户引用、回报状态、成交更正、查询完成和断线行为。对端仅提供增量行情、独立行情会话、不同开平字段或其他协议版本时，先增加相应的映射和测试。

## 支持的报文

| 场景 | 出站与入站 | 本版本核验的主要内容 |
|---|---|---|
| 会话 | A、0、1、5 | CompID、MsgSeqNum、SendingTime、心跳间隔。TestRequest 触发带原 TestReqID 的 Heartbeat。Logout 后断开 |
| 订阅及退订 | V / W | MDReqID、合约、两条连续的买卖一档价量组，只接收完整快照 |
| 报单与撤单 | D、F / 8 | 客户引用最多 50 字节，保留 C 前缀给独立撤单号。核对 OrigClOrdID、OrderID、方向、限价、原始手数及交易日 |
| 成交 | 8，ExecType 为 F | ExecID 与委托状态回报共享命名空间。核对 LastQty、LastPx、CumQty、LeavesQty 和已入账数量。逐笔入账，累计量不能代替逐笔 |
| 合约 | c / d | SecurityReqID、SecurityResponseType、乘数、币种和两个约定标签，单条应答 |
| 资金 | BB / BA | CollInquiryID、账户、币种、账务日、已分配状态。TotalNetValue 与 MarginExcess 分开保留，余额和可用资金缺失 |
| 持仓 | AN / AP | PosReqID、账户、合约、账务日，单条单向 SOD 期初持仓。不能据此推算实时持仓、今仓或冻结量 |
| 委托 | AF / 8 | MassStatusReqID 与 ExecType I，独立于交易推送 |
| 成交查询 | AD / AE | TradeRequestID、此前已报、单边、原始成交。拒绝撤销和更正 |

资金、委托、成交查询的 912 与调用方末页标志必须一致。只接受携带数据的最后一页。空行、人工结束或未知的零结果协议不会交付部分数据。所有查询只读，不能证明共同恢复截止。

## 限制与验证

[编解码](../../applications/execution_projection/include/gtrader/execution_projection/fix_frame_v1.hpp) 上限为每条 4096 字节、96 个字段，校验 BodyLength、CheckSum、单值标签和行情组次序。仅实现本协议使用的字段约束，没有加载完整对端字典。拒绝二进制字段。会话按订单容量的 8 倍另计状态标识，成交明细按绑定预算预留，保留更正所需空间。未覆盖的状态或成交超限保持未决。

[会话](../../applications/execution_projection/include/gtrader/execution_projection/fix_session_v1.hpp) 只模拟顺序收发。错端点、坏帧、序号缺口、重放标记、重置和 ResendRequest 触发隔离，保留未决。没有 TCP/TLS、真实认证、自动心跳与超时、会话持久化、重传、跨日重建或柜台认证。协议参考 [FIX 会话规范](https://www.fixtrading.org/wp-content/uploads/download-manager-files/FIX_Session_Layer_June_2020.pdf) 和 [QuickFIX 4.4 字典](https://github.com/quickfix/quickfix/blob/master/spec/FIX44.xml)。

参见[帧边界测试](../../tests/fix_frame_v1_test.cpp)、[交易流程](../../tests/fix_counter_v1_test.cpp)、[五类查询和会话](../../tests/fix_query_v1_test.cpp)及[三路同号隔离](../../tests/counter_isolation_v1_test.cpp)。默认测试命令见[统一说明](OFFLINE_COUNTERS_V1.md#编译与复验)。
