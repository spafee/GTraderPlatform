# 模块接口与事件契约约定（草案）

任何跨模块交互必须说明：**调用方、接收方、命令或事件、字段 Schema、版本、权威状态更新者、成功确认级别、幂等/排序/重试/超时/背压/异常语义**。

## 接口分类

1. 进程内 C++ API：性能优先，可使用句柄、不可变视图及预分配缓冲区；不等同稳定插件 ABI。
2. 插件 ABI：版本化 C ABI 或受控静态链接；需说明生命周期、资源边界与隔离模型。
3. 进程间及跨机消息：独立稳定的 Schema、序列化及确认语义。
4. 对外协议：FIX、交易所原生协议、Broker/OTC API 的显式映射及差异处理。

## 命令/事件区别

- Command 是有权请求状态改变的意图，必须验证权限、幂等及状态前提。
- Event 是已经发生的业务事实，不因下游消费而改变原始内容。
- Query/Projection 不是权威写入源，允许按契约约定的延迟和一致性进行查询。

## 柜台查询和恢复

柜台查询值、可重建投影、独立保存的依据和可舍弃的缓存分别处理。见[恢复字段清单](COUNTER_RECOVERY_FIELDS_V1.csv)及[逐单校验和适用边界](../architecture/ADR-0028-COUNTER-QUERY-AND-RECOVERY-FIELDS.md)。委托累计成交只用于核对，不能与逐笔成交相加。账户摘要不能单独授权恢复。

## 提交确认级别（不可混淆）

TransportAccepted → DurableCommitted → BusinessApplied → VenueAcknowledged → VenueFilled

前者成功不证明后者发生。交易所发送状态未知时，不可未经外部核对就重发订单。

Execution Ingress 的本地 Journal 在完整版本化 WAL 帧写入并 `fsync` 后才返回 `DurableCommitted`；随后将事实应用到进程内 Ledger 才达到 `BusinessApplied`。具体 V1 范围及恢复边界见 `EXECUTION_INGRESS_JOURNAL_V1.md`。单机 fsync 不代表跨节点复制或生产级 RPO。

## 兼容性

- 修改字段名称、单位、枚举或事件含义需要记录 ADR 并明确读写兼容性。
- 关键 Schema 附带样本、黄金测试数据、版本升级和回滚方案。
- 每个事件须明确时钟与顺序作用域，避免把 FIX 会话序号错误当作订单领域序号。
