# CQG WebAPI 2.303 期货离线适配

`CqgProtocol` 接在 `ContinuousCounterV1` 下。单个实例绑定一个模拟账户、合约、交易日和连接。出站在内存中编码 `WebAPI_2.ClientMsg` 的 Protobuf 字节，每次操作覆盖 `outgoing`，失败时清空。入站默认使用已合并的完整记录投影。可选的 `CqgServerV1` 从原始 `ServerMsg` 字节读取单帧资金、持仓快照及其完成标记。此版本不实现 WebSocket、凭据处理、登录报文、增量合并、断线补发或实盘交易。

## 业务口径

- `Login` 汇集模拟登录结果、独立授权、账户与合约解析结果、订单快照完成证据和模拟 UTC 时间。校验协议版本、经纪商、用户、资金账户、交易日和价格比例。仅登录成功不能取得发送权。统一网关还要校验合约资料与独立授权，未决状态保留冻结。
- 行情订阅为 `LEVEL_TRADES_BBA_VOLUMES`，退订为 `LEVEL_NONE`。只接收完整最优买卖价和对应手数。`scaled_price × correct_price_scale` 必须落在绑定价格网格上。`cqg.Decimal` 按整数有效数与十进制指数换算，只接受整手。
- 报单限定为支持明确开仓指令、固定最小变动价位的期货，使用 DAY 限价单。模拟时间写入 `when_utc_timestamp`。撤单使用当前生效的 `order_id` 和 `orig_cl_order_id`，以保留前缀 `C-` 生成撤单引用。客户端引用最多 50 字节，保留前导零。
- [原子改单](NATIVE_AMEND_V1.md)使用单条 `ModifyOrder`。请求包含原引用和新引用，按变化写入目标总量和缩放后的限价。用完整委托与同一次 `TransactionStatus` 区分在途、接受和拒绝。只有 `ACK_MODIFY` 才能切换客户引用和当前订单号。无法分辨的更正、未知状态和矛盾数据均不能确认成功。
- WebAPI 2.303 的 `order_2.proto` 在 `OrderStatus` 中定义两个身份。`chain_order_id` 始终指向首单，映射为统一 `system`。`order_id` 每次改单确认后更新，映射为 `native_system`，首版留空表示与 `system` 一致。后续改单及撤单必须使用最新生效的 `order_id` 和客户引用。修改后的普通委托快照还要保留最近一次已确认修改的原客户引用作为版本证据，撤单事件使用撤单请求中的原客户引用。逐笔成交保留成交当时的版本号。
- `OrderStatus` 按累计成交量区分在排与部分成交。只从 `TransactionStatus` 的正常成交事件取逐笔 `Trade`，并核对开仓标记、方向、账户、合约和两种价格表示。查询结果只供核对，不能替代逐笔回报入账。

| 统一查询 | WebAPI 请求 | 入站投影 |
| --- | --- | --- |
| 合约 | `InformationRequest.symbol_resolution_request`，优先期货 | `ContractMetadata` 及关联静态资料，核对合约、市场、品种、币种、价格比例、跳值和开平模式 |
| 资金 | `TradeSubscription` 账户汇总范围 4，请求字段 7、8、15 | `AccountSummaryStatus` 的持仓保证金、购买力、当前余额。通用可用资金留空，缺少保证金时也留空 |
| 持仓 | `TradeSubscription` 持仓范围 2 | `PositionStatus` 下单条 `OpenPosition`。缺少昨仓标记时今仓留空，冻结量留空 |
| 委托 | `TradeSubscription` 订单范围 1 | `OrderStatus` 及其完整 `Order` |
| 成交 | 同一订单范围 1 | `OrderStatus.transaction_statuses[].trades[]`，没有单独的成交订阅范围 |

交易订阅指定单个 CQG 账户。上层离线适配调用者须按连接和订阅编号关联快照，同一帧的其他状态全部处理后，用 `snapshot_end` 核对 `TradeSnapshotCompletion` 的订阅编号和完成范围，再向网关提交末页。订阅成功、收到一行或未收到任何行都不能单独证明完成。资金字段失效、清空、删除和行情增量须在进入完整记录投影前处理。这里未实现在线订阅生命周期管理。

