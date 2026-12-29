# 三台测试主机离线接管复验

2026-12-29 · #399 · 受测主干 `30982ea857f3cd10d59588c1b8ce2fd4564e03e4`。只启动离线测试进程。未连接实盘，未关闭宿主机，未调整网络、供电或系统服务。

## 结果

[矩阵](matrix.jsonl)共 132 例，覆盖旧主、备用与模拟柜台的六种部署排列。66 次接管成功，30 次阻断，18 次缺少失权证明，12 次要求重新查询，6 次授权结果未知。后三类及阻断均未发送新单。成功样本逐例核对 8 条事实，共 528 条。66 次中 24 次没有已确认的本地前缀，按存活模拟柜台重建。全矩阵共拒绝 132 笔旧主报单或撤单。

从故障注入前到首笔合法新单被模拟柜台接收，成功样本为 335.270–746.007 ms。至唯一授权与续单回执的最长时间为 764.791 ms，包含协调器和 SSH 通道开销。时间仅适用于本次离线负载。

[双进程退出](dual.jsonl)覆盖六种排列及有、无本地前缀两种条件，12/12 均阻断，最慢 449.483 ms。旧主与柜台同时退出后没有足够证明，未产生新单，不能计为恢复成功。每台机器的稠密恢复测试均通过。

## #562 候选复验

考虑到 #562 修改了恢复授权路径，另用候选 `2a79b638bddf19e9991a8d97212e3b0b6a7a48f9` 重新构建并部署。其[矩阵](candidate-matrix.jsonl)132/132 符合预期，66 次接管的首笔模拟接收为 340.652–602.293 ms，至回执最长 642.425 ms。共核对 528 条事实，拒绝 132 笔旧主报撤单。[双进程退出](candidate-dual.jsonl)12/12 阻断，最慢 324.258 ms。三台稠密恢复测试通过。

候选的 actor、broker、dense SHA-256 分别为 `34557a0e20b96a57c11526405e227980e015ae7d889f83db499f465384b2d08c`、`b9cd7e2f24dcd51a6e959b4860ce3425e1c9163603c8d32fedad1048b8b1f2e6`、`b9a4b0fd53713e4a48ccef04a16332bc7dd3bbf093186d335771e18b99715cf5`。候选证据仅对应此提交。

## #562 合入版本复验

合并主干 `e7132350ab6f550eea47f2c8ff9bdf2a544dd5f7` 与受测候选的文件树均为 `f59d71bfcc72ca3d940d3f336bc1d520004ddd23`。以下为合并前的三机复验。

提交 `b01b677f031c5e72d816717de4ba28a6ca252506` 补充冷更正证据传递后，重新构建并部署。其[矩阵](b01-matrix.jsonl)132/132 符合预期，66 次接管的首笔模拟接收为 335.402–554.675 ms，至回执最长 572.762 ms。共核对 528 条事实，拒绝 132 笔旧主报撤单。[双进程退出](b01-dual.jsonl)12/12 阻断，最慢 323.220 ms。三台稠密恢复测试通过。

该次使用 GCC 13 Release，随测试程序携带构建机的动态运行库。actor、broker、dense SHA-256 分别为 `b6f393a24e7d7f667d6ec42f6621ebd4aa2f616324c16eeb9bb3a5d73135fc52`、`98b9715889fdf69486873907f39964a721deb5c1a05c23d0b9260b1a6cbd828b`、`50bae02b0030c0d3854cde90154cc7899119fcb9207076fa5c51afd1437f340c`。

## 证据边界

三台机器的 machine-id 与 boot-id 哈希各不相同，均未检测到虚拟化。按部署顺序，machine-id 哈希前 16 位分别为 `4b351311e2816fca`、`bdd3b7b9469eb5a5`、`dcd727d3ceffbc9d`，boot-id 哈希前 16 位分别为 `4e2cc186835e101e`、`efca2b2f2d572a37`、`0dac27c9dabe436e`。这些观测不能证明供电、网络、存储和仲裁故障域独立。

故障注入终止指定测试子进程或由协调器隔离消息，未造成整机断电。RPO 的分母仅为存活模拟柜台可重建的截止事实，样本内未发现丢失。柜台与旁路同时无法重建的独有事实仍可能丢失，未决继续冻结。生产环境单故障域 RPO 0、RTO ≤10 秒及物理失权隔离仍待验收，不能由本次结果推导。

## 复核

