# 三机离线接管与接收端迁移

2026-12-28 · #399 · 受测主干 eb98a720e6b6b6c62e5808c38938d70549953c50。#544、#545、#547 候选未叠加。仅测试程序，未接入实盘，未停宿主机、修改路由或重启交易服务。第 8 项部分验证。

## 就绪确认后的三机复验

修复基于 eb98a720 和 #551 的演练驱动，仅更改离线测试。测试范围按三台独立主机计算。没有重启服务器、修改防火墙、调整交易资源或向业务进程发送信号。主干与候选分列，下文保留全部旧样本。

在旧版上令协调器推迟 500 ms，备用端已在 UNWRITTEN 之后主动输出 PING 1 和 SUSPECT 300。旧端仍在准备时，探测窗口已被消耗。现由协调器在 LIVE 且必要的在途指令已排队后发 ARM。此前不开放授权，无效指令或 EOF 均阻断，进程看门狗仍为 30 秒。此后每个挑战仍独立限时 300 ms，没有延迟故障计时、延长阈值或重试。三台均单独验证了非法启动、延迟 500 ms、正常响应和残缺响应超时。该改动消除了已复现的启动竞态。历史 PING 3/4 期间的传输或调度迟滞无法从旧样本独立归因。

| 样本 | 结果 | 首单接收 |
|---|---|---|
| [三轮](armed.jsonl) | 132/132 符合预期，66 次 ACK | 333.935–415.183 ms |
| [独立复测](second.jsonl) | 96/96 符合预期，30 次 ACK | 334.972–519.838 ms |
| [主进程与柜台同时退出](both.jsonl) | 六个方向分别有、无已确认前缀，共 12/12 阻断 | 不适用，最慢 324.538 ms 确认阻断 |

- 两批常规矩阵共有 96 次接管，含 48 次旧主存活分区、24 次杀主进程、12 次新盘、12 次主进程丢失且旁路零前缀。存活旧主发出的 48 笔旧报单和 48 笔旧撤单均被拒绝。另 132 例分别为 60 次 BLOCKED、36 次 NO_PROOF、24 次 REQUERY、12 次 UNKNOWN，均无新单接收。
- RPO 以存活柜台可重建的四条截止事实为分母。96 次合计 384 条，36 次无本地前缀。每例通过柜台与旁路的截止核对，接管后再新增四条，封账读回与柜台逐例 MATCH，8 条全部吻合，样本内丢失 0。该结果不涵盖仅存在于两处同时丢失的内存事实。
- 从故障注入前至接收第一笔合法新单，96 次中位数 341.285 ms，按最近秩 P95 为 405.887 ms，最大 519.838 ms。至 UNIQUE 最长 649.828 ms。未发生提前超时。现场场景均低于 10 秒，正式性能门槛仍由托管 Ubuntu Release 判定。
- 双重故障另含 12 次杀主进程叠加旁路损坏，均阻断并保留 4 手冻结。主进程与柜台同时退出时，由各自监督进程确认 SIGKILL，协调器将缺失证明传给备用端，检查拒绝接管。该场景无权威来源，不可计为 RPO 0 或恢复成功，RTO 未测得。无宿主机断电、共享设施故障或业务流量连续性承诺。

macOS 与 .4 Release 的 counter_host_loss_v1、counter_live_takeover_v1、counter_cold_takeover_v1 均通过。三台修复版 actor 的 SHA-256 为 `f967049ed6bd848ba55ad5aaafa9db190e500b53b936d49276090cc879271dc3`，broker 未变。dualN 包装脚本与 brokerN 相同，使用含 DROP_RECEIVER 的 remote.py。可运行以下命令复核。

```sh
p=docs/verification/linux-399-1228
python3 -B "$p/verify.py" "$p/armed.jsonl" 3
python3 -B "$p/verify.py" "$p/second.jsonl" 1
python3 -B "$p/verify.py" "$p/both.jsonl" dual
# 在独立目录部署包装脚本后重新演练
python3 -B "$p/dual.py" "$WRAPPERS" > dual-run.jsonl
```

## 修复前的机器与计时

0、1、2 分别对应 .4、.5、.14。三机 machine-id 与 boot_id 各不相同，均未检测到虚拟化。每轮旧主、备用端和存活的唯一模拟柜台各占一机，六种排列。Mac 协调器用独立 SSH 通道转交消息，维持旧、新两条连接身份，单调时钟从故障注入前计至收到柜台 ACCEPTED，含 300 ms 探测及通道开销。未改内核、心跳阈值和原始账务断言。Linux 现场时间只作诊断，正式性能判定仍按托管 Ubuntu Release。

## 首轮记录

