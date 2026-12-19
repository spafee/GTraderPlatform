# GRO2 的三种部署与实际调用

[返回批次与验收范围](README.md) · 本次只核对持久化模拟。业务单位是完整一对 Ready 和 Claim，后者持久化 Unknown。每对包含多次查询、证据复核和两次追加。层数按存储服务边界计，调用次数按该对中实际发出的完整请求计。全内存交易端不经过这些服务，不能拿其吞吐替代本表。

## 代码路径和故障范围

沿用 [ADR 0030](https://github.com/spafee/GTraderPlatform/blob/59b07b92d2b3cf07285b26673451e68a9ed27523/docs/architecture/ADR-0030-TRADING-RECOVERY-AND-STORAGE.md) 的分类。以下路径以 #364 的 `59b07b92` 核对，[测试夹具](https://github.com/spafee/GTraderPlatform/blob/59b07b92d2b3cf07285b26673451e68a9ed27523/tests/grc2_route_outbox_v1_test.cpp#L8473-L8488)为四种模式配置同一持久化业务。#383 只改压缩解码和 WAL 冷读，未改服务选择、授权或持久化副本。

| 带见证模式 | 层数 | 独立核对的权威状态组 | 完整活动日志 / 压缩历史份数 | 最低恢复依赖组 | 可移除条件与失效边界 |
| --- | ---: | ---: | --- | ---: | --- |
| G2W3 本地后台 | 1 | 2 | 1 / 2 | 4 | 接受共享进程故障域时省去 IPC、仲裁。顺序持久化和本地见证仍必需，不能抵抗所有本地证据同时回滚。 |
| G2W3 独立存储进程 | 2 | 2 | 1 / 2 | 4 | 多一层子进程资源与失联隔离。同主机、同卷仍可能共同丢失。若无需进程隔离，可为新本地部署选择上行。失联时拒绝发布，禁止自动切换写者。 |
| G2W4 进程加仲裁 | 3 | 3 | 1 / 2 | 5 | 多数派约束旧令牌、回滚和否决。只在需要这种承诺时配置新目录。缺仲裁、创建修订或见证时不能降级打开。 |
| G2W5 同一拓扑的分级实验 | 3 | 3 | 1 / 2 | 5 | 按周期巡检，改变历史异常的发现窗口。新实验命名空间单列，不能替代 G2W4 的每次完整验证。 |

- [后台准入](https://github.com/spafee/GTraderPlatform/blob/59b07b92d2b3cf07285b26673451e68a9ed27523/applications/execution_projection/src/partition_storage_owner_v1.cpp#L275-L299)绑定原始清单、见证和仲裁身份。[Outbox](https://github.com/spafee/GTraderPlatform/blob/59b07b92d2b3cf07285b26673451e68a9ed27523/applications/execution_projection/src/grc2_route_outbox_v1.cpp#L199-L229)在本地 WAL 与进程代理之间二选一。只有一个串行写者，子进程与本地 WAL 不双写。
- [进程代理](https://github.com/spafee/GTraderPlatform/blob/59b07b92d2b3cf07285b26673451e68a9ed27523/applications/ems/src/gro2_process_store_v1.cpp#L706-L736)核对清单身份并取得独占锁，使用 Unix socketpair 和 posix_spawn。监督端保留清单锁。进程回复须匹配会话、提交位置和代次。IPC 字节仅为记录的请求与回复结构体之和。
- [仲裁提交](https://github.com/spafee/GTraderPlatform/blob/59b07b92d2b3cf07285b26673451e68a9ed27523/applications/ems/src/gro2_quorum_head_v1.cpp#L250-L305)先记录意图，再以创建修订、版本、原值、无否决和操作不存在为条件，一次事务同时写入操作与新头。超时或丢回复不能推断未提交。只统计客户端执行的仲裁访问，包含读取，不含成员间复制流量。G2W5 配置的 5 秒有效窗口按 1/5 周期安排巡检，实际次数取自记录。
- 两个本地状态组分别为本地提交位置、独立保管的本地见证。仲裁头及否决计第三组。恢复至少要同时具备独立保管的创建凭据、压缩历史和活动日志、清单和提交位置、本地见证，仲裁模式还须有有效仲裁权威。见证和仲裁记录都不构成可独立恢复的完整活动日志。重新接单还需业务来源、原主失权和账户对账。回环三成员无法证明整机丢失后 RPO 0 和接单 RTO 10 秒。

## 同一构建的正反序原始记录

12 月 16 日 macOS Release，提交 `8679d850a0069572f4d571c7149a855561b8fa96`，可执行文件 SHA-256 为 `5d01ee7d9451f11cc89dbde47ba5f8594bba009495180dc10816be40f11bd61b`。读取 13 至 20 号目录，每个目录 2 秒和 5 秒两次独立试验，共 1,120 对。历史 41,527 对，单份前缀 3,987,010 字节，活动段 4,096 帧，每秒输入 20 对。下表成本对两种时长的普通对均成立。最后一列仅列 5 秒，按正序、反序分别记录按时对数及最低滚动秒。

| 模式 | 普通对 IPC 次数 / 字节 | 仲裁访问 | 前台前缀比对字节 / 次数 | 活动 Ready 读取 | 按时 / 最低，满分 100 / 20 |
| --- | --- | ---: | --- | ---: | --- |
| 本地后台 | 0 / 0 | 0 | 83,727,210 / 21 | 11 | 100 / 17，100 / 19 |
| 独立进程 | 20 / 38,400 | 0 | 83,727,210 / 21 | 13 | 100 / 19，100 / 19 |
| G2W4 | 20 / 38,400 | 24 | 83,727,210 / 21 | 13 | 89 / 16，86 / 16 |
| G2W5 | 16 / 30,720 | 20 | 0 / 0 | 11 | 100 / 19，100 / 18 |

这些短测没有轮换。每对均有两次日志同步和两次见证同步。各进程模式的首对另加 2 次 IPC 和 3,840 字节，两个仲裁模式首对再加 2 次仲裁访问。G2W5 的两轮 5 秒各另有 4 次巡检，合计每轮 31,896,080 字节。前台零前缀比对不能推断后台无历史读取。短测用于核对调用路径，不据此比较不同可靠性承诺的速度。

## 重复调用消除与原门槛

- 本次复算 12 月 18 日 [`9fcfda10` 完整读取版](https://github.com/spafee/GTraderPlatform/blob/9fcfda1001839c9b118a6d62da695c4fc1d322a3/applications/execution_projection/src/grc2_route_outbox_v1.cpp) 的两组 Linux 回环 G2W4 原始记录，共 13,200 对。二进制摘要 `e4abffb8d1f3e4d23828debc2a93569e36ca5a29baf01fc59a85dc263cd4639f`。普通对 16 次 IPC、30,720 字节、20 次仲裁访问、17 次前缀比对和 9 次活动 Ready 读取。首对分别为 18、34,560、22、17 和 9。两次 300 秒各有两次轮换，轮换对分别为 21、40,320、27、38 和 9，另有第 3 次见证同步。对应的[紧邻检查合并](https://github.com/spafee/GTraderPlatform/blob/59b07b92d2b3cf07285b26673451e68a9ed27523/docs/verification/2026-12-18-quorum-reads/README.md)仅复用同次、已验证的活动段位置，不得跨请求、跨代或绕过外部证据。两组 30 秒分别 451/600、599/600，滚动最低 11、19。300 秒为 3,503/6,000、4,985/6,000，最低 0、12。
- 后续 [#364 分块读取记录](https://github.com/spafee/GTraderPlatform/pull/364) 单独列示。测量提交 `cb9482d0`，本次未获得该版本两组原始目录，以下引用报告。G2W4 30 秒为 547/600、600/600，最低 16、19。300 秒为 3,894/6,000、5,333/6,000，最低 8、14。G2W5 300 秒为 5,999/6,000、6,000/6,000，最低 15、18。保留此前 [G2W5 中断](https://github.com/spafee/GTraderPlatform/blob/59b07b92d2b3cf07285b26673451e68a9ed27523/docs/verification/2026-12-18-quorum-review/README.md) 和未定位异常，不能与后续成功样本拼接。
- 12 月 19 日在 `903efdef` 干净工作树补跑 G2W3，本机 macOS arm64 Release，Apple clang 21。二进制摘要 `fd09c9bb7b7d4f19642e6b6ab23181f7871dd4cba1cd932e339a98b57384aa70`。后台和进程各 2 秒、5 秒，按时 40/40、100/100，各轮滚动最低均为 19。两种模式原工具退出码均为 1。280 对逐一核对，首对和普通对的计数与上表两种 G2W3 相同。本次未在 #383 重做仲裁长测。

正式要求每秒 20 对，30 秒和 300 秒分别在截止前完成全部工作，每毫秒起算的完整半开窗口 [t,t+1000) 均至少完成 20 对。排空不补计。尚须在准确候选上同源多轮重测，复核进程失联、回滚、损坏、同步失败、轮换、丢回复、旧令牌和仲裁失效。不得调低阈值、改变检测窗口或通过降级目录抵消失败。

## 离线复算

[topology.py](topology.py) 只读同一构建的完整报告与两份 JSONL，重算每个滚动秒、首对、普通对和轮换对计数，校验报告总数，输出原始文件 SHA-256。脚本成功只代表复算一致。本次读取本地采集副本，未将完整原始日志提交到仓库。以下变量分别指本资料目录、12 月 16 日 matrix 和 12 月 18 日的 runA、runB 所在父目录。

```sh
python3 -B "$DOC/topology.py" "$MATRIX"/*-41527-*
python3 -B "$DOC/topology.py" "$READS/runA/full/soak" "$READS/runB/full/soak"
```

脚本按参数顺序及短、长两轮依次拼接每份 JSONL 的 32 字节 SHA-256，再对拼接结果取 SHA-256。历史原始记录的复算结果如下。对进程短测的一处请求数减 1，脚本拒绝总数不一致。将不同版本的进程报告混入同次复算，脚本也会拒绝。

| 原始记录顺序 | 文件数 | 汇总 SHA-256 |
| --- | ---: | --- |
| 12 月 16 日 13 到 20 号 | 16 | `92842bc391b643199a03ee99eee96ee726eecc541779108cb776dba2c4c74271` |
| 12 月 18 日 runA、runB | 4 | `172ad7c7ca7b6dd1b622c0e090bc159ba63a7259cb7ba471bfdf3832ea9f9eb6` |
| 12 月 19 日 witness、process | 4 | `489e0e509d735f64e85c602f41063e2b081784d67445a81e44f51266786f0718` |

新采集时可在干净的 `903efdef` 工作树运行下列命令。保留两轮原工具退出码。复跑的时间和二进制摘要取决于构建与环境。

```sh
set -eu
out=$(mktemp -d)
cmake -S . -B "$out/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$out/build" --parallel 2 --target gtrader_grc2_route_outbox_v1_test
for mode in witness process
do
  rc=0
  python3 -B tools/gro2_persistent_soak.py --binary "$out/build/gtrader_grc2_route_outbox_v1_test" \
    --build-type Release --history-format "packed-varied-$mode" --history-pairs 41527 \
    --active-segment-frames 4096 --durations 2 5 --rate 20 --require-on-time \
    --require-rolling-pps 20 --output-dir "$out/$mode" || rc=$?
  echo "$rc" > "$out/$mode.status"
done
python3 -B "$DOC/topology.py" "$out/witness" "$out/process"
```
