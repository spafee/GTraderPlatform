# 2026-12-03 远程模拟接收端 fencing 验证

## 本机

AppleClang 21.0.0.21000101，macOS arm64。Debug 和 Release 的 `simulated_epoch_fence_v1`、`remote_fencing_sim_v1` 各 2/2 通过。新测试每次调用都启动新进程并恢复同一个日志，覆盖旧 term、正确 term 但错误 writer、重复晋升、并发晋升、跨 term 重放、精确二进制载荷及拒绝非法输入。临时构建移除预期 term 比较后，首次错 term 的晋升错误返回 `GRANTED 1 101`。原始构建按预期返回 `TERM_MISMATCH`。

另用 OpenSSH 10.5p1 在回环地址启动临时非 root 接收端。两把一次性 writer key 分别绑定受限命令，客户端核验一次性主机密钥。观察到以下返回和退出码。

| 操作 | 返回 | 退出码 |
|---|---|---:|
| 初始化 | `READY` | 0 |
| 晋升 writer A | `GRANTED 1 101` | 0 |
| A 提交操作 201 | `APPLIED` | 0 |
| 晋升 writer B | `GRANTED 2 102` | 0 |
| A 重试操作 201 | `FENCED` | 3 |
| A 以当前 term 提交操作 202 | `FENCED` | 3 |
| B 重试操作 201 | `REPLAY` | 0 |
| B 提交操作 202 | `APPLIED` | 0 |
| 新接收端进程恢复日志 | `STATE 2 102 2` | 0 |

临时进程、日志和密钥在测试后清理，系统 SSH 配置未变更。

## 独立主机验收

当前会话没有可用于该实验的已授权独立主机目标，尚未执行[两台独立主机验收](../../examples/remote_fencing_sim/README.md)。回环结果只验证 SSH 真实传输和接收端身份绑定。接收端为单机持久权威，结果没有覆盖接收端故障切换、日志复制、自动仲裁或交易外部效果。
