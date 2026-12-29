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

## 延迟复核方法

联合用例沿用完整 A、B、C、D 四个时刻。等待独立行情时，交易线程可以预取当前路由已分配的下一块空白存储和索引，不读未发布行情，不生成订单或推进序号。路由未绑定或订单空间已满时同样不得改变订单和资金。FIX 视图在解析时为单值标签建立位置索引，重复组保持原有验证。原生数字编号保留长度、完整数值和服务器标识，连续同宽编号可由既有 FixedIndexV1 直接定位。其他原始文本、空格和前导零均保留区分能力。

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

### 定位 FIX 确认峰值

先看正式 `--amend` 日志的 `fix_confirmation_samples=40000 traced=0`。收尾时从原始时钟记录分别选出 D→E 和 A→E 最慢的一笔，并列时取该路序号最小者。`fix_confirmation_rank=1` 给出 D→E 峰值、同一笔 A→E 和 D 在当前毫秒内的位置。`fix_end_to_end_peak` 单独给出 A→E 峰值及对应的 AB、BC、CD、DE 分段。两笔可能不同。不得对各段的最大值或 P99 直接相加或相减。

独立诊断在常规负载和空闲时钟对照之后启动新进程。小样可以直接运行 `--amend-trace`。全量诊断使用下列命令，缺少 `--functional-only` 会拒绝启动。

```sh
build-routes-five/gtrader_counter_routes_load_v1 --amend-trace --application-capacity --functional-only
```

- 诊断保留完整五路确认与成交。仅对 FIX 额外采样，列出 D→E 最慢的十笔。每笔的 `check_ns`、`frame_ns`、`apply_ns` 分别是旧条款核对、模拟确认生成、统一接口处理（含解码与登记），三段之和等于该笔 DE。诊断时钟本身会增加耗时。
- Linux 在 D 前、E 后读取当前线程 CPU 时间和资源计数。`cpu_enclosing_ns` 包围 DE，`voluntary`、`involuntary`、`minor`、`major` 是同一笔外围窗口的切换和缺页计数差。CPU 时间明显短于 DE 可提示线程未运行的间隔。计数无变化无法排除宿主机干扰，计数变化也不能精确指认段内哪条指令被打断。
- `over_10us` 仅用于统计确认分布，未增加或替代任一性能门槛。禁止从正式结果中扣除抖动或以带探针的运行替代正式验收。历史汇总只能用于比较分布，无法回推某笔的中断原因。

状态回报与成交共用 ExecID 判重空间，两类编号交错时可进入 AVL 索引。FIX 路在等待独立输入期间预热下一写入位置，并回访上次成功写入的状态键路径。只读取既有索引，不预测下一笔请求或回报。登记仍按完整编号核对归属，重放和冲突均不更新预热键。

在 PR 说明中加入 `[compare-fix-amend]` 后，下一次 PR 构建会在正式负载和独立诊断之后追加同机对照。作业使用该次 PR 基线提交与候选合并提交、相同的厂商头和 Release 配置，按基线、候选、候选、基线各运行一次完整五路改单。按 `amend_comparison` 分辨各轮来源。四轮均用 `--functional-only`，保留所有样本和业务检查，仅用于比较，不替代正式性能验收。

## 十段混合验收

在已核实两组厂商数据头的构建中运行下列命令。无数据头的三协议回归仅作功能补充。

```sh
ctest --test-dir build -R '^counter_mixed_load_v1$' --no-tests=error --output-on-failure
build/gtrader_counter_routes_load_v1 --mixed --application-capacity
```

- 小样另验前后两段交错成交、错误回执顺序、原生会话十次轮换及跨日未发撤回。完整负载采用五个账户、五个策略实例、五个合约，IBKR、CQG、FIX、CTP、TAP 各 4 万笔。每路同时两单在途，十段各 2 万笔，50 万活跃槽，最多保留三段，第六段切换交易日。一个独立生产者以 250 μs 节拍贯穿全程。每笔按原生委托实际字段验证 D。改单和撤单为额外业务动作，不重复计为新委托。
- 买开、普通平仓、平今和平昨，部分成交后撤余及迟报、成交去重、原子改价、拒单、冲正、重复冲正。前九段通过独立模拟接收端与结算回执核对，末段保留 8 手风险，重新读取业务归档核对冻结。原生协议全量改单另跑专项。
- 输出各路延时、切换耗时、积压、在途数和进程峰值内存。沿用上文全样本时延、滑动峰值和总时长要求。正式验收时后台准备或回收来不及即失败。功能演练可用 --functional-only，结果不得用于性能验收。

