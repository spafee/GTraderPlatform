# 离线效果前缀验证

本次只验证 `SimulatedQuorumFenceV1` 的离线模拟权威。交易热路径与实际外发权限均不变。

## 故障和边界

- 原版本在效果键被删除后可将相同操作再次返回为 Applied。候选使用同事务推进的数量和 SHA-256 前缀，以及由已验证截面重建的内存 ID 索引。已知 ID 只能查询。
- 回归覆盖效果删除、同值重写、删除重建、效果头重写及事务前重写、修订号递增时的回退和分叉、响应丢失、跨实例并发推进。旧见证不能直接迁移。
- 无 SHA-256 后端时验证新增被拒绝，摘要相关测试以 CTest Skipped 标记。冷截面默认 4096 条，最大 65536 条，达到上限后保留查询并拒绝新增。
- 见证文件与 etcd 同时回滚仍需独立故障域证据。循环回放与主机故障验收不由此项证明。

## 复验

从仓库根目录运行，分别配置 Debug 和 Release，并构建以下目标。

```sh
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE="$CONFIG" -DBUILD_TESTING=ON
cmake --build "$BUILD" --target gtrader_simulated_quorum_fence_v1_test \
  gtrader_simulated_etcd_gateway_txn_v1_test gtrader_fenced_ingress_simulation_v1_test \
  gtrader_manual_etcd_quorum_fence_v1 -j4
ctest --test-dir "$BUILD" --output-on-failure \
  -R '^(simulated_quorum_fence_v1|simulated_etcd_gateway_txn_v1|fenced_ingress_simulation_v1)$'
python3 -B tools/check_receiver_quorum.py "$ETCD_DIR" \
  "$BUILD/gtrader_manual_etcd_quorum_fence_v1"
```

macOS arm64 Debug、Release 定向测试各 3/3 通过。关闭
`GTRADER_ENABLE_PLUGIN_SHA256` 后，测试验证新增拒绝并报告 Skipped。
本机使用三个独立进程的 etcd 3.6.17，官方 darwin-arm64 压缩包 SHA-256
为 `8a133f870071370311a031f3bfda1d4c0bbfe1d73c53e23223b0363957813d76`。
健康检查、进程竞争、主节点停止、失去多数及恢复流程通过。该轮替换主节点并验证多数的
`majority_ms` 为 1652，属于本机诊断，不能作为异机接管 RTO。
托管 Ubuntu Release 和独立物理故障域验收仍待完成。
