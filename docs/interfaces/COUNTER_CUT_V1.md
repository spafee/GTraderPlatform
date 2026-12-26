# 统一柜台同截止只读核账

[CounterCutV1](../../applications/execution_projection/include/gtrader/execution_projection/counter_cut_v1.hpp) 对应 [#486](https://github.com/spafee/GTraderPlatform/issues/486)。它在冷路径将原始柜台记录、内核入账观察值与独立查询逐行核对。返回值仅供诊断。没有提交、补单、撤单、解冻、更新持仓或颁发权限的接口。

## 输入约定

`CounterCutV1::compare(anchor, owner_file, answers)` 要求调用者从受信控制面取得独立截止和完整查询证明。文件自身、当前最后一行、监控输出及分页末尾都不能单独证明截止。调用者负责认证来源和固定读取期间的内容。

| 输入 | 核验内容 |
|---|---|
| `Anchor.binding` | 固定账户、市场、合约、交易日、会话、来源流、行情流、币种、参考数据和柜台身份 |
| `Window.owner`、`segment`、`route`、`term` | 对应记录流的租户、分区、代和版本，以及业务段、绑定下标和独立接收方代次 |
| `Window.connection`、`query_connection` | 原委托及推送归原连接。只读查询归指定查询连接。若 CTP 查询可返回旧会话，还须核对原 FrontID 和 SessionID |
| `Window.through`、`published`、`snapshot` | 依次是柜台记录条数、业务段已发布行数、柜台独立快照标识。三者各自核对。缺少任一项保持未知 |
| `Anchor.seal`、`max_records` | 外部固定的 GOA1 封存凭证及本次读取行数上限。拒绝缺尾、实验记录、丢失标记、过量以及版本或文件不符 |
| `Anchor.requests`、`Answer` | 固定按委托、成交、持仓、资金传入四个请求号和四组结果。各组须提供原绑定、共同截止、完整枚举证明、预期行数、成功末页和实际行。查询页须使用独立接收端解码的数据并保持有效直到返回 |

每次针对一个账户的一个绑定和业务段。发现同一账户另有其他绑定或业务段时返回 `account.shared`，不能将局部查询当成共享资金的整体凭证。跨路和跨段的内核记录对照见 [CounterAuditV1](../../applications/execution_projection/include/gtrader/execution_projection/counter_audit_v1.hpp)。

## 差异和未知

- 使用 [CounterReplayV1](../../applications/execution_projection/include/gtrader/execution_projection/counter_replay_v1.hpp) 校验每次业务转移及观察值。按客户引用、柜台单号和服务端标识定位委托，按独立成交号核对方向、开平、数量及价格。查询采用更正后的有效明细，保留原始成交和更正的独立记录。原始推送可重复，要求同号成交的方向、开平、价量、委托和服务端标识一致，且原始通知与入账逐笔匹配。出现孤立推送、身份隔离或提交结果未决时保持未知。
- `original` 统计所选绑定的原始非查询记录。其中 `notices` 是解码通知数，`booked` 是已入账的柜台回报数。`query_evidence` 统计归档中的只读查询记录，含末页。`independent_rows` 统计本次独立核对的行数。只有查询端出现的委托或成交保留在 `query_only`，不赋予原始顺序，不追加经济效果。
- `first.ordinal` 和 `first.field` 沿用 Runtime 首差格式。另给出窗口、作用域、查询类别、请求号、从 1 开始的查询行号、订单号，以及可比较字段的两侧值。没有对应原始记录时序号为 0。完整证据出现矛盾返回 `Conflict`，证据缺失、未决、截止或会话不符返回 `Unknown`。
- 资金使用绑定币种最小单位，逐项核对有值的余额、已用保证金、冻结保证金、冻结手续费、手续费与可用。可用缺失时保持未知，权益和购买力不能代替可用。未提供的其他金额继续保留空值。未明确口径的非零现金冻结、总冻结和原生持仓冻结返回未知。持仓按多空分列，支持有今仓字段时逐向核对，空持仓查询不推断为零。
- `Matched` 只表示本次可比字段一致。断线后可以根据原始会话截止和指定新只读连接核对。若记录包含查询页，还要核对指定连接、请求、顺序、完整性以及每行已记录字段。断线重登和成功核对都不能恢复旧发送权。

## 离线验证

```sh
cmake -S . -B build-cut -DCMAKE_BUILD_TYPE=Release
cmake --build build-cut --target gtrader_counter_cut_v1_test --parallel 1
ctest --test-dir build-cut -R '^counter_cut_v1$' --no-tests=error --output-on-failure
```

[测试](../../tests/counter_cut_v1_test.cpp) 使用 IBKR 离线适配器。一笔四手委托分成一手与三手两次成交。独立模拟查询会话在没有发送权时读取四类结果。覆盖第二条成交数量错误、更价前后的首差、重复行、旧凭证、缺尾、归属冲突、可用缺失、断线重登只读和查询行冲突。另将错误账户的成交推送给真实离线适配器，验证触发身份隔离后即使查询结果完全相符仍无法通过核账。

[联合测试](../../tests/counter_routes_v1_test.cpp)按同一交易段中的每个独立账户分别提供两条委托、三条有效成交、一条持仓和一条资金记录。答案由测试脚本按已知条款和费率独立构造，不读取桥接输出或归档来推导。IBKR 使用数值化的柜台单号，CTP 另核前置和会话，TAP 以服务器和柜台单号关联无客户引用的逐笔。将更正后的一笔成交价还原为旧价时，即使资金汇总相同也必须定位至第二笔成交。换用其他路由的截止返回未知。这里验证的是规范化查询结果，五种协议的原生查询分页和同一账户多路汇总仍需单列验证。

结算测试另用独立脚本固定模拟接收方的原始委托和逐笔事实。首次模拟提交在子进程执行。模拟外部接收方将完整回执键和载荷写入独立文件，返回结果未知。子进程随即退出，不执行确认、重试或正常清理。父进程检查退出状态，使用 `FencedCounterV1::inspect_archive` 和 `MemorySettlementDeliveryV1::prepare_lookup` 只读重开。四次查询依次验证无回执、旧序号、旧行情截止和正确回执。外部文件只有一份完整提交，恢复端新增提交为零。这项测试覆盖进程退出，断电持久性和异机接管另验。