### 联合恢复与共享风险

十段模式同时开启原生通知，核对异步验封、九次回收、GCC1 检查点和后缀回演。小样另核对交错成交、缺失或错序回执、标记错配、跨日未发送撤回和全量回演。逐段同时核验独立差异费率与盯市，详见 [ADR 0045](../architecture/ADR-0045-KERNEL-RUNTIME.md)。

完整构建另运行 `gtrader_counter_contention_v1_test --application-capacity`。共享账户、两合约、十六个策略绑定，积累 1024 笔在途后逐笔处理，独立对照交易结果和归档。原五协议混压与这项共享风险压力分别报告。

### 分段计费和高在途联合负载

按 [ADR 0047](../architecture/ADR-0047-RECOVERY-AND-RATES.md) 运行。混压的第 k 个账户从 0 编号，保证金每手 100+7k，手续费 2+k。--joint --application-capacity 每路积累 256 笔，五路共 1280 笔同时在途。后台首批同步注入 20 ms 停顿，保留真实同步，延迟回报只扩展模拟场内逻辑时间，行情独立发布。--joint-retention 以每路每段 512 笔、64 段重复占用和归还，五路共 163840 笔，最后保留一段。后者只检验功能和资源。 联合负载为冷核账预留最多四段，普通混压仍为三段。第四段与其他段一并计入资源准入，额度耗尽仍失败，交易线程不等待落盘。保留四段仅覆盖有限积压，不能保证任意慢写下持续运行。

periodic_images 是写成的后台镜像数，suffix_rows 是从可信检查点继续回演的行数，checkpoint_ns 是结束时镜像与封存后缀的绑定耗时，resume_ns 为实际恢复耗时。binding_tail 逐绑定显示各段的分位、最大值和超过观察线的笔数，所有统计在行情线程结束后执行。

## 核心时延分布

FIX 通过十进制和最小变动单位校验后直接交付整数跳数。IBKR 在原生报价校验时完成一次价格换算。统一网关仍校验价格范围、严格买卖价差、数量、连接、时钟和序号。每份 FIX 入站报文只消费一次序号。外部 IBKR 回报仍须匹配完整合约。普通委托与联合场景的 FIX 快照仍在 B 之后完整构帧，D 委托编码仍在 C 之前完成。

共享内核按原顺序用带溢出检查的乘法扣减各项资金，保留两种手续费策略。交易线程仅可预先清零已分配且尚未发布的空行。校验和编码成功后才推进归档行数。失败行不能成为下一次写入的规范填充。提交只接受轮转后当前段的许可和订单号，历史段仍可处理获准的在途回报。

生产者退出后，按原始 B、C 单调时钟读数输出每路 `binding_core_phase`。每项为 BC 超过 10 μs 笔数 / 总笔数，依次是 B 位于毫秒内前 950 μs 且未跨毫秒、前 950 μs 且跨毫秒、最后 50 μs 且未跨毫秒、最后 50 μs 且跨毫秒。分母合计等于该路样本数，分子合计等于同路 BC 的 `over_budget`。跨界与超限可能同时发生，不能据此判断调度或中断是根因。整体及每路 P99 仍用全量样本。 `application_slow_bc` 另列最先出现的至多 64 个超限样本，依次为样本序号、BC 纳秒数和 B 在毫秒内的纳秒相位。Linux 普通委托及共享账户高在途测试在完整循环前后读取线程 CPU 时间及自愿、非自愿切换次数，输出 `owner_scheduling`。这些累计值不能单独归因到某笔委托，也不参与门槛计算。

### FIX 混压提交尖峰

