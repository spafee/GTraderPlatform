# 统一柜台离线联合负载

[测试驱动](../../tests/counter_routes_load_v1.cpp)对应 [#482](https://github.com/spafee/GTraderPlatform/issues/482)。一个 `CounterRoutesV1` 持有多路适配器，共用一个 `ContinuousTradingV1`。只读本地合成数据，使用内存接单和异步归档。无需账号、网络或厂商动态库。

| 构建 | 联合覆盖 | 小样 | 完整负载 |
|---|---|---|---|
| 默认 | IBKR 两个独立模拟账户、CQG、FIX，共 3 种协议、4 路 | 每路 32 笔，共 128 笔 | 每路 50,000 笔 |
| CTP 与 TAP 头文件均可用 | IBKR、CQG、FIX、CTP、境外易盛 TAP，共 5 种协议、5 路 | 每路 32 笔，共 160 笔 | 每路 40,000 笔 |

## 托管构建

柜台验收任务在 GitHub 托管 Ubuntu 24.04 Release 中运行。[构建脚本](../../tools/fetch_counter_headers.py)按固定提交和逐文件摘要，从 [vnpy_ctp 6.7.11.6](https://github.com/vnpy/vnpy_ctp/tree/bdb50ded4b124820207f89d8318cdbc516eedbed) 和 [vnpy_tap](https://github.com/vnpy/vnpy_tap/tree/c05ccfeedcc293befe85ffaafdf39d9e499650a7) 向运行器临时目录下载 6 个公开数据头。仅构建阶段获取依赖，不加入仓库或上传为制品。无法核实文件或五路样本数时不通过。常规离线默认构建仍无需厂商头。

本机另用 CTP 6.7.10 数据头复验。两版登录响应结构长度不同，不能据此认定二进制兼容。联合负载启用原有业务归档，未开启可选柜台通知流，开启通知流的功能与故障回归见[回演说明](COUNTER_AUDIT_V1.md)。

## 构建与运行

从仓库根目录执行。默认构建使用 IBKR 的本地 TWS 数据模型、CQG 离线协议和 FIX 4.4 报文。保留 `BUILD_TESTING=ON` 和 `GTRADER_MEMORY_SIM_ONLY=OFF`。

```sh
cmake -S . -B build-routes -DCMAKE_BUILD_TYPE=Release
cmake --build build-routes --target gtrader_counter_routes_load_v1 --parallel 1
ctest --test-dir build-routes -R '^counter_routes_load_v1$' --no-tests=error --output-on-failure
```

五柜台使用已获授权的本地 CTP、TAP 数据头文件目录。两者同时配置后，CMake 给该目标定义 `GTRADER_COUNTER_ALL_NATIVE`。缺少任一目录时只计三种协议。五路运行日志应包含 `counter_protocols=5 routes=5` 和五个柜台各自的输出。

```sh
cmake -S . -B build-routes-five -DCMAKE_BUILD_TYPE=Release \
  -DGTRADER_CTP_INCLUDE="${CTP_INCLUDE_DIR:?}" -DGTRADER_TAP_INCLUDE="${TAP_INCLUDE_DIR:?}"
cmake --build build-routes-five --target gtrader_counter_routes_load_v1 --parallel 1
build-routes-five/gtrader_counter_routes_load_v1
```

下列完整负载命令任选其一。将 `build-routes` 换成 `build-routes-five` 即测五路。第一条仅供 GitHub 托管 Ubuntu Release 正式验收，第二条适用于本地和其他环境，仍核对全部业务结果并打印延迟诊断。完整负载需要数 GiB 内存及临时归档空间，请单独运行。

```sh
build-routes/gtrader_counter_routes_load_v1 --application-capacity
build-routes/gtrader_counter_routes_load_v1 --application-capacity --functional-only
```

## 如何读结果

- 复用[连续应用的独立输入和计时](../../applications/continuous_sim/timing_v2.hpp)。完整负载在一个交易段内配置 500,000 个工作槽，按 250 μs 间隔发布共 200,000 条行情。每路同时在途 4 笔，各买开 4 手。三协议峰值在途 16 笔，五协议为 20 笔。小样只分配相应的在途槽位。
- A 是独立线程发布行情的时刻，B 在原生行情进入适配器之前，C 在共享内核提交且协议完成委托编码之后，D 在[离线接收端](../../tests/counter_routes_fixture_v1.hpp)核对实际出站委托的引用、方向、价格、数量等字段之后。D 后再处理委托确认和成交，均需成功。每路重复使用相同格式和起点的客户引用，在账户、来源和会话间核对隔离。
- 全样本 P99 要求 B→C ≤10 μs、A→C ≤50 μs、A→D ≤100 μs。至少一个滑动 1 秒窗口内须接收 4,000 笔或以上，末笔接收须早于第 51 秒。每个绑定还须独立通过相同三项 P99 上限，见 [ADR 0046](../architecture/ADR-0046-RUNTIME-BOUNDS.md)。分路另列 P99、P99.9、最大耗时和 B 时刻排在当前委托之后的已发布行情峰值 `input_waiting_peak`。小样不作性能判定。
- `archive_gap_sampled_max` 是每 128 笔及收尾时采样的发布与确认行数差的最大值。要求写入无失败，最终积压为零。`planned_owner_bytes` 是内核规划字节，`live_peak_rss_bytes` 和 `peak_rss_bytes` 分别是回演前和结束时进程累计峰值，包含适配器及测试数据。
- 每单留下行情、提交、确认、成交四条业务记录。核对持仓、冻结、按手收取的模拟手续费和保证金后，复制已完成的归档并释放本次模拟交易内核，再从副本回演。逐笔核对订单、来源序号、成交身份、成交价量和全局成交顺序，逐户重算资金。仅在这些检查完成后输出 `replay=matched`。

默认联合负载覆盖单段的买开与全成路径，结算检查止于有效成交行和资金。共享额度、撤余、更正、跨段与日切见各自功能测试。原有满池、千账户高在途和 [ADR 0043 多段连续应用](../architecture/ADR-0043-CONTINUOUS-APPLICATION.md) 的验收结果各自记录。离线接收不证明厂商 SDK、网络链路或真实柜台受理。

## 同机空载时钟对照

`counter-acceptance` 的全部负载退出后，独立运行 `gtrader_counter_clock_v1_test --idle-clock`。在同一台 runner 上，沿用交易线程的绑核规则和单调时钟，连续五秒统计相邻两次读钟的间隔。此时没有行情、下单和旁路写入。绑核可用时核对实际选定的 owner CPU。间隔包含循环和计数成本，反映这一时段的观测结果，不能据此推断交易期间的中断原因。

`python3 -B tools/compare_counter_clock.py "$RUNNER_TEMP"` 读取这次空载记录和 13 份原始负载日志。普通、改单、混压、共享账户各三轮，联合压力一轮，共 98 条逐路对照。每行 `bc_vs_idle` 依次列出毫秒内前 950 μs 未跨界、前 950 μs 跨界、最后 50 μs 未跨界、最后 50 μs 跨界四组数据。每组 `a/b:c/d` 中，`a/b` 是该路 BC 超过 10 μs 的笔数与总笔数，`c/d` 是同一分类下的空载超限次数与观测次数。`0/0` 表示没有该类样本。

每路分类合计必须与原始 BC 超限笔数和总笔数相符，汇总还需与整体 BC 和 20 个 50 μs 窗口一致。负载提前退出时，保留原步骤的失败结果。日志缺失、重复或不一致时，该轮对照报告不可用，其他完整轮次继续输出，对照步骤最终失败。空载本身不设性能门槛，也不从交易时延中扣除任何数值。发布节奏、A/B/C/D 计时点、每轮全量样本和原有逐路及整体门槛保持不变。

## 延迟复核方法

联合用例沿用完整 A、B、C、D 四个时刻。等待独立行情时，交易线程可以预取当前路由已分配的下一块空白存储和索引，不读未发布行情，不生成订单或推进序号。路由未绑定或订单空间已满时同样不得改变订单和资金。FIX 视图在解析时为单值标签建立位置索引，重复组保持原有验证。原生数字编号保留长度、完整数值和服务器标识，连续同宽编号可由既有 FixedIndexV1 直接定位。其他原始文本、空格和前导零均保留区分能力。

FIX 模拟行情每条路由各自保留一块输入缓冲区。只复用存储，B 点之后仍根据当前会话序号构造完整 W 帧，逐笔计算长度和校验和，再由网关独立解码。输入视图只供当次同步调用，不能跨路由共享或在下一次写入后使用。离线构帧开销的变化不能用于估算实盘网关时延。

同一提交的独立托管运行分开报告。功能检查、归档追平和回演通过后，仍以 20 万笔全样本实际时延和峰值判断性能。不同提交、不同协议数或不同运行器的结果不平均。

## 原子改单专项

[统一改单接口](COUNTER_AMEND_V1.md)沿用 [#482](https://github.com/spafee/GTraderPlatform/issues/482) 的交易负载与门槛。GitHub 托管 Ubuntu 24.04 Release 的 `counter-acceptance` 分步执行常规报单和原子改单，使用各自的进程、输入、归档和全样本统计。必须单看改单步骤，不能引用常规报单结果代替。该步骤要求 `GTRADER_ENFORCE_PERFORMANCE=1`，核对五路明细、样本与确认总数、持仓预占、归档回演和性能判定。常规报单性能未达标时，前置功能检查通过仍执行改单，保留两项独立结果。

| 边界 | 计时含义 |
|---|---|
| 准备 | 先将 20 万笔原单全部送达并确认在场，再开始计时。每笔买开 4 手，原限价 100 跳。预置修改请求，但交易线程不得在 A 前读取待发请求 |
| A | 独立线程以 250 μs 间隔发布一笔改单请求的序号。即使上一笔还在处理也继续发布 |
| B | 所有者开始处理该请求，包含路由选择、身份、授权、原预占、修改版本、数量及价格校验 |
| C | 统一接口返回 Requested。完成一条原生改单编码和在途登记 |
| D | 离线接收端逐笔核对协议出站。FIX 检查 G 帧，CQG 核对整条修改消息的字节，CTP、境外 TAP、IBKR 核对各自原生操作和订单字段 |
| E | 先验证 D 时仍为旧条款，再注入按原始样本独立构造的确认，统一接口接受并切换到版本 2。逐单核对确认后条款和新版本成交 |

- 五路每路 4 万笔，均改为 99 跳。每路一半保持 4 手，另一半降为 3 手。不同账户故意使用相同的原始编号。每笔只改一次，须全部确认和全成。每轮结束逐户核验 14 万手成交和 2 万手保守预占，合计 70 万手与 10 万手。未获独立终结证明，缩量部分继续冻结。
- 沿用 50 万工作槽，B→C、A→C、A→D 全样本 P99 上限依次为 10、50、100 μs。滑动 1 秒接收峰值至少 4,000 笔，末笔 D 早于第 51 秒。分路和全局另报 A→E，分路另报 D→E。E 包含本地模拟及条款核查时间，不代表真实网络和柜台确认时延。确认和成交处理造成的排队会计入后续请求，不移除慢样本。
- 只在每笔确认成功、资金和持仓一致、业务归档积压归零、复制后逐笔验证成交及结算身份后才报告结果。原审批计划始终不变，改单不额外产生报单或撤单事实。此处回演验证业务成交、预占和结算；逐版本改单通知的独立回演另由功能测试覆盖。拒改、超时、冲突和重放不计入本次成功改单分布。
- CTest 的 `counter_amend_load_v1` 为不设时延门槛的小样，五路共 160 笔。未安装两套数据头时默认三协议四路，共 128 笔。其他环境的全量诊断显式使用 `--functional-only`，不能作为正式验收。

```sh
ctest --test-dir build-routes-five -R '^counter_amend_load_v1$' --no-tests=error --output-on-failure
build-routes-five/gtrader_counter_routes_load_v1 --amend --application-capacity --functional-only
```

## 十段混合验收

在已核实两组厂商数据头的构建中运行下列命令。无数据头的三协议回归仅作功能补充。

```sh
ctest --test-dir build -R '^counter_mixed_load_v1$' --no-tests=error --output-on-failure
build/gtrader_counter_routes_load_v1 --mixed --application-capacity
```

- 小样另验前后两段交错成交、错误回执顺序、原生会话十次轮换及跨日未发撤回。完整负载采用五个账户、五个策略实例、五个合约，IBKR、CQG、FIX、CTP、TAP 各 4 万笔。每路同时两单在途，十段各 2 万笔，50 万活跃槽，最多保留三段，第六段切换交易日。一个独立生产者以 250 μs 节拍贯穿全程。每笔按原生委托实际字段验证 D。改单和撤单为额外业务动作，不重复计为新委托。
- 买开、普通平仓、平今和平昨，部分成交后撤余及迟报、成交去重、原子改价、拒单、冲正、重复冲正。前九段通过独立模拟接收端与结算回执核对，末段保留 8 手风险，重新读取业务归档核对冻结。原生协议全量改单另跑专项。
- 输出各路延时、切换耗时、积压、在途数和进程峰值内存。沿用上文全样本时延、滑动峰值和总时长要求。正式验收时后台准备或回收来不及即失败。功能演练可用 --functional-only，结果不得用于性能验收。

### 原生归档首个缺口

混压失败行中的 `index`、`route`、`reporting` 是发现异常的位置。以 `native_first_loss` 为记录器首个缺口序号，零表示没有记录器缺口。单写者首次入队失败时只在内存保留该行的段、路由、单号和 [动作、来源枚举](../../applications/execution_projection/include/gtrader/execution_projection/counter_evidence_v1.hpp)。例如 `first_action=11 first_origin=2` 表示原生委托推送。原始通知可有 `first_order=0`，禁止用发现异常的订单代填。写线程故障、校验拒绝、封口或跨线程写入不能凭空构造这组字段。

`first_seen_confirmed` 和 `first_seen_queued` 在首次入队失败后依次读取。后台可能已继续排空。退出热路径后另取当前的 `native_confirmed`、`native_uncertain`、`native_queued` 与 `native_rejected`，四者合计为同一观测的 `native_attempted`。缺少一致观测时明确输出 `native_snapshot=unavailable`。诊断不写入归档，不作为恢复凭据，不放宽任何门槛。

### 联合恢复与共享风险

十段模式同时开启原生通知，核对异步验封、九次回收、GCC1 检查点和后缀回演。小样另核对交错成交、缺失或错序回执、标记错配、跨日未发送撤回和全量回演。逐段同时核验独立差异费率与盯市，详见 [ADR 0045](../architecture/ADR-0045-KERNEL-RUNTIME.md)。

完整构建另运行 `gtrader_counter_contention_v1_test --application-capacity`。共享账户、两合约、十六个策略绑定，积累 1024 笔在途后逐笔处理，独立对照交易结果和归档。原五协议混压与这项共享风险压力分别报告。

### 分段计费和高在途联合负载

按 [ADR 0047](../architecture/ADR-0047-RECOVERY-AND-RATES.md) 运行。混压的第 k 个账户从 0 编号，保证金每手 100+7k，手续费 2+k。--joint --application-capacity 每路积累 256 笔，五路共 1280 笔同时在途。后台首批同步注入 20 ms 停顿，保留真实同步，延迟回报只扩展模拟场内逻辑时间，行情独立发布。--joint-retention 以每路每段 512 笔、64 段重复占用和归还，五路共 163840 笔，最后保留一段。后者只检验功能和资源。

periodic_images 是写成的后台镜像数，suffix_rows 是从可信检查点继续回演的行数，checkpoint_ns 是结束时镜像与封存后缀的绑定耗时，resume_ns 为实际恢复耗时。binding_tail 逐绑定显示各段的分位、最大值和超过观察线的笔数，所有统计在行情线程结束后执行。

## 核心时延分布

生产者退出后，按原始 B、C 单调时钟读数输出每路 `binding_core_phase`。每项为 BC 超过 10 μs 笔数 / 总笔数，依次是 B 位于毫秒内前 950 μs 且未跨毫秒、前 950 μs 且跨毫秒、最后 50 μs 且未跨毫秒、最后 50 μs 且跨毫秒。分母合计等于该路样本数，分子合计等于同路 BC 的 `over_budget`。跨界与超限可能同时发生，不能据此判断调度或中断是根因。整体及每路 P99 仍用全量样本。

### 三段容量周转与结算计时

混压和联合压力沿用原三段额度及验收线。每次切换关闭一段，末段保持未决。所有时长单位为纳秒。只在后台及交易循环外的交接点采样，不移动订单计时起点。

- 按结算顺序将 settlement_generation 和 settlement_term 对齐。前者使用业务代次，后者从 1 开始。total_ns 等于 drain_ns、copy_ns、replay_and_origin_ns、reconciliation_ns 之和。
- replay_and_origin_ns 包含启动异步副本和核验回演 launch_verify_replay_ns、接收端证据整理 evidence_ns、等待副本剩余时间 origin_wait_ns。origin_parallel_ns 是并发复制自身耗时，不能再次累加。
- reconciliation_ns 包含准备及核账 compare_ns、提交与查询 receipt_ns、逐市场复算 ledger_ns。
- turnover_ns 从换段后到旧票据析构完成，等于 queue_ns、background_ns、publish_wait_ns、cleanup_ns 之和。它覆盖等待调度、后台处理、等待所有者发布及后台释放。实际额度还需由所有者收集。successor_ns 记录本次切换前的后继准备工作，stage_margin_ns 为进入切换检查时刻减去适配器准备完成时刻，尚未计入任务返回和析构。是否满足切换条件以当场非阻塞检查 ready_at_barrier 为准。两者与周转时间分列。
- 退役整批暂缓时保留同一张已准备票据，沿用段首、每 128 笔和冷端收尾的服务轮。每 128 笔的服务轮先在原核上检查余量，仍不足时不切换线程亲和性。只在证据队列能容纳票据所需全部行后重新核验一次。期间不释放段额度，不准备后一笔结算，等待计入 publish_wait_ns。证据缺失直接失败，暂缓的最长时限从原结算开始计 60 秒。十段 --mixed 功能小样为每张退役票据依次模拟两次余量不足，覆盖最后一次收尾。全量模式不注入。
- 强制验收时缺额度或后继未就绪仍立即失败。credit_failure_term 同时报告保留段数、确认次数、排队状态、当前后台阶段和任务就绪状态，并输出已经安全收集的完整周转记录。未释放的段不输出耗时，缺失不能按零处理。

settlement_continuity_v1 用信号量同时阻塞第一段的回执查询与第二段的写入同步。第三段仍能成交，第四段在写入追平和已发布但尚未释放两个时点均不可占用额度。回收后只允许复用一个额度，并核对三笔成交的持仓及可用资金。

### 后台写入等待

结算记录的 `pending_rows` 是后台任务开始时已发布、尚未获主归档同步确认的行数。采样和等待均在后台。核账前须验证同一写入尝试、同一发布截止、无写入故障且确认完整。切换检查仍然不等待。

归档线程结束后，按文件输出 `archive_sync`。每条包括实际 fsync 调用次数 `calls`、失败次数 `failed`、累计耗时 `total_ns`、单次最长耗时 `peak_ns` 及其单调时钟起点 `peak_start_ns`。同一进程内可用起点与最长耗时比较并发停顿区间。高在途测试的首次 20 毫秒注入单列为 `stalls` 的一次，不计入系统调用耗时。原有写入器仍执行相同的 write 与 fsync，保留失败状态。

| 文件角色 | 范围 |
|---|---|
| native | 全程原始柜台日志，term 为 0 |
| primary | 各段实时业务主档，最多 64 条一次同步，空队列可提前提交 |
| local | 本地不可变回演副本，含最后一段的冻结核对 |
| origin | 每个已关闭段的独立副本，与 local 各自最多 512 条一次同步 |

不同文件的操作可以重叠。不能把各自耗时相加当成墙钟耗时或磁盘排队时间。切换失败时先记录当场状态，随后才汇总退出前实际完成的同步。未进入同步的文件没有记录。汇总包含失败后的后台收尾，不能用来推断切换当时已确认的行数或可用额度。
