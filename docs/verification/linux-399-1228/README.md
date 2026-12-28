# 三机离线接管与接收端迁移

2026-12-28 · #399 · 受测主干 eb98a720e6b6b6c62e5808c38938d70549953c50。#544、#545、#547 候选未叠加。仅测试程序，未接入实盘，未停宿主机、修改路由或重启交易服务。第 8 项部分验证。

## 机器与计时

0、1、2 分别对应 .4、.5、.14。三机 machine-id 与 boot_id 各不相同，均未检测到虚拟化。每轮旧主、备用端和存活的唯一模拟柜台各占一机，六种排列。Mac 协调器用独立 SSH 通道转交消息，维持旧、新两条连接身份，单调时钟从故障注入前计至收到柜台 ACCEPTED，含 300 ms 探测及通道开销。未改内核、心跳阈值和原始账务断言。Linux 现场时间只作诊断，正式性能判定仍按托管 Ubuntu Release。

## 首轮记录

- [预跑](pilot.jsonl)完成 18 例。第 19 例 0→2、柜台 1、rollback 在等待 PING 4 时收到 SUSPECT 300，原驱动终止。未计入完整轮次。
- [完整轮](full.jsonl) 126 例。65 次 ACK，24 次 BLOCKED，17 次 NO_PROOF，11 次 REQUERY，5 次 UNKNOWN。4 例提前超时，均为 0→2、柜台 1，等待 PING 2 时收到 SUSPECT 300。涉及 loss、zero_changed、zero_lost_grant、zero_loss_no_proof。失败行的 fault 表示计划注入类型，尚未完成注入。完整轮判失败，不能推定超时根因。
- 65 次 ACK 的首单接收耗时 338.972–566.773 ms，各核对 8 条事实。旧主存活时旧报单及撤单均被拒绝。缺失授权回复时保留 4 手冻结。回滚、损坏、资金冲突、缺失时钟或失权证据不得放行。正常接管后另发保护撤单并读回核账。
- [接收端迁移](relocation.txt)每两行一组，按原端、接替端、远端见证依次为 012、120、201。使用 check_receiver_relocation.py，Mac 本地与远端见证要求 2/2 一致。旧端仍存活时拒绝迁移。丢弃第 2 任期的授权回复后保持隔离，再确认失权并推进至第 4 任期。三组均核对 8 条事实。该演练与交易端接管分开执行。

## 保持阈值的独立复测

[复测 90 例](recheck.jsonl)中 28 次 ACK、24 次 BLOCKED、17 次 NO_PROOF、12 次 REQUERY、6 次 UNKNOWN、3 次 FAILED。首单接收 343.296–735.931 ms。2→0、柜台 1 的 partition、zero_partition、zero_loss_no_proof 在注入前已超时。完整轮和复测各自失败。两轮共 93 次成功接管，逐例读回 8 条记录。保留全部失败，预跑未合并统计。

observed_us 是协调器从各例启动至读取消息的微秒数，含进程及 SSH 启动时间。partition 样本从读到 SYNCED 到读到第一条 PING 已过 323,770 微秒，首条 PONG 后立即读到 SUSPECT。源码中备用端在输出 SYNCED 或 UNWRITTEN 后立即计时，协调器仍需处理旧端 LIVE 和排队旧指令。异步启动、传输排队和主机调度尚未分离。下一步应分别采集两端单调时钟的收发间隔，独立记录初始化耗时与稳定心跳期间的往返抖动。不得通过扩大 300 ms 阈值消除失败。

## 复现条件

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
python3 -B "$p/verify.py" "$p/full.jsonl" 3  # 应失败
```

drop 复用既有 DROP_GUEST/GUEST_OFF 管理协议，只对本次子进程执行 SIGKILL 并核实退出状态。未模拟物理断电。测试依赖可信控制通道和存活柜台。未证明共享电源、网络、存储隔离，整机及旁路同时消失、接收端与交易端同时故障、不可重建独有事实、生产负载下全量 RPO 0 和 RTO 均待验证。未决继续冻结，禁止盲重发。
