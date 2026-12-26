# CTP 与境外易盛 TAP 离线订单适配

对应 #337、#397、#398、#396。基线 e53814e3。适配器只构造厂商数据结构、读取合成回报，不持有 API 实例、连接或发送权。测试入口为 `tests/counter_sdk_v1_test.cpp`。默认连续应用仍使用原模拟柜台。

## 接入约定

1. 按单日、单账户、单合约、单会话为每笔订单预置一个对象。调用方独占对象，提供已核实的内外部账户、合约、最小变动价位和不复用的客户引用。仅支持正价格、投机、当日限价开仓。平台计划没有开平字段，禁止把平仓意图传入。境外示例使用显式开仓标志，实际账户是否接受须另验。
2. 仅将 ContinuousTradingV1 返回 Submitted 或 CancelRequested 的原始事实传入 submit 或 cancel。回报由同一所有者串行处理，Stamp 由上游分配，来源序号从 2 开始，事件号在模拟场所会话内唯一。只在 Emit 时消耗编号并将事实提交原 Handle 和 Scope 的 report。未成功入账、断线或失权须调用 freeze，保留原始证据和风险冻结，停止该对象后续处理。调用方负责暂停关联入口。禁止重建对象重发。
3. Pending 等待后续通知，Duplicate 不重复入账。每单最多 32 条独立成交。逐笔编号按原字节比较，保留空格及前导零。测试内以事件号作为内部成交号，不提供跨进程恢复映射。缺少受理、累计与逐笔不一致、超量、身份冲突、未知状态或容量耗尽均冻结。此版本要求按序回放，撤单确认后新增迟到成交须另行查证，禁止直接释放余量。

| 项目 | CTP | 境外易盛 TAP |
|---|---|---|
| 订单关联 | BrokerID、InvestorID、交易日、FrontID、SessionID、OrderRef | AccountNo、ExchangeNo、CommodityNo、ContractNo、RefString，调用方隔离交易日与会话 |
| 撤单定位 | 原会话和引用、ExchangeID、OrderSysID | ServerFlag、OrderNo |
| 逐笔成交 | OrderSysID、TradeID | ServerFlag、OrderNo、MatchNo，删除及 T+1 成交冻结 |

## 复验

本次参考 CTP 6.7.10 20250422 Linux64 数据头和 [vnpy_tap 所附外盘头文件](https://github.com/vnpy/vnpy_tap/tree/c05ccfeedcc293befe85ffaafdf39d9e499650a7/vnpy_tap/api/include/tap)。分别指定包含 ThostFtdcUserApiStruct.h 与 iTapTradeAPIDataType.h 的目录。无需链接厂商库。省略任一目录则跳过相应厂商用例，默认保留 offline_order_v1。

```sh
cmake -S . -B ../counter-build -DCMAKE_BUILD_TYPE=Release \
  -DGTRADER_CTP_INCLUDE="$CTP_HEADERS" -DGTRADER_TAP_INCLUDE="$TAP_HEADERS"
cmake --build ../counter-build -j4 --target gtrader_offline_order_v1_test \
  gtrader_CTP_offline_test gtrader_TAP_offline_test \
  gtrader_continuous_trading_v1_test gtrader_memory_business_group_v1_test
ctest --test-dir ../counter-build --output-on-failure \
  -R '^(offline_order_v1|CTP_offline|TAP_offline|continuous_trading_v1|memory_business_group_v1)$'
```

后续按 CTP、境外 TAP 的顺序补充离线会话与回调路由、多单关联、平仓语义及[四类查询核账](../architecture/COUNTER-RECOVERY-ADAPTER.md)。本次未验证认证、行情、真实柜台字段回传、查询完整性或异机授权。
