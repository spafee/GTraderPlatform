# 离线银期转账与二级代理

仅供 `sim://offline` 和 `sim://partial` 客户端联调。每个 API 实例独立，登出重登保留本实例的余额和流水，释放后清空。测试数据全为合成值，未接入真实银行、资金账户或支付网络。请勿填写真实卡号、证件、口令或其他个人资料。

## 账户和查询

登录使用 `BrokerID=9999`、`UserID=10`。资金账号与投资者编号均为 `10`，币种为 `CNY`。每个查询通过同名 `OnRsp...` 回调返回数据，最后一次回调的 `bIsLast` 为真。查询无匹配时返回空行，客户端同时检查 `ErrorID` 区分空结果与失败。

| 请求 | 离线数据及过滤条件 |
| --- | --- |
| `ReqQryTransferBank`、`ReqQryContractBank` | 可用银行与签约银行均为 `SIM`，分行 `0001`。可按 `BankID`、`BankBrchID` 过滤。签约银行需填 `BrokerID`。 |
| `ReqQryAccountregister`、`ReqQryTransferSerial` | 填 `BrokerID` 和 `AccountID`，可选 `CurrencyID` 和 `BankID`。开户关系返回合成银行账户 `SIM-10`，流水按成功顺序返回。 |
| `ReqQrySecAgentACIDMap`、`ReqQrySecAgentTradeInfo` | 填 `BrokerID`，唯一代理编号 `BrokerSecAgentID=AGENT10`。指定的用户、账户、币种或代理编号应与本实例一致。 |
| `ReqQrySecAgentCheckMode`、`ReqQrySecAgentTradingAccount` | 填 `BrokerID` 和 `InvestorID`。仅允许本账户，代理资金与 `ReqQryTradingAccount` 使用同一份资金快照。 |

## 入金、出金和余额

转账及余额请求需填 `BrokerID`、`AccountID`、`CurrencyID` 和 `BankID`。可选的分行、银行账户、用户、交易日和会话须匹配。资金口令 `Password` 默认空，若已通过 `ReqTradingAccountPasswordUpdate` 更改，请使用当前模拟口令。程序只把口令对应的测试编号放入队列，忽略银行口令、证件、客户姓名和摘要等敏感字段，回调与流水不含这些值。

| 请求 | 可选 TradeCode | 成功后私有流推送 |
| --- | --- | --- |
| `ReqFromBankToFutureByFuture` | `202001` | `OnRtnFromBankToFutureByFuture` |
| `ReqFromFutureToBankByFuture` | `202002` | `OnRtnFromFutureToBankByFuture` |
| `ReqQueryBankAccountMoneyByFuture` | `204002` | `OnRtnQueryBankBalanceByFuture`，其中 `BankUseAmount` 和 `BankFetchAmount` 均为当前模拟银行余额。 |

- 银行初始余额 500,000 元。转账金额 `TradeAmount` 按元填写，要求正数、精确到分、单笔不超过 1,000,000 元。内部累计出入金使用整数分。入金不能超过银行余额，出金不能超过扣除占用及冻结金额后的 `Available`。
- 推荐每笔业务固定一个正整数 `FutureSerial`。为零时按 `TID`、结构体 `RequestID`、调用参数 `nRequestID` 的顺序选取首个非零值。两个方向共用成功流水号，重复或冲突均报错。每实例最多 256 笔成功记录，失败不占用流水号。客户端重试需使用原流水号。
- 请求返回 0 仅表示已入队。以对应 `OnRsp...` 中的 `ErrorID` 判断结果。转账先记账，再应答，再发私有流通知和扩展 `OnRtnTradingAccount` 快照。取消私有流订阅仍可转账及查流水，银行余额查询则返回错误。回调中解绑 SPI 会停止后续推送，已成功的转账仍然有效。

[bank_test.cpp](bank_test.cpp) 展示 C++17 调用和对账，覆盖改密、重复流水、冻结边界、限额、订阅与回调中解绑。
