# 持续模拟与管理端只读契约 v2

本契约面向 [#337](https://github.com/spafee/GTraderPlatform/issues/337) 的持续模拟和 [#473](https://github.com/spafee/GTraderPlatform/pull/473) 管理工作台候选。范围为交易侧离线文件交换。管理端独立运行，Go 导入、用户数据范围校验、订阅、正式发布与复核仍由管理端实现。交易线程不访问管理库、网络或文件。管理服务离线时，交易继续依赖已核准的内存配置、交易授权和账户状态。

## A8 配置与版本

使用不存在的运行目录。最后一个参数可省略，此时启用内置模拟配置。

```sh
build/gtrader_continuous_sim --run ./example-run \
  applications/continuous_sim/scenario.conf applications/continuous_sim/policy.conf
```

[配置样例](../../applications/continuous_sim/policy.conf) 为最多 1024 字节的十进制 `key=value` 文本，每行一个字段。所有字段必填，不接受重复、未知字段、负值、溢出或小数。明确指定的配置无法读取时停止启动。配置在创建交易会话前固定，修改磁盘文件不会更新运行中实例。

| 字段 | 本版含义 |
| --- | --- |
| schema、version、tenant、reference_version | 依次固定为 2、11、1、1。version 必须对应完整回演作用域的 revision。账户簿、币种、日历和合约各自复核 reference_version。管理端草稿行版本不能替代这些值 |
| valid_from、valid_through | 有效交易日闭区间，YYYYMMDD。首日和下一日都必须覆盖，每段接受行情前再按内存核验 |
| allow_buy | 仅支持 1。0 会拒绝整次启动。本场景仅模拟买入限价策略，授权仅限场景里的具体绑定 |
| max_order_lots、max_account_lots | 正整数，逐绑定核验单笔手数和同账户共享额度。任一超限均不接单。运行时额度仍由内存风险模块处理 |
| margin_per_lot、fee_per_lot | 必须和离线资金模型的每手 100、2 美分一致。管理侧不能借此改变计费或授额 |

内置配置允许每笔最多 2 手，账户上限使用场景的共享额度。外部文件可收紧模拟限制。当前仅支持一套已知版本及合成 USD 数据，不支持在线热更新或从管理库自行选择最新草稿。配置不能替代柜台授权。历史目录没有新发送权。

## A7 交易侧监控输出

每次运行在独立目录的 `telemetry/` 生成只读投影。按 [JSON Schema](../../schemas/trading-management-v2.schema.json) 验证每个对象。管理端应把运行目录映射为独立的批次标识，禁止混合不同运行的相同编号。文件为 UTF-8，JSONL 仅读取换行结束的完整行。

| 文件 | 更新与保留 |
| --- | --- |
| bindings.jsonl | 初始化时按账户、策略簿、交易所、合约每条绑定一行。仅本次运行有效 |
| events-0.jsonl、events-1.jsonl | 首先写 0，单页最多 8 MiB，写满按整行轮换覆盖较旧页。读取两页后按 sequence 的整数值排序。旧页可能已被覆盖 |
| status.json | 首次控制采样后更新，后续控制点最多每 100 ms 发布一次，退出时另发最终快照。临时文件完成后原子替换。中断或写失败时可能缺失或停留在旧值 |

公共字段包括 schema、source、version、tenant、partition、generation、day、sequence、kind。source 固定为 offline。day 为所属交易日。迟到回报保持原始 generation、day 和 book。标识、手数、金额和时间戳采用十进制字符串，避免浏览器整数精度损失。管理端先按运行批次和账户范围授权，再查询、聚合和导出。缺失、无权访问或无法关联的事实不得用零补齐。

| kind | 业务含义和关联方式 |
| --- | --- |
| binding | account、book、venue、instrument 定位模拟账户、策略簿、交易所和合约。与管理端合约代码的映射需另行确认。tick、lot_size、multiplier 的值为 coefficient × 10 的负 scale 次方。提供配置来源、有效期、方向、策略阈值、单笔数量、共享额度、保证金与费率 |
| funds | 当前账户的 exposure 快照。held_lots 和 filled_lots 为手数，commission、used_margin、frozen_margin、frozen_fees、available 以美分表示。缺失时 exposure 为 null |
| position | 账户按 venue、instrument 汇总的有符号净手数 net_lots，缺失为 null。资金与持仓在段边界和最终核账后采样，均为时点值，禁止跨行累加 |
| submit、accepted、cancel_request、cancelled、rejected | 以作用域、账户、order 和 revision 关联。submit 表示模拟柜台已接收命令。accepted 是独立回报。撤单请求和确认通过 cancel_request 关联。撤余后仍可能有迟到成交，未决冻结不得由管理端解除 |
| fill | 以 tenant、venue、venue_session、execution 定位原始成交。价格 price_ticks 和限价 limit_ticks 都以最小变动价位为单位。lots 为本次成交手数，order_lots 为原始委托手数 |
| correction | 同一成交的独立来源通过 producer、epoch、source_sequence 和 correction 标识，按 prior、revision 核对修订链。replace 给出替换手数与价格，reverse 指向原成交。目标缺失或分叉时保持未知 |
| refusal | 本地拒绝原因按 quote、submit、dispatch、report、pressure、cancel 分类。独立柜台拒单回报记入 rejected |
| runtime | 运行汇总与最近控制采样。running、closed 和 aborted 仅描述观测进程生命周期 |

sequence 是本地观测顺序，覆盖绑定、事件和运行快照。快照会替换，事件会轮转，不能据此认定保留了完整历史。回报 source_sequence 属于对应柜台或更正源，本地命令取 0。重放确认不重复发布。投影不包含风险令牌或发送权。

### 指标口径和降级

- orders 是柜台已接收的订单数，reports 是首次应用的回报数。另列 fills、cancel_requests、corrections、venue_rejects 和各类 refusals。orders_per_second 为从观测启动到采样的平均接收速率，包含控制开销。
- A 为合成行情发布前，B 为交易处理前，C 为提交成功，D 为模拟柜台接收完成。记录同一单调时钟的纳秒值。timed 为成功投递且时间有序的订单数。invalid_times 单列无效时序。a_b_ns、b_c_ns、a_c_ns、a_d_ns 对最近 window 笔有效样本计算最近秩 p50、p99、p999 及最大值，最多 4096 笔，无样本为 null。全样本性能验收遵循[项目规则](CURRENT.md#全项目性能验收)。
- monitor 包含在用和空闲槽、保留段、计划和剩余字节、已发布和主写已确认行、主写积压、待处理业务行、高低水位、失败写入与保护状态。peak 系列为采样峰值，计划字节不代表进程 RSS。主写确认不代表异机或业务确认。切换、失败和警告按监督器口径列出。
- 交易线程只向预分配 16384 槽单生产者单消费者队列尝试写一次，后台执行格式化、轮转和分位数计算。预留 12 MiB 工作预算。饱和直接累计 dropped，已接收订单不等待观测端。最终快照在停止发布后单独输出，队列满也能汇报累计损失。输出失败或丢失使控制台 telemetry_complete 为 0。该值为 1 也只表示已输出此次观测，旧事件仍可能已轮转。
- 读取端发现丢失、进度停滞、版本未知、未完成末行或引用缺失时标记不可用，不能推断结算结果、反向发单、盲重试或恢复授权。核账仍按[共享截止与结算回执](MEMORY-SETTLEMENT-CONSUMER.md)另行验证。

离线回归可执行 `ctest --test-dir build -R '^telemetry_v2$' --output-on-failure`。覆盖配置拒绝、版本与跨日、资金缺失、跨段旧回报、更正、拒绝分类、分位数、交易线程分配探针、输出目录冲突及队列饱和。该测试不覆盖管理端接入、全天长稳或异机接管。
