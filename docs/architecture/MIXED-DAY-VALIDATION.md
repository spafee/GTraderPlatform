# 混合委托、异步补写和失权验证

对应 #337、#397、#398、#399、#396。将原 day-validation 的两次本地实验按场景迁移到现行离线模拟。交易由 InMemoryExecutionV1 和模拟柜台处理，成交与撤单先在内存中生效。持久化进度不参与下单准入，恢复凭据不能授权重发。业务组、多段应用和单个受保护会话分别核账，口径见[结算契约](MEMORY-SETTLEMENT-CONSUMER.md)。

## 交易日与重开

| 阶段 | 验证内容 |
| --- | --- |
| 输入 | 50 万槽位，20 个 72 分钟周期，每周期先按每秒 4,000 笔发布 5,000 笔，再均匀发布 5,000 笔。独立输入、接收、回报生成和交易线程。32 是本场景的在途窗口 |
| 成交与撤单 | 每四笔各委托两手，依次为接受后全成、分两次成交、部分成交后撤余、全撤。注入 3 或 6 毫秒回报停顿，逐次核对持仓、在途和撤余冻结。沿用 50 毫秒行情时效保护 |
| 封账 | 每 5,000 笔检查一次，共 40 次。20 万笔委托、10 万条撤单请求、40 万条回报共 70 万条事实。持仓 25 万手，15 万手撤余在封闭核账前仍受保护 |
| 冷恢复 | 未封闭的模拟柜台证据必须被拒绝。封闭后按独立查询逐单核对成交、撤单状态及请求号，保护余量清零，剩余 30 万槽位 |
| 异步补写 | 故意让交易期间的交付确认停在零。网关退役并完成核账后，独立写线程通过 MemorySidecarV1 每批最多写入 32 条。确认 70 万条均已写入且无待写 |
| 重开 | 销毁写端和交易所有者，子进程重开数据和见证文件。逐条对照模拟柜台原始事实与交付顺序，第二次领取同一恢复凭据必须失败。此处复用已领取的模拟柜台状态，不证明整机失效后的授权安全 |

默认 CTest 的 memory_generation_v1 用 64 笔覆盖补写、重开和重复领取，daily_soak_guard 检查监督器拒绝路径。GitHub 托管 Ubuntu Release 按与混合全天监督器相同的单进程 4 GiB 地址空间上限运行日量功能回归。

```sh
build/gtrader_memory_generation_v1_test --daily-mixed32-preview-functional config/system.conf
```

这次预演保持峰值间距，只把疏流间距缩至 500 微秒。20 万笔计划用时 75 秒，行情时效用计划时钟，输出 functional_only=1 和 full_day=0。实时时钟缩时诊断用 --daily-mixed32-preview，macOS 还可用 --daily-mixed32-preview-interactive。缩时结果不能用于长稳或性能验收。项目性能仍由[现行规则](CURRENT.md#全项目性能验收)判定。

仅在独立 Linux 验收环境确认无同名任务、内存和控制组余量足够后，使用新的摘要文件启动全天模式。

```sh
python3 -B tools/run_daily_soak.py --mixed32 build/gtrader_memory_generation_v1_test config/system.conf mixed-day.json
```

监督器绑定实际执行文件。负载和子进程实测都须至少 86,400 秒，子进程最多 87,120 秒。缺失检查点、提前退出、保护停止、计划时钟、重开不符或重复领取未被拒绝均不通过。复核最后完整进度及拒绝码。此项与原 --business 和串行模式单独报告。

## 分区与复联

counter_host_loss_v1 分别测有确认前缀和零前缀。默认通过本机 UDP 回环转发，丢弃第 4 次探测。丢包证据须在 300 毫秒超时前单独到达，超时后补交或无法判明先后顺序的样本均拒绝。接管后旧主提交和撤单均遭拒绝，接收端重开核对后旧主仍能回答第 5 次探测。保留迟到心跳拒绝、无证明拒绝、回滚、损坏、未决冻结、失去本地文件及新授权接管等检查。

独立 Linux 来宾机可用 --partition-peer 指定接受 live 参数的启动器，在来宾机中执行 `python3 -u tools/offline_partition_peer.py "$ACTOR"` 并转发标准输入输出。要求 Python 3.12、ip、tc、netem 及创建独立网络命名空间的权限。只在该空间的回环接口注入丢包，核对实际丢包计数后解除。上述两类心跳验证均不证明物理网络或机房失效。

## 镜像资源限制

在一次性 Linux 环境使用 Python 3.12、ip、tc、至少四个可用 CPU、独立临时块设备文件系统和已委派 cpu、io 的 cgroup v2 父组。下列命令在仓库目录执行，SCRATCH 和 CGROUP_PARENT 分别指向两个已准备好的目录。

```sh
cc -std=gnu99 -O2 tools/offline_mirror_sink.c -o build/mirror-sink
python3 -B tools/offline_sidecar_limits.py build/gtrader_memory_generation_v1_test build/mirror-sink "$SCRATCH" "$CGROUP_PARENT"
```

每组 2 万笔，读回 7 万条镜像事实。依次运行基线、CPU 每 100 毫秒限 25 毫秒、块设备写入 1 MiB/s、独立回环 8 Mbit/s、联合限制。可用 --reverse 反序核对。每组分别记录核账、限速计数、读回和失败原因。镜像导出线程使用单独的 CPU，限额施加在外部转发和落盘组，镜像不给交易线程发确认。该实验无法证明应用内归档线程、物理磁盘或网卡的隔离。默认 offline_sidecar_limits 只验证证据判定和隔离保护。
