# IBKR TWS 离线期货接入

本适配使用 TWS API 与 IB Gateway 共用的回调语义。没有 TWS/IB Gateway 进程、EClient、网络握手、账号密码或发送权。默认构建使用 [IbkrProtocol](../../applications/execution_projection/include/gtrader/execution_projection/ibkr_protocol_v1.hpp) 的值类型，按 [统一接口](OFFLINE_COUNTERS_V1.md) 在内存中重放合成数据。可选的 [IbkrTwsV1](../../applications/execution_projection/include/gtrader/execution_projection/ibkr_tws_v1.hpp) 核验 C++ SDK 数据类型。

## 模型约束

| 来源 | 处理 |
|---|---|
| 已连接、managedAccounts、nextValidId | 每个实例绑定单个正 clientId、一个受管账户和已解析的 FUT 合约。上游独立提供交易日、用户、空仓起点、单向开仓策略及独占许可。模拟用户与交易日不由 TWS 自动推导。重新连接不能恢复发送权。 |
| reqContractDetails | 校验 conId、localSymbol、symbol、exchange、currency、minTick 和 multiplier。本场景要求固定最小价位、明确可交易状态。拒绝连续期货、组合及模糊合约。 |
| tickByTickBidAsk | 同一订阅号的完整买卖一档快照。拒绝旧订阅、空量、价格越界和异常标志。 |
| placeOrder、cancelOrder | 仅支持正价、整手、DAY、LMT。把十进制 orderRef 解析为本客户的 orderId，保留原串及前导零。新单编号不低于 nextValidId 且严格递增。撤单按原 orderId 定位，不用 permId 代替。 |
| [改单](NATIVE_AMEND_V1.md) | 用原账户、合约、clientId、orderId 和 orderRef 构造一条 placeOrder，保留方向和有效期。新总手数包含已成部分。具体规则见 [IBKR Modifying Orders](https://www.interactivebrokers.com/docs/tws-api/doc/orders/modify-order)。 |
| openOrder、orderStatus | 状态和已配对的同一版本委托条款共同输入。以账户、clientId、orderId、orderRef、permId 和合约校验身份。只有同时得到明确的逐单拒绝信息时才把 Inactive 视为拒单。改单拒绝仅接受已确证关联的[错误 105](https://www.interactivebrokers.com/docs/tws-api/doc/error/codes)及原单仍有效的独立证据。累计成交不生成逐笔成交。 |
| execDetails | BOT 与 SLD 分别表示买与卖。保留完整 execId。只接受本模型中的单腿初始版本和用例专用纯数字编号，更正、强平、组合或冲突保持冻结，待独立查证。 |
| reqPositions | 有符号净仓转为方向和绝对手数。无今昨仓和冻结明细时保持缺失。空查询与尚未收到 positionEnd 分开。 |
| reqAccountSummary | 仅读取已绑定币种的 AvailableFunds，按十进制文本准确转成最小货币单位。不可推断余额、净清算价值、购买力和可开手数。 |
| 委托和成交查询 | 委托需要分别观察 openOrderEnd 和 completedOrdersEnd，成交观察 execDetailsEnd。无原生请求号的回调由单一在途请求上下文关联。当前用例显式注入末页和连接代号，未证明历史覆盖、断线缺失窗口或共同截止。 |

IBKR 净仓可能抵消旧仓。上游必须事先独立验证空仓、无其他在途和唯一方向，运行中禁止其他入口修改同一账户合约。若不能证明，停发并核账。当前适配不处理反向平仓、组合、分配账户、价格分档、跨币种折算、拆分或更正自动入账。

## 复验范围

[共享回归](../../tests/counter_scenario_v1.hpp) 与 [IBKR 专项用例](../../tests/ibkr_protocol_fixture_v1.hpp) 覆盖两个并发在途订单、交错回报、重复成交、撤余后冻结、撤销旧订阅、回调身份冲突、缺末页屏蔽、单向交易约束和异常数据。

本机可选测试使用 [C++ 数据头副本 7799ca41](https://github.com/ndavidson19/tws-api/tree/7799ca41ed907c8072d91decd60c900377bc736f/api)。没有提交厂商文件或执行安装器。实际接入时需使用经授权且与 TWS 版本匹配的 [IBKR SDK](https://download2.interactivebrokers.com/installers/tws-api/index.html)。将包含 Contract.h、Order.h、Execution.h 和 TickAttribBidAsk.h 的目录作为外部头文件目录。测试实际构造合约、行情标志和成交结构，启用 GTRADER_TEST_IBKR_ORDER 后额外编译同目录的 SoftDollarTier.cpp，在本地构造 Order 并检查预览与状态关联，预览固定 transmit=false。Decimal 是由 SDK 转换的数量，测试只使用合成记号验证缺失值和转换失败，未核验厂商十进制二进制库。尚需独立验证原生请求分发、回调线程隔离、状态和条款配对、市场授权以及账户实际能力。

参考 [TWS API 说明](https://www.interactivebrokers.com/docs/tws-api/doc/introduction)、[委托状态](https://www.interactivebrokers.com/docs/tws-api/doc/order-management/order-status)、[成交与更正](https://www.interactivebrokers.com/docs/tws-api/doc/order-management/execution-details)、[账户摘要](https://www.interactivebrokers.com/docs/tws-api/doc/accounts/summary) 与 [持仓](https://www.interactivebrokers.com/docs/tws-api/doc/accounts/positions)。


### 本地运行

```sh
cmake -S . -B ../ibkr-sim -DGTRADER_IBKR_INCLUDE="$TWS_CPP_HEADERS" -DGTRADER_TEST_IBKR_ORDER=ON
cmake --build ../ibkr-sim --target gtrader_ibkr_counter_v1_test gtrader_ibkr_tws_v1_test
ctest --test-dir ../ibkr-sim --output-on-failure -R '^ibkr_(counter|tws)_v1$'
```

仅有头文件时省略 GTRADER_TEST_IBKR_ORDER。未指定 TWS 头文件目录时，仅构建并运行 ibkr_counter_v1。
