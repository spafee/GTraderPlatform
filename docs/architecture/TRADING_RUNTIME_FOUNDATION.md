# 公共 C++ Trading Runtime 基础架构

> 开发、评审与验收先看[当前架构与派工](CURRENT.md)及[交接总单 #337](https://github.com/spafee/GTraderPlatform/issues/337)。旧实现与旧指标仅供追溯。

> 全内存交易为唯一目标。订单和回报统一异步持久化，GRO1、GRO2 外发与滚动吞吐专项已退役。见 [ADR 0034](ADR-0034-MEMORY-ONLY-EXECUTION.md) 和 [0035](ADR-0035-RETIRE-GRO1.md)。

Runtime 提供进程内、可复用的运行机制。业务应用定义事件含义、状态转移和持久化确认规则。依赖从业务应用指向 Runtime，Runtime 的公开接口只引用 Runtime 类型和 C++ 标准库。

## 组件与契约

| 组件 | 职责 | 验收 |
| --- | --- | --- |
| EventEnvelopeV1 | 事件身份、租户、分区、来源、顺序和因果关联 | 校验作用域、顺序、重复与缺口 |
| BoundedSpscQueueV1 | 单生产者和单消费者之间的有界传递 | 满队列背压、保留/提交/撤销、线程归属 |
| InMemoryPartitionExecutorV1 | 分区状态的单写者执行和顺序校验 | 预备、重试、提交和故障锁存 |
| InMemoryPartitionEventLoopV1 | 每个 tick 有界轮询完成端口并推进分区命令 | 命令与完成公平推进、背压、排空和回调故障传播 |
| HotPathIoScopeV1 | 标记 owner 回调的 I/O 约束 | Linux 线程级存储调用检测，覆盖阴性与阳性对照 |
| SingleProducerAdmissionV1 | 原子关闭接收并确认已进入的提交退出 | 关闭前后确定性交错，Ingress 与 EMS 按各自现有契约接入 |
| Journal File I/O V1 | 明确 POSIX 描述符上的完整读取和写入 | 短传输、EOF、偏移越界和故障注入，Ingress 与 OMS 共用 |
| Journal Replay V1 | 读取带长度、版本和 CRC32 提交尾部的 WAL 帧 | 区分完整帧、未完成尾部、版本不支持、损坏和 I/O 错误，Ingress 恢复、只读扫描与 OMS 共用 |

## Common Strategy 插件的经济证明边界

Common ABI 插件通过 Runtime 的隔离 helper 执行；GPA2 选择链和部署文件身份由 operator-owned 路径约束。Runtime 返回精确的评估 witness，但 witness 只描述插件选择与执行，不能单独授权业务效果。

Strategy 将被接受的 QD1 决策与对应的 GQP2 插件结果写入独立耐久日志。已接受的 QD1 若崩溃前未形成 GQP2 结果，恢复后保持未决，不能补跑插件并假装原结果存在。Rollback 使用 GQF2 固定已验证的 GQP2 历史前缀，避免回滚后改写历史。

GRO2 V6 在 Ready、Claim 和 Settlement 边界重新验证相同的 QD1/GQP2 证明、GPA2 选择链、部署文件身份及适用的 GQF2 前缀。业务存储 owner 才能授予 GRC2 经济路由资格；运行时插件 witness 或 GQP2 receipt 均不等于 Gateway 发送、venue acknowledgement 或耐久业务确认。历史 GQP1 与 GRO2 V3–V5 格式保持独立。

该路径仅验证离线模拟场景，不代表真实交易部署、跨主机身份保证或生产级高可用。独立物理主机验证仍需单独证据。

## 停机和恢复边界

1. 管理线程关闭接收。准入原语用一次强 CAS 确定提交是否进入。
2. 已进入的生产者可以完成当前提交。关闭线程用一次 acquire 读取判断提交是否已退出。
3. 事件循环绑定 owner 后进入 Running。owner 调用 `request_stop()` 关闭分区准入并进入 Quiescing。确认在途提交退出后进入 Draining。停止阶段每次 tick 继续推进命令和完成事件。
4. 命令已排空、各完成端口均为空且各自确认无后续完成时，循环进入 Stopped。仅凭一次空轮询不足以确认排空。Strategy 在最后一条结果被调用方取走后确认端口排空。
5. 命令或完成端口发生致命错误时，循环锁存 Faulted 并关闭分区准入。业务适配器按持久证据记录未决结果，管理路径处理阻塞等待和线程 join。
6. 业务端在重启时按其 Journal 契约恢复权威水位和未决状态。Runtime 的队列提交结果只证明进程内接收。

准入原语允许一个在途提交，并要求调用方保持组件和租约的有效期。关闭不可逆。退出屏障只覆盖生产者提交区，不表示队列已排空、worker 已退出或外部业务已完成。

执行投影的离线适配器通过两个信号确认排空。owner 完成已接收的命令和路由后发布回报生产结束。Ingress 消费剩余回报，处理持久化结果，发布最后一条已解析事件后关闭投影桥。owner 继续处理桥上的事件，直到两条队列均为空且没有等待重试的投影。路由故障通过回报生产状态传递。Ingress 存在未决工作时可关闭投影桥并报告故障，owner 应用已发布事件后进入 Faulted。管理路径负责关闭和回收借用的 worker。

基础架构验收使用现有 Runtime 单测、至少两个业务适配器的接入测试、确定性的停机/故障回归，以及 Linux 和 macOS 的 Debug 和 Release 构建。公共回放组件验证帧的物理结构。业务日志负责文件身份、版本和载荷规则、尾部修复及状态发布，OMS、Risk 和 Ingress 分别拥有各自的业务权威。
