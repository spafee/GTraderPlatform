# 五协议联合负载资源采样

关联 #485、#398、#482、#396。使用 [#555 候选](https://github.com/spafee/GTraderPlatform/commit/ae6cf8e124f19f2666bc504e35779034ee3eef06) `ae6cf8e1`，文件树 `ff97e8be1f7c00b921fdd6b971be8c11006016ab`。macOS arm64 Release，启用项目固定版本的 CTP、TAP 数据头。测试程序 SHA-256 为 `5cc49bc69b9c372be3c56c89bba017e4326e4e00236dbc0cc1d27d14e305c792`。

`--joint-retention` 完成 64 段、163,840 笔，确认 63 段，保留 1 段。完整回演和续单对照匹配。39 次约 250 毫秒间隔采样，子进程峰值 RSS 447,578,112 字节，临时文件逻辑大小观察峰值 2,312,578,482 字节，分配块观察峰值 2,324,320,256 字节。详细数据见 [measure.json](measure.json) 和 [run.log](run.log)。

采样只统计本次新建的柜台临时目录。瞬时文件峰值可能被遗漏，不含文件系统元数据。预算与实测 RSS 不相加。采样期间另有 Debug 编译，不能据此评价时延或吞吐。未覆盖全天运行、24 GiB 参考配置、真实慢盘或独立故障域。

## 复测

在对应提交配置 Release，启用项目固定版本的 CTP、TAP 头，构建 `gtrader_counter_routes_load_v1`。输出目录必须不存在，采样期间不要并发运行其他柜台负载。

    python3 -B tools/measure_counter_resources.py /tmp/new-counter-measurement -- /path/to/gtrader_counter_routes_load_v1 --joint-retention
