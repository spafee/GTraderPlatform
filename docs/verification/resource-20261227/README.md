# 五协议联合负载资源诊断

关联 #485、#398、#482、#396。仅离线模拟。测量使用本地联合文件树 5aee3c1489811598a8c9f80da07478785e575f34。候选分别为 [#534](https://github.com/spafee/GTraderPlatform/pull/534) 的 9f12c59f、[#539](https://github.com/spafee/GTraderPlatform/pull/539) 的 6c5026d3、[#535](https://github.com/spafee/GTraderPlatform/pull/535) 的 a2917c94、[#536](https://github.com/spafee/GTraderPlatform/pull/536) 的 136065b3、[#537](https://github.com/spafee/GTraderPlatform/pull/537) 的 ab3327f5、[#538](https://github.com/spafee/GTraderPlatform/pull/538) 的 3aa46dc4 和 [#540](https://github.com/spafee/GTraderPlatform/pull/540) 的 50bc54df。联合树仅用于本地验证。

macOS arm64 Release 以 CTP、TAP 头启用五协议。负载为 --joint-retention，64 段、163,840 笔，63 段确认，保留 1 段。原生 1,163,961 行回演匹配。原始程序输出见 [run.log](run.log)，采样结果见 [measure.json](measure.json)。

本次子进程峰值 RSS 为 410,058,752 字节。48 次采样观察到文件逻辑大小峰值 2,318,123,960 字节，分配块峰值 2,334,310,400 字节。程序报告 reserved_bytes 578,514,176、archive_budget 11,219,763,200、reader_credit 8,011,420,416 字节。预算口径各异，不能累加推算 RSS。

采样间隔约 250 毫秒，可能漏掉瞬时峰值。仅统计本次新建临时目录的文件，不包括文件系统元数据和其他进程。采样本身可能影响时间，因此本次不用于性能门槛判定。未覆盖全天 RSS、24 GiB 参考配置、真实慢盘及独立故障域。

## 复测

在上述候选组成的隔离工作树中，核对 git rev-parse HEAD^{tree} 与上面的文件树一致。配置 CTP、TAP 头目录后，编译 Release 的 gtrader_counter_routes_load_v1 目标。运行下列命令，将结果写入一个尚不存在的目录。采样期间不要并发运行其他柜台负载。

    python3 docs/verification/resource-20261227/measure.py /tmp/new-counter-measurement -- /path/to/gtrader_counter_routes_load_v1 --joint-retention
