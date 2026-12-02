# P0 离线交易 owner 与 durable worker 边界验收设计

状态：用户于 2026-12-02 批准设计并授权直接实施。原设计基线为 main `6e8fa0ac93f608bf988a0c5f222cdffb60695013`；实施基线已合入 PR #102，为 main `13dc0dcfb12bca7cd8b1e4b63af1160ae621be3c`。关联 [Issue #73](https://github.com/spafee/GTraderPlatform/issues/73)、[Issue #4](https://github.com/spafee/GTraderPlatform/issues/4) 和 [Issue #5](https://github.com/spafee/GTraderPlatform/issues/5)。

## 意图与现状

Issue #73 要求交易业务 owner 线程只处理预加载内存状态，向后台 durable worker 非阻塞提交，并在可靠提交 ACK 后才允许模拟 Gateway 外发。`CommitGateV1` 已把 `PreallocatedRiskOmsV1` 与 `AsyncRiskOmsJournalWorkerV1` 连接；`AsyncGrc1OutboxWorkerV1` 已让 worker 写 GRO2 Ready/Unknown 并通过 `GatewayClaimQueueV1` 发布给 `AsyncSimulatedGatewayV1`；`AsyncIngressWorkerV1`、`OwnedIngressBridgeV1` 和 `AppliedIngressProjectionV1` 提供另一半离线入站/投影路径。PR #98–#100 已合并公共 SPSC 到两个业务域，四矩阵主线 CI 通过。

`grc2_causal_flow_v1_test.cpp` **已经**形成一次 GRC1 admission→模拟 Gateway fill→Ingress→Projection 的因果轨迹，并包含重启回放；本切片不重复开发那条业务语义。该测试的 route Ready/Claim 在测试线程直接调用同步 `DurableGrc1RouteOutboxV1`，入站后段使用 GRC2 storage owner；`async_grc1_outbox_gateway_v1_test.cpp` 验证 GRC1→异步 Outbox→模拟 Gateway，而 `ingress_projection_bridge_v1_test.cpp` 的报告由测试直接构造。尚没有同一条轨迹在**两个异步持久化边界**（GRC1/GRO2 与 Ingress）上验证 owner 非阻塞和线程级 syscall 隔离。现有 Linux trace 只覆盖 GRC2 与两个队列窗口，不能据此声明 #73 全链路无存储 I/O。PR #102 已让旧 `DurableRouteOutboxV1` 六个同步 enqueue/claim 入口拒绝带 `HotPathIoScopeV1` 的调用，但未覆盖所有未标记调用者；`DurableReservationLedger::execute_and_log()` 和 `DurableQuantityRiskLedgerV1::persist()` 仍是调用线程可写盘的同步离线 API。静态调用者清单也不能当作运行时隔离证明。

## 本切片目标和成功标准

新增**一条真实调用现有对象的离线纵向验收轨迹**，把已分散验证的异步边界接成同一次因果过程：从同一预加载 Risk/OMS 状态的 owner 提交命令开始，到 durable ACK、异步 Outbox Ready/Unknown、模拟 Gateway handoff、`SimulatedGatewayV1::fill()` 生成有因果关联的 TradeReport、异步 Ingress durable completion、后台解析、owner 内存投影为止。测试必须按阶段断言身份、数量与状态：ACK 前无外发资格；Unknown 持久化后才有 Gateway claim；未完成/失败时不外发；报告重试不形成第二个经济事实；投影数量与已应用事实一致。模拟 Gateway 只证明本地 handoff，不伪装真实 venue ACK。

同一测试提供 Linux `strace -ff` 线程级证据：**交易业务 owner** 标记实际调用链的 Risk/OMS prepare/submit、ACK poll/apply、Outbox 提交与完成 poll、bridge take/projection apply 窗口；**独立的后台 Ingress owner** 标记 Ingress 请求与 completion poll 窗口。两个 owner 的窗口均无存储相关 syscall，各自的 marker 必须保持在同一 TID，且两个 TID 不同。Ingress owner 在窗口外运行 `BackgroundIngressResolverV1`，其读取/验证允许 I/O；再通过 bridge 交给交易业务 owner。GRC1/GRO2/Ingress Journal worker 的 durable `fsync` 应在对应的其他线程 trace 中出现，并且窗口与线程身份关联可被解析器验证。注入式任一 owner `open("/dev/null")` 阳性对照必须被拒绝，漏 marker、交叉线程、未闭合窗口也必须失败。macOS 运行语义测试，Linux CI 运行 trace 与阳性对照。结果仅覆盖这些指定窗口与离线路径。

## 范围与设计决策

