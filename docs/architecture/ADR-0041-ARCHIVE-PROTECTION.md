# ADR 0041 归档积压保护与历史协议隔离

延续 [ADR 0040](ADR-0040-CONTINUOUS-TRADING.md)。适用于全内存交易、异步持久化的离线应用。生产接入和独立故障域验收仍待授权。唯一派工入口为 [#337](https://github.com/spafee/GTraderPlatform/issues/337)。

## 1 容量和积压保护

[连续交易控制器](../../applications/execution_projection/include/gtrader/execution_projection/continuous_trading_v1.hpp) 的监控分为两个入口。monitor 只读，按相同配置续段所需的业务组规划字节和成交序号空间估算下一段容量。即使剩余字节大于零，也可能无法预建。arm 仍校验实际预建对象。规划数不含外部预建副本、恢复任务、磁盘容量和进程其他内存。

控制面在所有者线程的非交易回调周期调用 sample，传入单调递增的纳秒时间、绑定和积压预警行数。一次刷新涵盖全部保留段。同一组段连续两次净积压增加时，按剩余额度乘采样间隔再除以净增行数估算触限时间。低于或等于 lead_ns 提前提示。切段、无增长、首次采样或算术溢出时不提供趋势估计。

- high_rows 为未确认业务行高水位。未配置时取一个完整段的事件容量，恢复水位默认一半。显式配置时要求 resume_rows 小于 high_rows。元数据行不消耗业务额度。
- 采样计入有效主写入连续确认或已逐行核验的独立文件副本中较长的前缀。写入失败的主文件不再抵扣。所有用作依据的文件必须由控制器保持不可变并留存。文件丢失应停用该恢复依据，重新核验，不能靠旧监控值恢复。
- 交易线程只使用内存行数和上次采样额度。到达高水位后限制新增预占、提交和撮合，行情继续按观察事件前进，撤回、撤单、回报、更正保留通道。采样证实降到恢复水位或以下再放行。控制面停采会保守限流。高水位限制新增风险，已在途业务仍可能产生更多行，绝非总行数硬上限。
- 交易线程不等待写线程、文件同步、远端回执或结算。容量预警不授予新交易权限。监控预警和保护状态应一起读取。

## 2 故障窗口与恢复

window 按段报告发布截止、主写入连续确认、经全量回演和原始行比对的副本、认证回程确认四个序号，均含配置行。对应缺口以行计。主写入失败后主缺口按整段计。副本确认与接收端确认互不推导，进度只反映采样时证据，不能证明未来文件仍可用。

- Source::verify 在冷工作线程按独立发布截止开档。核对配置、全量回演、逐行输入和结果，并在结束时重读发布截止。错误范围、同长度不同历史、缺尾、损坏和预算不足均拒绝。恢复共享 BudgetPool，业务配置未给显式内存上限时需提供 replay_bytes，显式上限不可借此扩大。
- Source::transfer 仅在独立认证返回通道收到对应传输的肯定回执后推进接收端序号。发送完成、连接断开和缺失回执均不能据此判断接收成功。回执不代表结算入账或独立物理故障域。
- 进程存活时可按原始内存尾部修复旧段。失去原进程后，inspect_after_loss 复用格式 2 的独立最新截止、文件核验、柜台撤权、订单、资金、持仓及外部事实检查，仅返回不可变投影。截止提供者必须独立于待恢复文件，不能由同一份本地副本自证。迟到事实改变截止后需重新核对。不得用一次检查授权外发或自动补单。
- 没有离机的内部决策若随主机丢失，仍不可据柜台成交推造。保留未决和冻结，等待独立证据。进程终止及回环测试不证明整机接管、RPO 或 RTO。

## 3–4 历史协议边界

[OMS 只读适配器](../../applications/legacy_archive/oms/include/gtrader/legacy_archive/oms_archive_v1.hpp) 承载历史枚举、选择映射、重建与查询。常规 OMS 头文件没有旧路由类型，耐久账本实现私有引入适配器识别旧日志并隔离整本账。旧版本不编码、不写入、不恢复发送权。历史检查调用者显式使用 InspectArchive 和 OmsArchiveV1。旧查询 API 不再由交易头文件导出。EMS 与联合交接拒绝只读账本。

[历史结算入口](../../applications/legacy_archive/src/durable_settlement_inbox_v1.cpp) 只在 settlement_inbox_v1 测试编译。历史归档库继续仅限 archive_frame_v1、crossing_route_owner_v1、settlement_inbox_v1。OMS 读档路径不链接上述库。保留[业务对照](RETIREMENT-MATRIX.md)和旧凭证反例。[依赖检查](../../tests/retired_routing_test.py) 同时检查现行源码、测试和构建例外。

## 复验

使用 [CURRENT](CURRENT.md) 中的双平台及托管 Ubuntu Release 原门槛。新增检查包含停写、迟滞、缺尾、同长度异史、子进程终止后对账、晚到事实和认证回执丢失。独立复现时在已配置全套测试的构建目录执行以下命令。

```sh
python3 -B tests/retired_routing_test.py
ctest --test-dir build -R 'continuous_|memory_business_group|oms_durable|archive_frame|crossing_route_owner|crossing_external_residual|settlement_inbox' --output-on-failure
```
