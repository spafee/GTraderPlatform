# CTP SimNow 结算确认与资金查询关联

关联 [#599](https://github.com/spafee/GTraderPlatform/issues/599) 与 [#337](https://github.com/spafee/GTraderPlatform/issues/337)。适用于 UAT 1.0 的离线模拟。SimNow 结算确认查询曾返回经纪商、投资者、确认日期和时间，资金账号与币种同时为空。单独的资金记录有账号与币种。该现象只涉及查询，不能推断首次确认响应也缺字段。

## 默认登录与显式查询

[协议实现](../../applications/execution_projection/include/gtrader/execution_projection/ctp_protocol_v1.hpp)默认要求 `Login::settlement` 的账号、币种完整且与绑定一致。只有显式构造 `Login::simnow` 才能使用下述人民币模拟账户查询流程。该流程保留原始两条记录，不回填确认字段，不发送结算确认。

1. 模拟驱动按预先选定的 SimNow 环境、账户及交易日创建绑定。认证、交易登录和行情登录仍按原规则逐项核对。交易日取柜台交易日，不能从自然日推算。
2. 保持 `Login::settlement` 零初始化。用 `login.simnow.emplace(binding,login.trader,connection,confirmation_id,funds_id)` 绑定本代交易登录、两个不同的正请求号。按 `settlement_query()` 和 `funds_query()` 的原生字段发起模拟查询。此调用只限定经纪商和投资者，不按资金账号、币种或业务类型预筛。
3. 分别以 `settlement(connection,front,session,request,row,info,last)` 和 `funds(...)` 接收全部原生回调。连接代、交易前置号和会话号由请求所属驱动在发起时保留。回调本身不含这三个值，必须按原请求归属传递，不能在重连后改用最新会话。请求号、错误和末包标志取自本次回调。方法返回成功仅表示收下该页。
4. 两个请求均须各有一行且已完成。允许末包带行，或单行后再收空末包。错代、错会话、串请求、错误、多行、零行、空中间页及末包后追加都会令本次证明失效。原始记录可经 `confirmation()`、`account()` 读取。
5. [统一网关](../../applications/execution_projection/include/gtrader/execution_projection/offline_gateway_v1.hpp)以自身的连接代调用协议登录。核对原绑定、交易登录、确认行经纪商与投资者、当天日期及合法时间。仅允许账号和币种同时全零，或两者都完整匹配。资金行沿用协议的期货资金解码，核对交易日、经纪商、账号、币种、金额精度和冻结项。任一冲突都无法通过登录，网关进入冻结状态。

通过仅表示可继续同步，合约核验、独立授权、报价时效、风险预占和原单校验仍按原流程执行。重连后不能用旧代证明。驱动负责核实模拟站点与请求来源，离线值类型本身不能鉴别外部网络端点，也不能从一条人工挑选的记录证明查询完整。

## 单合约期货模拟会话

仅在已单独核实 SimNow 站点、交易身份和行情请求归属时，驱动才可在上述构造参数末尾显式传入 `true`。这会在原生资金查询中明确指定期货，唯一性仅限于此查询范围。两项查询完成后，驱动必须核实行情登录成功、唯一可交易合约和订阅成功，再调用一次 `market(binding,connection,broker,user,instrument,ack)`。经纪商和用户来自原行情登录请求，不能从空响应推定。要求 9999、同名用户和投资者及资金账户、人民币、查询时的完整作用域、合约和参考数据版本一致。

- 仅此绑定允许行情登录的经纪商与用户同时全零，交易日仍需一致。仅登录检查可用期货查询限定解释空业务类型，独立资金解码仍要求业务类型。
- 行情缺少交易所时，还需已订阅且合约匹配。委托回报或查询同时缺少资金账号与币种时，必须匹配当前会话最近一次编码的原单，核对用户、前置、会话、引用、合约、方向、开平、价格与原始数量。改量、跨代或历史委托不适用。
- 不修改原始字段。上述条件不提供交易时段、资金充足、合约无仓或可外发的证明。仓库不包含外部测试站点下单程序。

## 离线验证

[CTP 夹具](../../tests/ctp_protocol_fixture_v1.hpp)经 `OfflineGatewayV1<CtpProtocol>` 核对正常、拒绝及冻结路径。仅使用外部 CTP 数据头和合成结构体。

```sh
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Debug -DGTRADER_MEMORY_SIM_ONLY=ON \
  -DGTRADER_CTP_INCLUDE="$CTP_HEADERS"
cmake --build "$BUILD" --target gtrader_CTP_offline_test gtrader_counter_shared_close_v1_test
ctest --test-dir "$BUILD" -R '^(CTP_offline|counter_shared_close_v1)$' --output-on-failure
```

以上验证不涉及厂商连接、真实请求、下单、撤单或正式结算，不能代替客户端、平台、模拟柜台与管理端的同笔核账。
