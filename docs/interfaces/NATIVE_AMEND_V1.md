# 单条原生改单的离线验证

本页覆盖 CTP、境外易盛 TAP、IBKR 和 CQG。[FIX 4.4](FIX_44_V1.md) 单独说明。所有数据均为合成值。协议对象只在内存中生成一个修改请求，没有连接、发送或重试逻辑。

## 准入和证据

统一网关需要独立的 `Permit::atomic_amend` 授权。生产接入前须分别确认账户、合约、场所及链路确实支持单次原生修改，验证修改过程中无撤后重报、身份漂移或无法区分的回报。SDK 中存在字段、请求返回成功、登录成功和模拟测试通过都不足以授予此权限。

仅针对仍在排或部分成交的已知原单。只允许修改总手数和限价。总手数包含已成交量，修改后仍须有剩余手数。账户、合约、方向、开平、订单链身份和有效期保持不变。每条请求使用当前已生效版本。网关负责在途互斥、版本核对及风险预留，协议适配负责表达字段并核验原生回报。

| 柜台 | 单个请求 | 接受或拒绝的最小证据 |
| --- | --- | --- |
| CTP | `CThostFtdcInputOrderActionField` 的 `THOST_FTDC_AF_Modify`。绑定前置、会话、原委托引用及系统号。模拟约定 `VolumeChange` 为目标总量减当前总量的有符号差。 | 驱动按本连接请求号确证 `OrderActionRef`，提供同一单的完整委托行。区分 `ModifySubmitted`、`Accepted` 和附独立错误码的 `ModifyRejected`。原报单的 `RequestID` 不能用于推断本次修改。 |
| 境外 TAP | `TapAPIAmendOrder` 携带 `ServerFlag`、`OrderNo`，在 `ReqData` 写入总量、限价及原单属性。 | 驱动通过 `AmendOrder` 输出的会话号精确关联本次请求，提供 `APIORDER_MODIFY` 及同一委托的完整状态。修改中保持在途。明确动作错误需同时有原单继续有效的证据。 |
| IBKR | 原用户和客户号下，以同一个订单编号生成一条 `PlaceOrder`，不消耗新单号。 | 驱动必须独立确证属于该次修改的 `openOrder` 和 `orderStatus`。相同订单号不能区分历史版本。仅处理确定的改单拒绝及仍然在排的原单，见 [IBKR 约束](IBKR_V1.md)。 |
| CQG | [WebAPI 2.303](CQG_V1.md) 的单条 `OrderRequest.modify_order`。沿用生效系统号，填写原客户引用、新客户引用和模拟时间，仅发送变化的价量。 | 核对完整委托、原引用、新引用和同一事务的状态。8 表示修改中，9 表示接受，10 表示拒绝并须有拒绝码。修改中和拒绝时仍使用原客户引用及原订单号，接受时同时切换新引用和新订单号，并保留原链号。 |

CTP、TAP 和 IBKR 中的请求关联由离线驱动显式输入，未实现线上回调关联器。无法唯一对应到请求时应交由网关隔离核账，不能把最新一笔在途请求号填入旧回报。接受回报必须核对总量、限价和逐笔已入账的累计成交。拒绝回报须与原委托一致。未决时保留冻结，不以本地超时推断拒绝。

## 复验

[专项用例](../../tests/native_amend_v1_test.cpp) 默认核验 IBKR 和 CQG。CQG 双字段修改的期望字节用 WebAPI 2.303 官方描述符和 protoc 36.2 独立生成，另测单改价和单改量。构建时同时提供 `GTRADER_CTP_INCLUDE` 及 `GTRADER_TAP_INCLUDE` 可额外核验两个 SDK 的原生请求结构和状态码，并分别经统一网关演练授权、新单接受、改单、在途拒撤、确认和重复确认、按生效版本撤单及保留风险预占。

```sh
cmake -S . -B build-local/native -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Release \
  -DGTRADER_CTP_INCLUDE="$CTP_HEADERS" -DGTRADER_TAP_INCLUDE="$TAP_HEADERS"
cmake --build build-local/native --target gtrader_native_amend_v1_test
ctest --test-dir build-local/native --output-on-failure -R '^native_amend_v1$'
```
