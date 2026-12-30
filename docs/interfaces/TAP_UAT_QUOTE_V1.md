# UAT 1.0 易盛行情交易状态

[TapProtocol](../../applications/execution_projection/include/gtrader/execution_projection/tap_protocol_v1.hpp) 默认只接受原生 `TradingState == '3'`。NYMEX CL2702 样本中的 NUL 字节表示缺失。买卖盘完整、订阅成功、合约可交易标志、历史报撤成功均不能证明当前处于连续交易。该样本仍缺少独立状态凭据。

## 原生状态来源的边界

- 本次 TapQuoteAPI 数据头 `TapQuoteAPIDataType.h` 的 `TapAPIQuoteWhole` 定义了集合竞价、撮合、连续交易、暂停和闭市。字符 `'0'`、空格、未知码和 NUL 是不同的输入。仅 NUL 可补证，其他非连续状态一概拒绝。
- iTapTrade 39.2 的 `iTapTradeAPI.h` 提供 `QryExchangeStateInfo`、`OnRspQryExchangeStateInfo`、`OnRtnExchangeStateInfo`。`iTapTradeAPIDataType.h` 的 `TapAPIExchangeStateInfoQryRsp` 和通知带交易所、品种类型、品种、交易所时间和状态，但缺少合约月、交易日、行情代和逐笔序号。请求编号只关联查询。不得把品种状态直接扩展到每份合约。
- 上述结论来自 SDK 头文件。没有验证柜台是否返回这些信息，也没有为 CL2702 配置任何授权来源。实际接入前须独立核实来源、合约覆盖、时间转换、快照完整性、通知连续性及暂停撤销机制。无法核实就维持默认拒绝。

## 离线补证契约

1. 模拟驱动在登录时用 `TapProtocol::Login::quote_authority` 固定独立状态源标识和最大年龄。默认均为空。网关提供实际连接代。缺少任一条件或尚未订阅均不能补证。重新登录清除之前的配置。
2. 驱动从原始 `TapAPIQuoteWhole` 构造 `TapProtocol::Depth`，仅在取得该笔独立状态时附加 `state_evidence`。原始字节保持不变。状态源须明确给出连续交易。附加证据与原生状态冲突时拒绝，原生明确暂停或闭市时也拒绝。
3. `TapQuoteStateV1` 核对登录和当前绑定的完整 `Scope`、交易日与日历修订、交易所、品种和合约。原始行情时间戳原文须一致，夜盘允许自然日与交易日不同。网关传入的 `Clock` 必须逐字段匹配该笔连接代、序号、交易所时间和接收时间。网关另校验序号连续，旧证据不能覆盖下一笔。
4. 在同一可信模拟时钟下，状态观察时间必须大于零，且满足 `observed_ns <= exchange_ns <= receive_ns <= now_ns < valid_until_ns` 和 `now_ns - observed_ns <= max_age_ns`。驱动须在本次调用采集当前时刻。交易入口 `ContinuousCounterV1::depth` 还要求 `now_ns` 与本次评估传入的 `now` 完全一致，接收时有效、评估时已过期的凭据无法生成预留。不能从报价时间倒填当前时刻。不得缓存后复用凭据或在收到暂停、断线、丢包后沿用旧状态。
5. `gateway.depth(clock, depth)` 走原行情入口，继续校验合约、币种、时间格式、价位和数量。无法通过的状态会触发现有行情保护。该检查只决定能否接收该笔行情，不授予下单权，也不改变净仓、风控或结算规则。

[离线用例](../../tests/tap_protocol_fixture_v1.hpp) 的 `quote_state()` 演示模拟状态源的显式注入。它使用合成数据，覆盖缺失状态、非连续状态、错配、过期、跨夜和网关复用旧证据。配置外部数据头 `GTRADER_TAP_INCLUDE` 后构建 `gtrader_TAP_offline_test`，运行 `ctest --test-dir <build> -R '^TAP_offline$' --output-on-failure`。仅依赖数据头，不链接柜台库。
