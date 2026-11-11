# 统一领域数据模型（草案）

状态：讨论稿，不代表已实现的 C++ 类型或编码格式。

## 共同原则

- 统一业务语义，而不是强迫所有资产共用同一套产品字段。
- 分别定义：交易意图 Intent、命令 Command、不可变事件 Event、权威业务状态 Aggregate、查询投影 Projection 和外部协议消息。
- 明确租户、业务簿、账户、策略、产品、场所、币种、交易日历及标识的**作用域**。
- 内存高性能 C++ 结构和跨模块持久化/网络 Schema 分离；采用显式版本、兼容性测试、迁移策略。
- 金额和价格不能无约束地使用二进制浮点计账；需定义定点/十进制、tick size、币种、舍入与单位。所有时间戳明确时钟及单位，市场交易日与 UTC 时间分离。

## 建议核心实体

| 领域 | 实体 | 初始关联 |
|---|---|---|
| 组织 | Tenant, Account, Portfolio, Book | 订单归属于指定身份与业务簿 |
| 主数据 | Instrument, Venue, Currency, Calendar | Instrument 定义产品类型与交易规则 |
| 交易决策 | Strategy, TradeIntent | Intent 引用策略/账户/产品 |
| 订单 | Order, ParentChildRelation, OrderRevision | 订单状态与版本由 OMS 维护 |
| 执行 | ExecutionPlan, RouteDecision, VenueSession | EMS 计划与 Gateway 会话分别所有 |
| 成交 | ExecutionFact, CorrectionLink | Ledger 保存不可变版本链 |
| 风险 | RiskLimit, Reservation, Exposure | 保证额度预占生命周期可恢复 |
| 持仓 | PositionProjection, CashProjection | 只作为交易侧实时投影 |
| 清算集成 | SettlementEvent, DeliveryOffset | 发布可追溯成交事实及修正 |
| 基础 | EventEnvelope, CorrelationId, CausationId, PartitionId | 支撑追踪、回演、幂等、分区 |

## 事件信封建议字段

- schema_name, schema_version
- event_id, event_type, producer, partition_key, sequence
- tenant_id, account_id, business_domain
- correlation_id, causation_id, idempotency_key
- observed_at_utc, occurred_at_utc, trading_day, calendar_id
- payload, payload_version

以上为逻辑字段集合；并非每种事件都必须包含全部字段。事件排序和分区序号的作用域必须在契约中定义。

## 先行场景

逐步为以下事件制定 Schema 与契约：OrderSubmitRequested、OrderAccepted、RiskReserved、RoutePlanned、VenueOrderSent、VenueAckReceived、TradeReported、TradeCorrected、TradeCanceled、OrderCancelRequested、OrderCanceled、SettlementEventPublished。

Schema 未定稿前不要将此表直接转换为稳定 ABI 或持久化二进制布局。