1. **复用现有状态机，不建第二套交易权威。** 测试对象使用 `CommitGateV1`、`AsyncRiskOmsJournalWorkerV1`、`AsyncGrc1OutboxWorkerV1`、`GatewayClaimQueueV1`、`AsyncSimulatedGatewayV1`、`AsyncIngressWorkerV1`、`BackgroundIngressResolverV1`、`OwnedIngressBridgeV1`、`AppliedIngressProjectionV1`。沿用已有 Ingress owner/resolver 同属一个后台线程、bridge 交给交易 owner 的布局；模拟 Gateway handoff 后，通过测试专用的有界传递将 `SimulatedGatewayV1::fill()` 的报告交给该 Ingress owner，传递失败则不提交入站或经济事实。Market reference、quote decision、source registry/manifest 在 owner 窗口开始前加载并冻结。建目录、构造对象、start/stop、recovery 读取和销毁在标记窗口之外；这些不是热路径。
2. **ACK 与外发的因果门槛。** owner 在 `CommitGateV1::submit()` 得到 `TransportAccepted` 后不得构造有效 Outbox 请求凭据；只有 `poll()` 返回 `BusinessApplied` 和 `VerifiedRiskOmsCutV1` 才调用 `submit_fresh()`。Outbox worker 在 GRO2 Ready 和 Unknown 均 durable 后才把 claim 入队。owner 的 completion 只提供观察，不被当作 venue 成交。Gateway handoff 后测试构造的报告须引用同一 plan、order/revision、reservation、venue session 和来源身份；不能凭空把模拟 handoff 作为交易所成交保证。
3. **Ingress 与投影。** 独立的后台 Ingress owner 由 `AsyncIngressWorkerV1::try_submit_trade()` 把报告交给其 Journal worker，并在同一线程轮询 completion；这是非阻塞提交边界，但这个 Ingress owner 不是交易业务 owner。只有 durable completion 才进入同线程的 resolver；resolver 需要的文件/manifest 读取在它自己的标记窗口之外。它把验证过的结果放入 `OwnedIngressBridgeV1`；交易 owner 在 `try_take()` 后调用 `AppliedIngressProjectionV1::apply()`。重复报告应返回既有结果，不重复减少 OMS 预占或增加 Position；顺序错误和来源/会话不匹配必须拒绝或 unavailable，不把零当有效状态。
4. **背压/不确定性。** 用可控 worker pause/fault hook（若现有 hook 不够，再增加最小测试专用 hook）验证 request queue 饱和、durable sync 失败、ACK 尚未到达或消费方停止时 owner 有界返回并保持 fail-closed。失败/Unknown 之后不自动重复提交模拟 Gateway claim；重启只用现有 replay/reconciliation API 判断有无再次外发资格。不得通过 sleep 时长断言无阻塞，使用可控 latch、状态和短 deadline；CI 超时只是死锁兜底。
5. **线程级 trace 工具。** 复用 `tools/check_grc2_hot_path_trace.py` 的 marker/解析习惯，提炼共享解析逻辑仅在减少重复且不改变既有测试语义时进行。新 checker 精确识别 owner TID、每个有序窗口和工作线程；只允许 marker 本身的 `write(2,...)`，拒绝窗口内其他 `%file,%desc` syscall。额外证明至少 GRC1、GRO2、Ingress 各自发生后台同步调用；不能简单丢弃 worker trace。测试注入 owner `open` 后，checker 应明确报对应窗口。解析器单测覆盖缺文件、缺窗口、跨线程、嵌套/乱序和真实禁用 syscall。若 `strace` 无法按对象区分后台 `fsync`，用现有 worker I/O hook 与线程 ID 配合归属，报告 hook 与 syscall 的不同证据等级。
6. **旧同步 API 分类。** 在验收文档中列出 `applications/` 生产路径与 `tests/` 离线路径中旧 Risk/OMS/Outbox 同步入口的直接调用者，标明调用线程和可写操作。对本次纵向链路建立反向断言：owner 不触及这些旧对象，worker 持久化由专用异步 API 承担。**本切片不改旧 WAL 格式、不删除这些 API，也不把缺调用者声明为全仓库 worker-only 保证。** 如果实现中发现 owner 实际通过某个旧 API 触盘，应在本切片修正该路径并增加红/绿回归，而不只调整 trace marker。

## 工作与验收

- 先在 isolated branch 建立新集成测试的失败断言，再补最小代码。不得为通过测试而把 I/O 搬到未标记的业务回调；marker 应包住完整实际 owner 调用，而不是单独的空操作。
- Debug 与 Release 各运行新集成测试及全量 CTest；Linux CI Ubuntu/macOS × Debug/Release 的 Configure/Build/Test 全部成功，Ubuntu trace 的干净运行和阳性对照均成功。记录准确 PR HEAD、CI run、测试命令与结果、owner/worker TID 及 trace 覆盖窗口。独立审查后才合并，并复核合并后 main CI。
- 失败判据包括：ACK 前 claim、Unknown 未落盘即发布、重复经济事实、队列饱和时 owner 等待 durable worker、owner 存储 syscall、后台同步未发生却宣称 durable、解析器接受缺失/跨线程 marker。

## 界限与后续

这个切片提供一条离线因果链和所标记 owner 窗口的可重复隔离证据；它不关闭 #73、#4 或 #5。它不证明所有旧同步 API 已有 worker 所有权，不覆盖物理数据库调用、Market Data/Strategy/Settlement 的全域热路径、跨主机 fencing、真实 Gateway/venue ACK、生产 SLO 或断电零 RPO。后续按调用者清单逐条迁移/限制旧同步入口，再扩大线程级证据和业务竞态测试。保持模拟/离线、Safe Mode；禁止真实交易、资金指令、生产部署、删除 WAL、修改 Secrets/权限、强推及绕过 CI/Review。

## 由实施者自行决定

测试文件的拆分、marker 名称、有限容量参数、复用现有 trace parser 的具体代码组织、可控 hook 的具体类型和注释写法，只要上述因果顺序、安全不变量及验收证据不变。若现有对象无法将模拟 Gateway handoff 转成具有同一因果身份的 TradeReport，实施者应在设计审查时指出需要的最小离线适配契约，不能在测试中猜测 venue ACK。