## 可选的单帧快照读取

仅在需要读取回放文件的目标中引入 `cqg_server_v1.hpp` 并链接 `protobuf::libprotobuf`。从下文的描述符文件加载 `FileDescriptorSet`，按依赖顺序逐个调用 `DescriptorPool::BuildFile` 并检查返回值。用该池构造 `CqgServerV1 reader(pool)`，池的生命周期要覆盖读取器。动态解析会分配内存，限离线回放使用。

`reader.decode(protocol, binding, request, source_connection, bytes)` 接收已登录的协议实例、原始绑定、在途请求、独立记录的来源连接号及一条二进制消息。字节由带长度的 `std::string_view` 传入。每帧上限 16 KiB，限以下两种完整组合。

- 资金查询包含一条 `AccountSummaryStatus`，必须显式提供当前余额与购买力。允许缺少持仓保证金。
- 持仓查询包含一条 `PositionStatus` 和一条正常的 `OpenPosition`。使用明细的 `is_short`，以十进制字符串保留有符号明细编号。

两种组合都要求同帧有唯一的 `TradeSnapshotCompletion`。读取器核对连接、订阅编号、完成范围、账户和对应币种或合约，调用 `CqgProtocol::decode` 验证整手和金额后才返回快照。对 `Snapshot::row` 做 `std::visit`，以 `Page{request,false,0}` 和行指针调用网关的 `page`，成功后再用 `Snapshot::end` 调用 `end`。调用者仍须核对网关返回值。

多行、多帧、空快照、无完成标记、清除或失败字段、删除、附带其他消息、未支持字段和解析后长度改变的编码都返回空结果。不能把空结果当作零持仓或查询完成。原始登录、合约、行情、委托和成交帧仍须由外部转换为完整投影。

## 验证

默认测试 `cqg_counter_v1` 走统一网关、策略、风险预留、订单、逐笔去重、撤单、五类查询和重连只读流程，无需安装 Protobuf。可选测试 `CQG_schema` 使用官方描述符解析实际编码的十一条请求，按字段名构造预期消息逐项比较，并核对枚举和字段编号。用例包含同时改价量、按新订单号再次改价以及按生效版本撤单。测试另用官方描述符构造合成的资金、持仓 `ServerMsg`，通过可选读取器验证明细与末页，覆盖错误账户、错误合约、重复字段、截断、未完成和失效数据。该测试只验证离线协议兼容性。

依据 [CQG WebAPI 官方文档](https://partners.cqg.com/api-resources/web-api/documentation) 和 [Demo 协议包](https://partners.cqg.com/webapi/protocol/demo/WebAPI.zip)。验证所用包的 SHA-256 为 `c9bbee4b4b364502803fd1336795fb1bd0fe2df56dcac8b2b81d9f56854190d8`，`WebAPI/webapi_2.proto` 声明 2.303。该下载地址会更新。协议文件、生成产物和厂商依赖均不入库。

将解压目录设为 `CQG_PROTO_ROOT`，将包含 `google/protobuf` 的目录设为 `PROTOBUF_INCLUDE`。安装含 CMake 配置的 Protobuf 工具链后，在仓库根目录运行下列命令。验证环境使用 `protoc` 36.2。

```sh
mkdir -p build-local/cqg
protoc --proto_path="$CQG_PROTO_ROOT" --proto_path="$PROTOBUF_INCLUDE" \
  --include_imports --descriptor_set_out=build-local/cqg/schema.pb \
  "$CQG_PROTO_ROOT/WebAPI/webapi_2.proto" "$CQG_PROTO_ROOT/WebAPI/order_statuses_2.proto"
cmake -S . -B build-local/cqg/integration -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Release -DGTRADER_CQG_DESCRIPTOR="$PWD/build-local/cqg/schema.pb"
cmake --build build-local/cqg/integration --target gtrader_cqg_counter_v1_test gtrader_CQG_schema_test
ctest --test-dir build-local/cqg/integration -R '^(cqg_counter_v1|CQG_schema)$' --output-on-failure
```