`--mixed` 三轮和 `--joint` 一轮分别分析全部 FIX 样本。收尾后按 B→C 降序输出最慢十笔 `fix_mixed_rank`，同值取全局序号较小者。与只显示最早 64 笔超限的 `application_slow_bc` 分开。每轮的 `fix_mixed_samples` 对照 `binding_tail` 的 P99、P99.9、P99.99、最大值和超限计数。沿用升序数组零基下标 ⌊n × p⌋。五协议每路 40,000 笔时分别对应第 400、40、4 慢。100 μs 是额外的 B→C 尖峰观察线。所有慢样本计入原有 P99 验收，不给新增指标设通过线。

- `index` 和 `route` 从 0 开始，`seq` 为该路跨段顺序号，`segment` 为从 1 开始的段次。同一行给出同笔 AB、BC、CD、AD、B 的毫秒相位及是否跨毫秒。另列上一笔 BC 和下一笔 AB，邻笔按全局序号取，可能来自别的协议。
- `warm` 记录是否进入空闲预取分支，`ready` 统计已发布而跳过预取的笔数。只预取预分配存储地址，包括位图、分组游标、私有 W 输入和下一发送缓冲区。不接触下一行情或会话序号，不把编码移到 B 前。`slow_warm` 为进入该分支且 BC 超过 10 μs 的笔数，不能据此认定缓存命中。
- 独立运行 `gtrader_counter_routes_load_v1 --mixed-trace --application-capacity --functional-only`。仅该轮 FIX 在 B、C 之间多取两次时钟。三段依次为 W 构帧、行情解析与风险预留、委托提交与 D 报文编码。三段纳秒数相加等于同笔 BC。Linux 在 B 前和 C 后读取线程 CPU 时间及资源计数。CPU 区间稍宽，切换和缺页可能同时出现。`slow_switch` 和 `slow_fault` 分别为超限且观测到线程切换或缺页的笔数。无计数变化不能排除中断和虚拟机停顿。
- PR 正文带 `[compare-fix-mixed]` 时，正式验收后在同一运行器额外运行基线、候选、候选、基线四轮，均用 `--mixed --application-capacity --functional-only`。不将诊断轮合并进正式分布。

[530986dc 首轮混压](https://github.com/spafee/GTraderPlatform/actions/runs/52453260483/job/162264222597)的 FIX B→C P99.9、P99.99 和峰值分别为 10.970、16.870、334.924 μs。该路 40,000 笔中 56 笔超过 10 μs，均未跨毫秒。旧日志中最早的 64 笔超限止于全局索引 59153，未含该峰值。无法回填这笔的内部耗时与调度事件。

### IBKR 共享账户编号

16 路高在途场景中，每个账户的 8 路策略交替取号，账户内连续，单个绑定内相邻编号相差 8。IBKR 的委托引用与系统号索引由已接收编号推断正步长，首个键独立保存。从第二个键起，最后一个数值字段按固定步长递增时可以直接定位。每次仍比对完整键，包括前导零对应的长度和服务器字段。同值异名、跳号、倒序等偏离情况转入独立 AVL 树，不重建已有前缀。共享账户的冲突校验、在途额度、回报归属和原有编号生成规则保持不变。

## 联合恢复与新授权续单

准入时打印当前进程 RSS 和归档卷可用空间。联合场景在第 128 号样本后触发一次后台同步停顿，记录停顿期间有积压的原生截止。后续确认越过该截止后必须仍有交易进展。完整封存文件按实际字节转入保管预算，测试预留 64 MiB 额外磁盘余量。

20 万笔 `--joint` 使用同一份完整封存源独立回放，逐状态比较检查点加后缀的恢复结果。第二份索引单独借用读者额度。完成十段原始计时后，内存交易所有者取得新段许可和新连接，在三条可开仓路由上继续交易 192 笔。两个冷恢复模型逐条核对新增归档，旧段不得重发，重复提交不得多记，128 笔重复成交不重复入账，原有 8 手冻结保留。原始时钟、样本和逐绑定门槛不变。全量回放、保管校验和续单耗时不计入镜像加后缀的恢复耗时。
