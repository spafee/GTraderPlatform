# ADR 0043 持续交易应用、跨段核账和只读消费

继承 [ADR 0042](ADR-0042-CONTROLLER.md) 和[当前验收规则](CURRENT.md#全项目性能验收)。全内存交易、异步持久化，限离线模拟。GRO1、GRO2 外发持续退役。第 6–8 项由独立 Linux 任务验收。

## A1–A3 订单生命周期

```sh
app=build/gtrader_continuous_sim
$app --run example-a applications/continuous_sim/scenario.conf applications/continuous_sim/policy.conf
$app --exercise-lifecycle exception-a
$app --inspect example-a example-a.control applications/continuous_sim/scenario.conf
```

使用新目录和独立同级控制面目录。保留 --offline 和原单手场景。参考 [配置](../../applications/continuous_sim/scenario.conf)。

| 配置 | 语义 |
| --- | --- |
| depth | 每条绑定的在途窗口深度，默认 1，不超过每段 rounds |
| order_slots | 业务组工作槽预算，默认绑定数乘深度。槽复用不复用业务身份 |
| slots | 包括保留、预建及退出中的段数上限。交错时至少为 3 |
| budget_mib | 规划容量，默认 1024 MiB。检查活跃段、预建、回放及监控预留。规划字节不等于实际 RSS |
| mixed | 1 表示两手买入，循环演练全成、部分成交撤余后迟到成交、分笔成交、成交后拒撤、重复回报和更价 |
| overlap | 1 表示每两段形成一批。保留前段最后一笔在途，新段第一笔先成交，再处理旧段迟报 |

订单和回报按原段、绑定和订单定位。独立核账从模拟柜台原始事实和固定模拟更正规则重算逐单有效数量、金额、持仓、资金及费用。只对收到全部确认且成交顺序闭合的连续段合并结转。日切后仍保留旧风险。已确认段才进入温冷分层。

拒单、冲销和拒撤竞态会留下未决风险，使用 --exercise-lifecycle 单独演练。覆盖内部成交一手后剩余一手外发，模拟柜台拒绝撤单命令时隔离并保持冻结。没有伪造独立拒撤回报。中止信号在本段收尾生效，不充当紧急撤单。

## A4 全应用测量

```sh
build/gtrader_continuous_sim --application-capacity
build/gtrader_continuous_sim --application-capacity --functional-only
```

第一条由托管 Ubuntu Release 强制验收，其他环境用第二条。保留原八轮测试。独立生产线程按 250 微秒间隔持续发布，覆盖 4 账户、每账户 2 策略、4 合约，每路 4 笔同时在途，50 万工作槽。每段 2 万笔，共 10 段、20 万笔，5 次成交交错，含日切。行情线程不等换段完成。压测保留 11 段，按 24 GiB 配置保守规划上限，实际 RSS 另计。应用自测用 3 段验证边界。Linux 有多个可用 CPU 时在进程继承的允许范围内分开轮询和后台线程，不更改机器隔离策略。按原始段序串行回放，退役及回收与业务并行，记录轮转与退役耗时。封存、备用、回演、监控、结算及分层与交易并行，最终等待确认并核对状态。

以单调时钟在发布前、处理前、提交成功后、模拟柜台接收后采 A/B/C/D，保留所有样本，独立报告 AB、BC、AC、AD。模拟业务时钟只用于确定性事件。全样本 P99 门槛分别为 BC 10、AC 50、AD 100 微秒，接收峰值至少每秒 4000 笔，最后一笔在起算后 51 秒内到达。另报端到端监控丢失。D 之后的回报及最终归档耗时不计入委托时延。

## A5–A8 恢复与消费

- [跨进程核账](CONTINUOUS-RECOVERY.md) 从可信控制面留存的原始证明重建。历史柜台只允许比对，不能提交结算、续授交易权或替代在线退役所需的确认。未决结算仅查询。证据有缺口时保持冻结。
- [管理侧契约](TRADING-MANAGEMENT.md) 使用受限的离线费率及权限版本，启动前验证。只读监控有界异步输出，消费慢、队列满和写失败均不得阻塞接单。遥测不作为结算或风控权威。管理页面及数据库由独立任务维护。

恢复核账成功不授予新开仓权。已有完整首段新授权规则保持有效。此处未执行异机接管、资源硬隔离、全天长稳或真实柜台交易。
