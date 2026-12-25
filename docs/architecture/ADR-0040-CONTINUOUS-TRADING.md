# ADR 0040 连续交易与跨段结算

继承 [ADR 0039](ADR-0039-MEMORY-CONVERGENCE.md)。适用于离线模拟。交易和回报在内存内完成，持久化工作线程只消费已发布事实。禁止用归档、远端确认或结算回执触发逐笔外发。以下编号为本轮工作，原第 8–10 项保留在[当前派工](CURRENT.md)。

## P0 交易与恢复

1. 由 [ContinuousTradingV1](../../applications/execution_projection/include/gtrader/execution_projection/continuous_trading_v1.hpp) 独占一组账户。控制器提供已核准的交易日、范围、任期及生效时间。后台 prepare，控制面 arm，到时由 advance 或行情、提交、撮合入口移交原进程内账户权。不得推算节假日。旧段不再接新单，可按段和订单身份接收迟到回报、更正、撤单和撤回。所有未决共享槽位、额度与保守资金冻结。可用额未知时禁止新增风险。成交和内撮双腿的跨段序号写进同一归档行，交错成交须整批按原顺序核算。
2. successor 按各绑定最大订单和信号数分配下一批订单、预占、计划、意图、分代、会话和来源身份。回报与更正共用最高 epoch。配置、业务绑定及币种保持稳定。插件需新一代独立批准。许可过期不能撤回以延长旧权。容量不足时仍记录有效行情观察，避免下一序号断流。身份耗尽拒绝续签。无许可不得自行扩权。此机制不替代接收端撤权、跨进程租约或独立日历服务。
3. 热层复用活跃槽，温层保留分段原始行，冷层保留归档及下游完整回执。retire 要求最老连续段、业务最终截止、无在途或读者、确认的指定消费者回执、逐行一致、持仓相等、有效标记价格。未决、未知和交错未闭合的前缀不能回收。保留 FIFO 开仓层，等待停止的写线程继续计费。禁止自动删除冷端文件。Limits 限制已接入段数、业务组规划字节与成交序号数组、未平仓层数。独立预建对象、核验临时副本、栈、容器开销和磁盘须另备容量，规划字节不等于进程 RSS。
4. monitor 区分发布、确认、积压和失败。源仍完整时可从工作线程 copy 到独立新文件，失败后 retry。rebuild 仅对保留的前段，校验可信封印、发布高水位、完整内存尾部、预占、持仓、活跃数和成交序列。先撤回未发送预占。错误截止、缺失来源和不一致一律拒绝。该控制操作含冷端重放，不在交易回调执行。进程消失后仅凭残缺磁盘不能重建未离机事实。

## P1 应用、负载和核算

5. [离线应用](../../applications/continuous_sim/main.cpp) 使用独立模拟柜台、原始历史双份拷贝、只追加的逐段文件回执和回读确认。同源副本只验证本机链路。新目录参数后为按序指定的模拟交易日，可重复以测试日内续段。每段一笔固定脚本订单，末尾切到空段。没有实盘入口。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DGTRADER_TEST_OWNER_REPLAY=ON
cmake --build build --parallel 3
build/gtrader_continuous_sim --offline new-run 20241128 20241128 20241129 20241202
ctest --test-dir build -R 'continuous_|memory_depth|rolling_accounts|memory_parallel' --output-on-failure
build/gtrader_memory_depth_v1_test --accounts 1000 --bindings 1000 --inflight 100000 --orders 200000 --rate 10000
build/gtrader_memory_depth_v1_test --accounts 500 --bindings 1000 --inflight 10000 --orders 1000000 --groups 5
build/gtrader_memory_depth_v1_test --accounts 1000 --bindings 1000 --inflight 100000 --orders 5000000 --groups 25 --rate 10000
```

6. 单组 1000 账户、1000 绑定、10 万在途，覆盖乱序完成、重复、撤余、通道撤权、迟到成交和缺号隔离。后两项分别累计 5 组和 25 组，每组 20 万笔。首批目标每秒一万只作观察。分组累计不能证明同一业务组同时承载这些账户或全部订单。保留原 50 万槽、每轮 20 万笔、峰值每秒 4000 笔及 P99 强制门槛。
7. [RollingAccountsV1](../../applications/execution_projection/include/gtrader/execution_projection/rolling_accounts_v1.hpp) 读取经核验的格式 2 投影。按账户、市场、合约 FIFO 净额平仓及反向开仓，按合约乘数、最小变动价位及币种精度精确转换。余额为期初加已实现损益减手续费，权益再加浮盈亏，可用额再扣持仓及冻结保证金和冻结手续费。使用固定每手费率和保证金。盘中未结转成交按毛手数保守计费。缺标价、非整最小货币单位、溢出和更正证据不全时拒绝结转。真实分品种清算及跨币种净额不在模拟范围。

## P2 运维和评估

8. 通过 status、monitor、exposure、position 查询各绑定剩余信号、订单、行、共享槽、拒绝次数、已规划内存、退出中的段数、剩余段数、剩余规划字节和资金。控制面 poll_drains 仅收回已经退出的写线程。脚本应用在段数不足时最多等待 5 秒再停止模拟，交易回调不等待。告警优先级依次为隔离、写失败、容量用尽、超过积压阈值。控制器应预留下一段资源，异常时保留原件、核对来源截止再处理，禁止自动解冻。
9. 见[并行交易评估](PARALLEL-TRADING-EVALUATION.md)。独立账户组可并行，同一共享风险域继续单一所有者，禁止拆分额度重复交易。
