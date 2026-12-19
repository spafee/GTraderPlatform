# #337 两个业务域的归档和录制成本

代码基线 `6d3ceea49311cfce8bc48bc1714656759c772e2d`。macOS 26.7.3 arm64，Apple Clang 21.0.0，Release。仅同机离线模拟。

## 复核

```sh
d=docs/verification/2026-12-19-owner-archive
out=$(mktemp -d)
cmake -S . -B "$out" -DCMAKE_BUILD_TYPE=Release -DGTRADER_TEST_OWNER_REPLAY=ON
cmake --build "$out" --parallel 4 --target gtrader_memory_owner_replay_v1_test gtrader_position_owner_replay_v1_test gtrader_owner_archive_v1_test gtrader_replay_snapshot_v1_test
python3 -B tools/check_owner_replay_v1.py "$out" --position
ctest --test-dir "$out" -R '^(owner_archive|replay_snapshot)_v1$' --no-tests=error --output-on-failure
"$out/gtrader_memory_owner_replay_v1_test" --measure > "$out/flow.csv"
python3 -B "$d/summary.py" "$out/flow.csv"
python3 -B "$d/summary.py"
```

每轮预热 40 对，保留 800 对。两次独立会话使用相同初态、端口和业务断言，交替切换录制开关顺序、撤单和成交先后。每次执行 8 个事件，含迟到重投。录制时独立线程先绑定队列，交易线程在后台建文件和同步完成之前即可推进。每个会话的预分配队列恰能容纳全部 8 条记录，每条逻辑记录 688 字节。关闭录制时跳过发布且无后台线程。计时区间仅为这 8 次 Event Loop 交付及业务断言。启动、停止、同步完成、文件回读和清理不在该区间内，末事件后到线程退出的耗时单列。原始样本为同目录三份 CSV。汇总按排序后的上取整秩取分位数，差值按每对先相减。

| 轮次 | 关闭 p50 / p99 ns | 开启 p50 / p99 ns | 配对增量 p50 / p99 ns | 末事件至线程退出 p50 / p99 ns |
|---|---:|---:|---:|---:|
| 1 | 1625 / 3083 | 2125 / 19292 | 500 / 15917 | 504375 / 801875 |
| 2 | 1583 / 3125 | 2083 / 15084 | 500 / 13667 | 495416 / 694500 |
| 3 | 1625 / 3083 | 2000 / 17958 | 458 / 13124 | 495875 / 731292 |

共 19,200 条录制交付，未丢记录。录制开启时 p99 明显上升。短窗口内的调度、文件创建竞争、计时及断言开销都可能影响尾部。首轮可能与本机其他构建重叠，保留原始结果。此数据不能推算持续吞吐、单事件固定成本、掉电恢复能力或生产 SLO。长时间录制、跨文件轮换、独立封口保管和原存储 20 对/秒门槛需分别验证。

## 业务和故障覆盖

- 全内存交易和持仓投影均在 Event Loop 中录制，由独立线程写 GOA1，关闭后从文件读取，用隔离业务实例重新计算。全内存交易复用旁路事实的 23 个字段，既有 MSF1 帧格式保持不变。持仓投影保留有符号手数和重复标记。
- 暂停第一次同步，Owner 可再发布 128 条，释放后后台按最多 64 条成批提交。超限、短写、同步失败、无效字段、时间倒退和生产者序号冲突均无法签发完整封口。回读拒绝不同配置或实验模式、错行数、损坏、截断和多尾。
- 快照由独立的定时器与成交夹具验证，复用输入版本及回演校验。进程内保留完整前缀，跨切点重复成交只核对本次观察。尚未序列化业务快照，也没有独立证明上游来源无遗漏。
