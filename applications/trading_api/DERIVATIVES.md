# 期权、组合与专项指令离线联调

在原交易接口选择 `sim://offline`，订阅私有流并用模拟账号登录。所有身份沿用经纪商 9999、投资者及资金账号 10、币种 CNY、交易所 SIM、投资单元 UNIT1。每个 API 实例在内存里保存自己的申请和查询记录，同一实例重新登录不会清空记录。销毁实例后不恢复。仅支持模拟联调，无法获得真实行权、履约、套保或报撤单权限。

## 请求与回报

下表按 CTP 的方法后缀列出。发起方法加 `Req`，应答加 `OnRsp`，推送加 `OnRtn`。每个入队请求都带回原请求号。申请和撤销先收到一次应答，成功后在私有流推送新快照。查询每行返回一次，应答末行的 bIsLast 为真。查询无匹配时返回空指针和成功末包，错误时返回非零 ErrorID。推送参数可以复制，修改它不会改变账簿。

| 申请 | 撤销 | 查询 | 推送 | 模拟结果 |
| --- | --- | --- | --- | --- |
| ExecOrderInsert | ExecOrderAction | QryExecOrder | ExecOrder | NoExec，撤销后 Canceled |
| ForQuoteInsert | 无 | QryForQuote | ForQuoteRsp | Accepted，询价标识可用于报价 |
| QuoteInsert | QuoteAction | QryQuote | Quote | NoTradeQueueing，撤销后 Canceled |
| OptionSelfCloseInsert | OptionSelfCloseAction | QryOptionSelfClose | OptionSelfClose | NoExec，撤销后 Canceled |
| CombActionInsert | 以 UnComb 申请拆分 | QryCombAction | CombAction | Accepted，按方向累计净组合量 |
| OffsetSetting | CancelOffsetSetting | QryOffsetSetting | OffsetSetting | NoExec，撤销后 Canceled |
| SpdApply | SpdApplyAction | QrySpdApply | SpdApply | Suspended，撤销后 Canceled |
| HedgeCfm | HedgeCfmAction | QryHedgeCfm | HedgeCfm | Suspended，撤销后 Canceled |

末两行需要含这些声明的 SDK，已适配 6.7.13。6.7.10 使用前六行。报价和行权不生成普通委托，不撮合，不变更普通期货持仓、资金、冻结或结算记录。组合数量只供模拟组合明细与 RCAMS 组合查询比对。逐腿保证金缺少依据时使用 DBL_MAX。

## 字段与范围

- 每种申请的引用为 1 到 12 位正十进制数。保留 OrderRef 等字段的前导零，按数值拒绝重复。撤销需要提供原引用和 FrontID、SessionID，或 ExchangeID 和系统编号。两组都提供时必须同时匹配。带 ActionFlag 的请求只接受 Delete。撤销后仍能查询，重复撤销返回错误。
- 期权合约 TEST99-C-100 对应 TEST99。行权申请使用投机、平仓、多头，支持执行和放弃。自对冲接受原版四种 OptSelfCloseFlag。双边报价要求双腿投机开仓，正整数价格，卖价严格高于买价。TimeCondition 为空时按 GFD，暂不支持替换报价。可省略 ForQuoteSysID，填写时必须引用同一实例已经收到的询价。
- TEST-SPD 第一腿 TEST99、第二腿 TEST98，每腿比例为 1。组合买入对应第一腿多、第二腿空，组合卖出方向相反。按方向分别校验可拆量。SpdApply 接受上述两腿的 SPD 类型。HedgeCfm 接受 TEST99 的买卖申请。
- 对冲设置使用正 RequestID 去重，期货对冲指定 TEST99，其余三种对冲指定 TEST99-C-100。撤销复用 CThostFtdcInputOffsetSettingField，传回相同 RequestID、InstrumentID、OffsetType、IsOffset 与 Volume。方法参数 nRequestID 可独立变化。
- 每类最多保留 128 条记录。每笔数量上限 100，报价按双边数量之和计算，询价占一个单位。每实例所有专项申请合计限 512 个单位。撤销或拆分不返还此模拟容量，超限拒绝且不覆盖旧记录。
- 带 InsertTimeStart、InsertTimeEnd 的查询使用 HH:MM:SS 闭区间，模拟记录使用 09:00:00。支持按请求提供的合约、交易所、系统编号、组合腿、产品和对冲类型筛选。

[独立客户端测试](derivatives_test.cpp) 覆盖申请、撤销、推送、明细查询、跨账户拒绝、重复提交、时间边界、两腿数量与模型交叉核对、模拟容量耗尽及普通委托隔离。
