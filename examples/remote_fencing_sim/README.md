# 跨主机模拟接收端 fencing

两个 writer 通过已有 OpenSSH 通道向同一个接收端发送模拟操作。接收端在一个本地持久日志中串行处理晋升、fencing 检查与模拟效果。只有当前 term 和已绑定的 writer 可以写入。接收端不可达时，writer 没有可确认的提交结果。该接收端是单点故障域，实验只覆盖 writer 迁移与 stale writer 拒绝。没有权威复制、自动 failover 或交易接口。

## 构建与本机回归

在参与实验的主机上从相同提交构建。命令从仓库根目录执行。

```sh
cmake -S . -B build-fencing -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build-fencing --target gtrader_remote_fencing_sim_v1 -j4
ctest --test-dir build-fencing --output-on-failure -R '^remote_fencing_sim_v1$'
bin="$(pwd -P)/build-fencing/examples/remote_fencing_sim/gtrader_remote_fencing_sim_v1"
```

本机回归启动独立进程，并在每次操作时从原始路径恢复日志。它覆盖初始化、晋升竞争、重试、旧 owner 拒绝、跨 term 去重、模拟载荷长度和协议校验。

## 两台独立主机验收

旧 writer A 和新 writer B 使用各自获准的主机和密钥。接收端 R 可以放在 B 上，也可以使用第三台主机。R 上的受限实验 SSH 账户应已配置以下边界。日志由该账户拥有，路径在接收端私有的本地磁盘目录下。目录和二进制路径使用实际绝对路径，并且 writer 无权改动服务端文件或通过同一实验账户交互登录。

- A 的 SSH key 固定执行 `restrict,command="/path/to/gtrader_remote_fencing_sim_v1 receive /path/to/lab/authority 11 22 33 101"`。
- B 的 SSH key 固定执行 `restrict,command="/path/to/gtrader_remote_fencing_sim_v1 receive /path/to/lab/authority 11 22 33 102"`。
- R 上独立获准的操作员能以实验日志所有者身份运行 `init`、`promote` 和 `state`。这三个操作不通过 writer key 开放。
- 两台 writer 的 SSH 配置各有一个 `fence-receiver` 别名，目标均为 R。为每个别名只配置该 writer 的 `IdentityFile`，并使用预先核验的接收端主机密钥。

以下命令中的 `log` 取受限命令绑定的同一个绝对路径。为获得证据，分别记录 R、A、B 的主机与对应 SSH 会话来源、运行提交及各步骤的标准输出和退出码。

1. R 初始化新的实验日志，随后把 term 1 交给 A。

   ```sh
   log=/path/to/lab/authority
   "$bin" init "$log" 11 22 33                   # READY, 0
   "$bin" promote "$log" 11 22 33 0 101          # GRANTED 1 101, 0
   ```

2. A 在本机 shell 运行下面命令，并保留该 shell 中的 `term_a=1`。B 使用同一个 `submit` 函数定义和本机编译的 `bin`。

   ```sh
   submit() {
       printf '%s' "$3" | "$bin" request 11 22 33 "$1" "$2" |
           ssh -T -o BatchMode=yes -o StrictHostKeyChecking=yes \
               -o IdentitiesOnly=yes -o IdentityAgent=none -o ControlPath=none \
               -o ConnectTimeout=5 -o ServerAliveInterval=5 -o ServerAliveCountMax=1 \
               fence-receiver fence-submit
   }
   term_a=1
   submit "$term_a" 201 original                 # APPLIED, 0
   ```

3. A 暂停提交，R 把所有权切换给 B。重复一条已经过期的晋升命令会得到 `TERM_MISMATCH`。

   ```sh
   "$bin" promote "$log" 11 22 33 1 102          # GRANTED 2 102, 0
   "$bin" promote "$log" 11 22 33 1 101          # TERM_MISMATCH, 7
   ```

4. A 从保留的 shell 恢复提交。它同时验证旧 term 和猜测当前 term 的请求。

   ```sh
   submit "$term_a" 201 original                 # FENCED, 3
   submit "$term_a" 202 stale                    # FENCED, 3
   submit 2 202 guessed-current-term             # FENCED, 3
   ```

5. B 重试原操作，再提交一条新操作。R 用新的本地进程恢复日志并确认仅有两条效果。

   ```sh
   # B
   submit 2 201 original                         # REPLAY, 0
   submit 2 201 different                        # CONFLICT, 4
   submit 2 202 successor                        # APPLIED, 0

   # R
   "$bin" state "$log" 11 22 33                  # STATE 2 102 2, 0
   ```

只在看到约定状态行和对应退出码时记为协议结果。SSH 断开或响应丢失后，使用相同 operation ID 和精确载荷重试。晋升响应丢失后由 R 读取状态确认当前 term 和 owner，再按该状态行动。writer 重启后仍使用原 term，接收端会再次从此前的持久状态判断权限。

## 请求格式

单个 SSH 会话提交一个请求。接收端读取以下 ASCII 首行和直到 EOF 的 1–1024 字节载荷。整数使用非零的十进制 `uint64`，晋升命令的预期 term 可为零。

```text
FENCE_SIM_V1 <tenant> <producer> <partition> <term> <operation-id>\n
<exact payload bytes>
```

writer ID 由接收端命令绑定，协议不接收 writer 自报的 ID。当前 term 正确但 SSH 身份不匹配时仍返回 `FENCED`。非法版本、首行、整数或载荷长度返回 `INVALID_REQUEST`（6）。日志缺失、损坏或同步不确定时返回 `UNAVAILABLE`（5）。 接收端在持有日志锁时重新同步日志文件和父目录，确认内容及文件名均已持久化后才返回重放结果或状态。`APPLIED` 的唯一效果是该实验日志中的持久记录。
