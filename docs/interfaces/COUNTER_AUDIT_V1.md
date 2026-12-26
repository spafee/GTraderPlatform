# 统一柜台离线记录、回演与核账

关联 [#486](https://github.com/spafee/GTraderPlatform/issues/486)。[多路控制器](COUNTER_ROUTES_V1.md)与单路桥接都允许在冷启动时传入共享的 [CounterJournalV1](../../applications/execution_projection/include/gtrader/execution_projection/counter_journal_v1.hpp)。每个交易所有者维护一个有界队列和一个异步归档线程。启用前由控制面固定输入清单、初始仓位、收费参数和预算，使用新的归档路径。未传入记录器时只保留原有业务归档，无法依赖它还原客户引用、柜台订单号及外部成交号。

## 两份记录的职责

| 来源 | 保存和核对的内容 |
|---|---|
| 柜台记录 | 一个所有者的处理顺序、逻辑时间、段和当前交易日、原始作用域、路由和连接、订单、回报事件、原始标识、开平、成交价格与数量、更正的原事件和版本、风险及资金观察值 |
| 每段业务归档 | 独立保留交易核心的行情、决策、预占、报撤命令、回报及更正。柜台记录用 published 指向同段已发布行号，包含配置行。已发布数量不能代替持久化进度 |
| 独立只读查询 | 对同一受信截止、原会话和指定查询连接，按柜台原始编号核对委托和成交，另核持仓和资金。见[单绑定与多绑定账户同截止核账](COUNTER_CUT_V1.md) |
| 接收与结算 | 由接收端独立留存的顺序事实、终结依据及结算回执。丢回执时用原提交身份执行 prepare_lookup 和 resolve。无回执不补交 |

这里的原始通知是通过指定协议解码的业务字段，保留最长 80 字节的编号、前导零和空格、柜台服务器标识、CTP 前置和会话号、原始状态。未保存网络包、二进制内存布局、未解码报文、密码或发送许可。完整字段见 [CounterEventV1](../../applications/execution_projection/include/gtrader/execution_projection/counter_evidence_v1.hpp)。OrderNotice 和 TradeNotice 在去重、暂存及入账前记录。经济状态只由实际核准事件改变。查询观察、重复通知、拒撤错误和会话中断均不能填补历史或再计成交。

## 记录和恢复过程

1. 使用当前 Runtime 的 OwnerRecorderV1 和 archive_owner_v1。柜台域 CJV1、schema 1，每行载荷 107 个 64 位字。内存队列按逻辑对象大小配置，GOA1 的封装和校验另计。交易线程只向预分配内存发布，写线程独立编码、提交和核实。业务所有者收到记录失败后限制新增风险，在途回报和原单有权撤单继续。归档停止、等待和读取诊断均在冷路径进行。
2. 控制面在文件之外独立固定每份档案的发布截止、封存凭据、绑定、账户授权与配置。finish 后检查 first_loss、confirmed_through、uncertain 和 missing。未确认的写入不能推断为确定缺失，已知缺口也不得从事后持仓推算。未封存归档不能直接打开为全量历史。
3. [CounterReplayV1](../../applications/execution_projection/include/gtrader/execution_projection/counter_replay_v1.hpp)通过 Runtime 冷回演，按处理顺序重新计算每户持有量、净成交、保证金、手续费、多空今昨仓和冻结。每次校正保留原经济值，按目标成交更新有效值。同刻回报按原处理次序。暂停、单步、倍速和快照续演都复用业务时钟。通用快照保留进程内已核前缀。新进程可使用 [CounterCheckpointV1](../../applications/execution_projection/include/gtrader/execution_projection/counter_checkpoint_v1.hpp) 从外部核准的检查点续演，只执行后续状态转移。可在生成检查点时单独提取后缀文件，将其身份、长度和校验值写入检查点。此时恢复端需要原始封存凭据、检查点凭据和两个文件，无需读取历史前缀。未提取时仍需核实整份封存输入。全量审计继续保留原件。没有反序列化可执行对象或恢复历史发送权的入口。
4. [CounterAuditV1](../../applications/execution_projection/include/gtrader/execution_projection/counter_audit_v1.hpp)把柜台处理序号与各段业务行逐笔关联。调用方指定柜台行数上限、每段非零回演内存预算、合计预算和外部截止。对照订单归属和状态、每步订单累计手数与成交额、账户持有量、净仓及每一条结算原始和有效价量。计价采用已核准的模拟每手费率和保证金，成交额单位为价格刻度乘以手数。缺少通知、通知冲突或隔离须保留未决。返回首差字段、柜台记录序号、业务段与行号、交易日、账户、市场、合约和原始编号。
5. 查询重建与历史回演分列。独立账户快照仍需控制面认证。跨路和跨段业务记录匹配不能替代独立账户级快照。[只读恢复](../architecture/CONTINUOUS-RECOVERY.md)仍不具备接管、重发或解除资金冻结的能力。

## 可重演场景

- counter_journal_v1 覆盖异步慢写、队列写满、短写、磁盘写满、缺尾、错序、时钟回退及完整编号。
- counter_replay_v1 覆盖同刻成交及撤单的两种顺序、冲销、更正、日切、首差定位、旧快照和追平中再次中断。
- [原子改单](COUNTER_AMEND_V1.md)的请求和通知分别记录。多绑定按账户核对全部策略和历史段，在途改单保留未决。
- counter_cut_v1 对照 IBKR 独立查询与原回报，按原结算回执查询，检查重启后新增提交数为零。
- counter_rotation_v1 覆盖同户多合约共享额度、跨日交错迟报、隔离错投和记录器写满后的在途处理。
- counter_routes_v1 和可选的 five_counters_v1 使用同一组多路样本分别核对原始通知、交易核心和结算明细。counter_shared_close_v1 单独核对 CTP 平今、平昨和冲突原始编号。

这些检查使用合成行情、离线协议对象及本地归档。五柜台网络、真实清算与账户资格、跨机独立性、24 小时长稳及生产计费须单独验收。