```sh
p=docs/verification/linux-399-1229
v=docs/verification/linux-399-1228
python3 -B "$v/verify.py" "$p/matrix.jsonl" 3
python3 -B "$v/verify.py" "$p/dual.jsonl" dual
python3 -B "$v/verify.py" "$p/candidate-matrix.jsonl" 3
python3 -B "$v/verify.py" "$p/candidate-dual.jsonl" dual
python3 -B "$v/verify.py" "$p/b01-matrix.jsonl" 3
python3 -B "$v/verify.py" "$p/b01-dual.jsonl" dual
```

受测代码在主干提交上用 GCC 13 Release、静态 libstdc++ 和 libgcc 构建 `gtrader_counter_cold_takeover_v1`、`gtrader_fenced_counter_v1_test`、`gtrader_counter_dense_recovery_v1_test`。三台部署相同的测试二进制、私有运行库和 `remote.py`。二进制 SHA-256 分别为 `6a29a470a77886bcb51cd96f412dca44fcb0f20d31bb61351de479aa4a7722c7`、`309c5645e45f777c14a64915f0e62594b0efaa8eb3c486f46bd6ec4c209f1d0b`、`3844391d3ef09ba778ee7bad739faf2c466e03ea4e555a15c20cba5f4dc3b631`。运行库未提交到仓库。

重新演练时，将上述程序命名为 `actor`、`broker`、`dense`，将 `remote.py` 与运行库放在每台机器相同的独立目录。用 SSH 自行提供认证，禁止在仓库保存凭据。以下变量由操作者设置。

```sh
python3 -B "$p/ssh_wrappers.py" "$WRAPPERS" "$REMOTE_DIR" "$HOST0" "$HOST1" "$HOST2"
python3 -B "$v/matrix.py" "$WRAPPERS" 3 > matrix-run.jsonl
python3 -B "$v/dual.py" "$WRAPPERS" > dual-run.jsonl
```

最初一次启动时第一台目录尚未解包，协调器出现缺少回复。该次为环境准备失败，已中止，未计入上述矩阵。正式样本在三台目录和校验和核对完成后重新运行。

## 主干复验与迟到心跳

2026-12-29 · #399 · #565。下列进程演练使用相同的六种角色排列、300 ms 心跳超时与原有核账要求。使用上文验证脚本，矩阵参数为 3，双进程退出参数为 dual。

| 受测程序 | 矩阵 | 首笔接收最大值 | 至回执最大值 | 双进程退出 |
| --- | --- | --- | --- | --- |
| e7132350 同树 b01b677f，复用原程序 | [首轮](main-first.jsonl) 131/132，失败 | 不验收 | 不验收 | 未运行 |
| 同一程序，独立整轮复验 | [132/132](main-repeat.jsonl) | 489.398 ms | 509.638 ms | [12/12 阻断](main-dual.jsonl) |
| 6b76563d，离线演练修复 | [132/132](late-matrix.jsonl) | 505.977 ms | 529.515 ms | [12/12 阻断](late-dual.jsonl) |

首轮 zero_prefix 的旧主、备用和柜台分别为 2、0、1。预期第二次 PING 时收到 SUSPECT 300，尚未注入故障。校验 main-first.jsonl 应返回失败。协调器看到首次 PONG，无法确认备用端收到回复的时刻。完整复验未拼接首轮样本。两次完整通过的矩阵各有 66 次接管，核对 528 条事实，拒绝旧主 132 次报撤。物理故障域仍待验。

另在原程序中复现了超时后迟到的 PONG 触发失权证明断言。备用端改为遇到非 FROZEN 首标记即阻断，不跳过异常数据寻找后续授权。三台逐台运行 tests/counter_host_loss_v1_test.py 的 check_readiness，完整回复与分片残余在超时后到达时均返回 BLOCKED NO_PROOF。该修复不消除链路延迟，不能据此判定首轮超时的根因。

6b76563d 使用 GCC 13 Release 和相同的私有运行库。三机核对 actor 和 broker 的 SHA-256，分别为 `ec637a4a6d5915a04a37987072f2a1f41067a36e626a9936a13adbe051b53370` 和 `e8d758eeeefde4ce939aa29611539f985f18c7be8c51e12a192db64f06c94a91`。驱动和校验脚本来自 #563。

只读检查发现三台测试目录分别位于不同 WWID 的 RAID 逻辑盘上。每机到另两机共用本机一个千兆接口，前两机去往第三机的下一跳地址相同。未核实底层磁盘、供电、交换网络及仲裁隔离。未修改网卡配置或执行断电。
