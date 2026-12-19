# #337 存储单批等待与完整滚动秒

2026-12-19，macOS 26.7.3 arm64，Apple Clang 21，Release，G2W3 本地后台和独立见证，同机离线模拟。保留每秒 20 对、30 秒和 300 秒的原门槛，每毫秒起算完整半开窗口。每对包含 Ready 和 Claim，后者持久化 Unknown。全内存外发另行验收。

## 基线实测

下表均使用 #383 `903efdef`，二进制 SHA-256 为 `fd09c9bb7b7d4f19642e6b6ab23181f7871dd4cba1cd932e339a98b57384aa70`。每次均用新目录。a、b 与同机另一份平台 CTest 重叠。c 等该测试套件及单独的累计基线测试退出后再运行，仍有普通桌面活动和本机编译。

| 轮次 | 时长 | 完成情况 | 最低滚动秒 | 不足 20 的窗口数 |
|---|---:|---|---:|---:|
| a | 30 s | 完成 28 对后断言中断，未进入 300 s | 不出结论 | 不出结论 |
| b | 30 s | 600/600 按时 | 18 | 1,096 / 29,001 |
| b | 300 s | 完成 2,077 对后断言中断 | 不出结论 | 不出结论 |
| c | 30 s | 600/600 按时 | 18 | 805 / 29,001 |
| c | 300 s | 5,999/6,000 按时，末对在 300,002 ms 完成 | 7 | 57,242 / 299,001 |

a、b 的最后完整样本分别在 4,537 和 140,175 ms。只读检查两处原测试目录，最后一对都已存在匹配的 GRO2 Ready 和 Unknown 帧、提交位置和独立见证，但成交流水中还没有该对经济记录。第 29 和第 2,078 对对应计划号 114 和 2,163。不能据此判定是否已完成网关交付，不得自动重发。第 2,078 对的中断与第 2,049 对的首次轮换有间隔。

同目录 CSV 是原始 JSONL 中各条 sample 的选定数值列，按原顺序压缩。用 `python3 -B docs/verification/2026-12-19-claim-wait/rollup.py` 复核。脚本拒绝把中断前缀当完整试验。原始 JSONL 的 SHA-256 如下。

```text
a 30 28 f4f3fdc3c1da882f2ffde84b88ccfca514a125c3b7d48be9f46c0e0d88fb6f91
b 30 600 4c7d16a1765f78a28ae8b3cc054c38ca244b8acfda22c19614b6cbfbacf757ee
b 300 2077 436e53ce75c99023100b0db39be85868e5a1e0c9a48b570dcd46df36e47b0198
c 30 600 0a20b88396aee73401e7e325babf004ae696da43afb10d5b065362d5a38e8be8
c 300 6000 5b044f761054194dd870ef5da246bf79a767b06a3686419356867fc37267dbbd
```

## 同机重现

使用 `8f0289bf` 的诊断夹具与另一份 `3d3ceadd` 联合候选的 `gtrader_cumulative_baseline_format_v2_test --v9` 同时执行，后者自身成功。两次短试验分别在第 32 和 42 对的 5 秒等待到期，均记录 Owner 阶段 9（WaitClaim），完成数 0，未收到 Stopped，队列深度均为 0，存储未报告故障。这里的完成数指当前单命令 Owner。

第二次短试验仅采样本次创建的存储试验进程，间隔 50 ms。macOS sample 的 130 个采样点位于同一调用路径。以下为去掉地址的调用关系。

```text
Grc2RouteOutboxV1::claim_fresh_impl
  RetirementPublicationFenceV1::RetirementPublicationFenceV1
    flock
```

该路径已记录 Unknown，在发布给网关之前等待同一用户范围的发布锁。两套测试使用不同的临时数据目录，仍须经过同一把锁。该现象能解释受控重现时的停顿。原 a、b 没有相应线程栈，不能认定都卡在此处。成交写入路径也需要发布锁。

## 新增诊断及边界

旧的 `unresolved_current()` 仅在 Faulted 状态提供信息，正常等待超时会返回空值。新接口 `current_stage()` 只在所属线程读取当前阶段，不提供持久化结论。原断言和 5 秒期限保留，故障、超时及停止后不完整分开记录。子进程失败时 Python 工具将最后完整对数和新旧夹具的诊断行记入原 JSONL，仍返回失败，不生成成功报告。

`19291acd` 在开启测试计量的构建内，记录当前正在取得 Claim 发布锁的线程数，以及每对从开始构造到构造返回的总时长。它包括路径和身份检查、锁等待以及可能的调度间隔。只有单写者试验才能按对解释进程合计。旧版全部缺少该列时返回未知，部分缺失或时长大于 Claim 服务时间时拒绝汇总。未改锁的范围、授权复核、同步顺序和网关发布条件。

## 加入分段计量后的复核

`7c550a4d` 使用同一组参数和同一份并行基线，再次复现。试验在第 44 对等待 5,000,000,125 ns 后停止，[失败记录](overlap-failure.json)显示阶段 9 和 `acquiring_claim_fence=1`。最后完整的第 43 对 Claim 服务耗时 720.833 ms，其中发布锁构造耗时 711.445 ms，WAL 同步 0.044 ms，见[完成前缀](overlap-prefix.csv)。不能拿这三次短试验计算吞吐。

另用该诊断版本、不并发启动累计基线，做 2 秒和 5 秒短测。按时完成 38/40 和 100/100，最低滚动秒 18 和 19。发布锁构造最大值分别为 85,250 ns 和 55,375 ns。短测同样未通过。串行运行仍有性能缺口，不能把滚动秒失败完全归因于锁争用。含真实二进制的 Python 测试 39 项及 CTest 的单命令、批处理、恢复、轮换和发布前中断 5 项通过。

## 复现命令

原始长测用 #383 的干净工作树，诊断版另用干净工作树和新的构建目录。以下命令的门槛失败应保留返回码、原始目录和 stderr。每次试验均使用新目录。

```sh
out=$(mktemp -d)
cmake -S . -B "$out/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$out/build" --target gtrader_grc2_route_outbox_v1_test -j 3
bin="$out/build/gtrader_grc2_route_outbox_v1_test"
GTRADER_GRC2_BENCHMARK_BINARY="$bin" python3 -B tests/gro2_persistent_soak_test.py
python3 -B tools/gro2_persistent_soak.py --binary "$bin" --build-type Release \
  --history-format packed-varied-witness --history-pairs 41527 --active-segment-frames 4096 \
  --durations 30 300 --rate 20 --require-on-time --require-rolling-pps 20 \
  --output-dir "$out/witness" 2>"$out/runner.log"
```

并行诊断单独进行。使用上述命令把时长换为 15 和 30 秒，同时在另一个离线构建中运行 `gtrader_cumulative_baseline_format_v2_test --v9`。并行时序不可保证，未重现不代表问题消失。跨进程共享锁、完整历史重读以及轮换成本仍应分别评估。本次没有变更持久化协议、降低复核强度或重发任何未决命令。
