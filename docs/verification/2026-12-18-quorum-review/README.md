# G2W5 压测中断时的提交位置

2026-12-18 · [#337](https://github.com/spafee/GTraderPlatform/issues/337) · [原测量方法](../2026-12-18-quorum-reads/README.md) · [模拟存储协议](../../architecture/ADR-0025-GRO2-PACKED-HISTORY.md)

## 已确认的进度

原始程序取自 `9fcfda10`。同机三个成员，预置 41,527 对历史，活动段上限 4,096 帧，按 100 对/秒输入，60 秒计划共 6,000 对。第 3,873 对报告存储故障。保留该轮失败，不用成功复测补齐样本。下表只涉及持久化模拟。全内存交易端不经过这条链路。

| 已核对证据 | 结果 |
| --- | --- |
| 客户端故障 | 完成 3,872 对，下一笔从零起的序号 3,872，事件 4173，计划 3958，委托 4774 |
| 三个停止成员的副本 | 原身份一致，逐成员线性一致读取同一测试前缀。修订号 17898，共 8,948 键，按键排序后的记录相同，含另一轮短测 |
| 当次命名空间 | 创建修订号 2405。7,745 次追加和 1 次轮换。单一写入者，末尾没有未决意图、隔离键或复查键 |
| 修订号 17897 | 头版本 15493，673 字节，含计划 3958 的 Ready 意图 |
| 修订号 17898 | 905 字节的 `/op/15493` 创建与 268 字节的空闲头更新同一修订，头版本 15494。前一状态和新见证逐字节相符 |
| 本地副本 | GRC2 末笔已记录委托 4774。活动段 3,649 帧，逻辑末位 36,682,796。Ready 到 3958，Unknown 与 GTW1 末笔成交到 3957 |

**结论**　计划 3958 的 Ready 已提交，未观察到该计划的 Unknown。这个模拟路径要求 Ready 完成后才申请 Claim，持久化 Unknown 并复核授权后才可发布。现场没有该计划已越过发布门槛的证据。保留预占，停止旧实例，不自动补发。实际外部受理与成交仍须凭柜台原始标识及完整回查确认。

## 超时的解释

客户端连接的成员为跟随者。11:29:25.347 开始的一次事务在约 1.001 秒后记录结束。两个成员的慢应用日志含相同请求标识、创建修订号、头版本、操作键和写入长度，分别记录 1.153 秒和 1.390 秒。它们对应上述 Ready 提交，不能相加。事务统计没有提供足够信息把客户端超时与应用日志按请求标识直接连接。不能仅凭记录结束时间判定多数派提交的精确时刻。

11:29:25.356 至 11:29:26.356 期间，主机卷忙 966 毫秒，105 次写入完成，累计写耗时 19,951 毫秒。该计数包括并发写及其他进程，只能说明时间重叠。旧记录的 `unresolved=0` 在停止工作线程前取得，当时该接口固定返回空。新故障记录改用计划号和 [Owner 当时的阶段](../../../applications/execution_projection/include/gtrader/execution_projection/owner_causal_execution_loop_v1.hpp)，无活动项为 −1。

## 复核与限制

在已停止的测试集群上对成员目录取副本，仅按原集群及成员身份启动副本。逐成员用 `etcdctl -w json get /gtrader/offline/gro2/v1/ --prefix` 读取，比较三次返回的修订号和完整键值列表。保留其中一份原始响应为 `export.json`。对故障命名空间的头另用 `get "$key" --rev="$revision"` 取 17897、17898 的记录，以十进制修订号字符串为键、对应的 `kvs[0]` 为值保存为 `history.json`。将该轮工作目录副本存为同级 `client/`。在本目录运行 `python3 -B verify_snapshot.py "$CASE"`。原始导出含写入者令牌，只保留在受控测试目录。

[复核脚本](verify_snapshot.py)限定本次单写入者、连续修订号和固定测试数据。按本地两段原文计算每次追加的前缀摘要，核对提交位置、封口、清单链、每次操作和最终见证，另核对 GRC2 与 GTW1 末帧。缺操作、换见证、否决键、损坏尾帧等 15 个变体均被拒绝。此脚本不验证整个压缩历史、原始文件身份或来源完整性，不清除意图，不颁发新令牌。原始成员文件及选定的本地文件共 23 项，前后 SHA-256 一致。

## 迟到与丢失应答回归

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4 --target gtrader_gro2_quorum_head_v1_test \
  gtrader_manual_gro2_quorum_store_v1 gtrader_gro2_process_store_v1_test \
  gtrader_grc2_route_outbox_v1_test
ctest --test-dir build -R '^gro2_quorum_head_v1$' --output-on-failure
GTRADER_GRC2_BENCHMARK_BINARY="$PWD/build/gtrader_grc2_route_outbox_v1_test" \
  python3 -B tests/gro2_persistent_soak_test.py
python3 -B tools/gro2_quorum_lab.py --build build --etcd-dir "$ETCD_BIN" --output-dir "$NEW_DIRECTORY"
```

试验在传输层上方控制原事务的投递或应答，分别使用内存模型和新建的三成员 etcd 回环集群。G2W4 和 G2W5 各覆盖 5 种迟到顺序和 4 种已写入后丢应答或抛异常的情况。另验证复查通知晚于接管读取、早于换令牌写入的竞争。保持一秒客户端上限。

- 读到旧头不能排除原请求迟到。一次投递的旧 prepare 可能在观察后生效。先换令牌或先隔离时它必须失败。
- 仍有意图时，两种候选见证均不得取得授权。迟到的原 commit 只能按旧意图原子写入一次。隔离先到则禁止推进。
- 返回不确定结果的旧实例永久失效。新对象只在状态匹配时才能通过头部校验。完整冷审、独立断权、业务对账仍各自必要。

该实验没有注入真实网络抖动或整机故障。保留原 30 秒、300 秒吞吐与滚动窗口验收。分级容量、计划到完成延迟和积压清空时间另列。没有据此宣告整机 RTO 或 RPO 达标。
