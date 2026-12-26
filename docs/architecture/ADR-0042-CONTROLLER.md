# ADR 0042 持续控制器和异步归档监督

范围仅限离线模拟。沿用 [ADR 0041](ADR-0041-ARCHIVE-PROTECTION.md) 和[统一性能规则](CURRENT.md#全项目性能验收)。GRO1、GRO2 无外发权。磁盘、回放、核账和控制线程均不能补发订单。

## 1 控制器性能

Release 运行 gtrader_memory_business_group_v1_test。原四轮保留，再分别运行 --controller-multi-capacity、--controller-daily-capacity、--controller-lag-capacity、--controller-generation-recovery。每轮 50 万槽、20 万委托、峰值至少 4000 笔/秒。由 ContinuousTradingV1 接单、提交、接收回报并采样，按全样本 P99 验 B→C 10、A→C 50、A→D 100 微秒。跨日含旧回报与离线回放核账，不计为重新授权、归档搬迁或完整应用的时延验收。仅 GitHub 托管 Ubuntu Release 强制性能。其他平台追加 --functional-only。

## 2 离线应用

执行以下命令，目标目录必须不存在。

```sh
build/gtrader_continuous_sim --run ./example-run applications/continuous_sim/scenario.conf
```

accounts、strategies、contracts 取笛卡尔积，每条绑定发 rounds 笔。interval_us 控制合成行情间隔，day 和可选 next_day 指定交易日。segments=0 持续轮转，收到 SIGINT 或 SIGTERM 后完成本段再退出，段内仍会继续模拟。slots 为保留段数，独立于订单槽位。后台准备下一段、核验已撤权柜台和结算回执，所有者按序退役。未决保留，禁止用旧目录重新开仓。

## 3 监控

所有者在控制点刷新积压额度，默认每 10 ms 采样。高水位为每段三倍委托数加一行，回落至一半后恢复。新风险受限时允许已有回报。后台巡检磁盘与已核验副本身份、长度和内容。失效证据不再抵扣下一次采样的积压。主写失败或停滞 200 ms 后按段尝试独立异步写入，最多两次。退役后才暴露且缺少可核验备用的写入失败会停止并保留现场。保留失败原件，备用文件须逐字节匹配。心跳过期、资源不足或无法证明完整性时限制准入。告警计数为采样次数。

## 4 恢复

可信控制面检测到所有者丢失后调用 SupervisorV1::recover，撤销旧通道并收集柜台历史。独立截止、完整初始范围、资金持仓和订单证明、新任期和时间屏障均由外部可信方提供。禁止同一本地文件自证。重新回放并核对当前截止，全部柜台原子授权成功后只接收新行情。未决、缺尾、同长异史、旧任期或缺少跨段期初结转时冻结。接口仅支持完整首段，命令行不从历史目录自动恢复。不同文件不能证明异机独立性。

## 5 资源与保留

示例应用按每段 1 MiB 加每委托 64 KiB 保守规划，连同并发回放和预建合计不超过 1 GiB，磁盘预留 64 MiB。规划值不等于 RSS。仅移动已核账并退役的段。最近两段放 warm，更早放 cold，不自动删除。移动或核验失败停止，保留现场。存储回归覆盖 40 段和损坏注入。

## Linux 独立验收

6 CPU、磁盘和网络硬隔离，7 至少 86400 秒含日切与重启，8 三独立故障域唯一授权与接管。均未由上述测试覆盖。