- [预跑](pilot.jsonl)完成 18 例。第 19 例 0→2、柜台 1、rollback 在等待 PING 4 时收到 SUSPECT 300，原驱动终止。未计入完整轮次。
- [完整轮](full.jsonl) 126 例。65 次 ACK，24 次 BLOCKED，17 次 NO_PROOF，11 次 REQUERY，5 次 UNKNOWN。4 例提前超时，均为 0→2、柜台 1，等待 PING 2 时收到 SUSPECT 300。涉及 loss、zero_changed、zero_lost_grant、zero_loss_no_proof。失败行的 fault 表示计划注入类型，尚未完成注入。完整轮判失败，不能推定超时根因。
- 65 次 ACK 的首单接收耗时 338.972–566.773 ms，各核对 8 条事实。旧主存活时旧报单及撤单均被拒绝。缺失授权回复时保留 4 手冻结。回滚、损坏、资金冲突、缺失时钟或失权证据不得放行。正常接管后另发保护撤单并读回核账。
- [接收端迁移](relocation.txt)每两行一组，按原端、接替端、远端见证依次为 012、120、201。使用 check_receiver_relocation.py，Mac 本地与远端见证要求 2/2 一致。旧端仍存活时拒绝迁移。丢弃第 2 任期的授权回复后保持隔离，再确认失权并推进至第 4 任期。三组均核对 8 条事实。该演练与交易端接管分开执行。

## 保持阈值的独立复测

[复测 90 例](recheck.jsonl)中 28 次 ACK、24 次 BLOCKED、17 次 NO_PROOF、12 次 REQUERY、6 次 UNKNOWN、3 次 FAILED。首单接收 343.296–735.931 ms。2→0、柜台 1 的 partition、zero_partition、zero_loss_no_proof 在注入前已超时。完整轮和复测各自失败。两轮共 93 次成功接管，逐例读回 8 条记录。保留全部失败，预跑未合并统计。

observed_us 是协调器从各例启动至读取消息的微秒数，含进程及 SSH 启动时间。partition 样本从读到 SYNCED 到读到第一条 PING 已过 323,770 微秒，首条 PONG 后立即读到 SUSPECT。源码中备用端在输出 SYNCED 或 UNWRITTEN 后立即计时，协调器仍需处理旧端 LIVE 和排队旧指令。异步启动、传输排队和主机调度尚未分离。下一步应分别采集两端单调时钟的收发间隔，独立记录初始化耗时与稳定心跳期间的往返抖动。不得通过扩大 300 ms 阈值消除失败。

## 修复前的复现条件

.4 GCC 13、CMake 3.20.2，Release，GTRADER_MEMORY_SIM_ONLY 和 BUILD_TESTING 开启，链接 -static-libstdc++ -static-libgcc。独立目录下 actor、broker、dense 分别来自 gtrader_counter_cold_takeover_v1、gtrader_fenced_counter_v1_test、gtrader_counter_dense_recovery_v1_test，三机 SHA-256 一致。

```
5161b3cf3b40ea399bb91e337f287bc07e5276c52edacbcbe1b4f8de7d528613  actor
0356c4b736706523331aa222b24f20f30f96b3ffc6e4ab15f1810186061c2038  broker
24662d0d594bc863b34dc1b9ecae1d5813de0f7150814b8b672ab7659bb7b5d5  dense
```

每台独立目录放置 [remote.py](remote.py) 和同构建环境的私有 lib 目录，含加载器及 ldd 所列运行库。协调器私有目录中 actorN、brokerN、dropN 为可执行的 SSH 包装脚本，N 取 0、1、2。进入对应远端目录，透传标准流和测试模式参数，分别执行以下命令。.5 用 Python 2.7，其余用 Python 3。禁用 core，禁止挂载业务目录。

```sh
./lib/ld-linux-x86-64.so.2 --library-path ./lib ./actor "$@"
python -u remote.py broker "$@"
python -u remote.py drop "$@"
```

在仓库根目录运行。首轮使用 3 轮参数，复测增加观察时间并使用 1 轮。失败应返回非零。

```sh
p=docs/verification/linux-399-1228
python3 -B "$p/matrix.py" "$WRAPPERS" 1 > samples.jsonl
python3 -B "$p/verify.py" samples.jsonl 1
python3 -B "$p/verify.py" "$p/full.jsonl" 3 --legacy  # 应失败
```

drop 复用既有 DROP_GUEST/GUEST_OFF 管理协议，只对本次子进程执行 SIGKILL 并核实退出状态。未模拟物理断电。测试依赖可信控制通道和存活柜台。未证明共享电源、网络、存储隔离，整机及旁路同时消失、接收端与交易端同时故障后的恢复、不可重建独有事实、生产负载下全量 RPO 0 和 RTO 均待验证。未决继续冻结，禁止盲重发。
