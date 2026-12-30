# CTP 保证金和风险查询的离线数据

[实现](src/ctp_margin_models.inc)覆盖 29 个查询。每个查询使用原版 SDK 声明的 `ReqQry...` 和 `OnRspQry...`。数据来自当前实例的账户、持仓及报单，另有一套用于检查筛选和分包的合成参数。模拟器始终执行固定每手保证金，未实现交易所的 SPBM、SPMM、RCAMS 或 RULE 计算公式。这些参数不改变下单额度、冻结、计费或结算，不得用于生产风险判断。

## 查询约定

- 先登录。带账户的请求必须匹配 `BrokerID=9999`、`InvestorID=10`。投资单元留空或填写 `UNIT1` 都指向同一账户。未登录、错户或非法单元返回非零 `ErrorID`、空行及末包标记。
- 交易所为 `SIM`。品种、产品组、商品及商品群的文本代码为 `TEST`，RULE 使用数值商品群号 1。资金币种为 CNY。账户只模拟投机开仓。可选文本筛选留空、数值筛选为零表示不限。多条件同时满足才返回记录，双腿按顺序匹配。
- 无匹配时返回一次成功空末包。有多行时仅最后一行的 `bIsLast` 为真。每次请求在工作线程中读取一次当前数据。多个请求之间有新成交时，结果可能对应不同时点。
- 具体响应字段按 SDK 的结构定义填写。没有结算依据的价格和没有分配依据的组合腿保证金为 `DBL_MAX`。未开启的优惠、加收及不存在的平仓业务金额为零。

## 参数和合约

下表省略请求前缀 `ReqQry`。各项均为本地测试输入。

| 查询 | 模拟数据 |
| --- | --- |
| RiskSettleProductStatus | 产品 TEST 可交易，具体合约状态仍以合约查询为准 |
| SPBMFutureParameter、SPBMOptionParameter | TEST99 与 TEST98 对应参数族 TEST 与 TEST98。合约因子 1，期货测试费率 0.10。TEST99-C-100 的冲抵价格 5、Delta 0.5、下限 0.1 |
| SPBMIntraParameter、SPBMInterParameter、SPBMAddOnInterParameter | 主参数族 TEST，跨族两腿依次为 TEST 和 TEST98，价差编号 1，折扣系数 1 |
| SPBMPortfDefinition、SPBMInvestorPortfDef、InvestorPortfMarginRatio、InvestorPortfSetting | 套餐 1 包含上述两个族。投资者与交易所保证金比例 1。IsSPBM 和 UsePortf 均关闭 |
| SPMMInstParam、SPMMProductParam | 两个期货与一个期权均归属 TEST，按双边收取 |
| RCAMSCombProductInfo、RCAMSInstrParameter、RCAMSIntraParameter、RCAMSInterParameter、RCAMSShortOptAdjustParam | 组合产品 TEST-SPD。跨组合示例 TEST-SPD 与 TEST98 的优先级 1、抵扣率 0，同合约及组内系数 1，无空头期权附加 |
| RULEInstrParameter、RULEIntraParameter、RULEInterParameter | 两个期货映射到标准合约 TEST99，折算和腿比例均为 1。标准保证金来自当前模拟账户的每手常量 |

## 核对账户

以下各视图描述同一笔风险，不应跨视图相加。以 `sim://partial` 先买 3 手 TEST99，限价 100，再卖开 2 手，限价 105 为例。两单各成交一手后，持仓保证金 2000，未成交买单冻结 2000，未成交卖单冻结 1000。手续费 2，冻结手续费 3，持仓盈亏 5。

| 查询 | 该时点应读到的值 |
| --- | --- |
| InvestorProductGroupMargin、RiskSettleInvstPosition | 品种组占用 2000、冻结 3000。风险持仓按多空分列，各一手。无持仓但有冻结时仍显示该方向 |
| InvestorProdSPBMDetail | 买卖各归集 1000，未抵扣的持仓保证金 2000 |
| InvestorCommoditySPMMMargin、InvestorCommodityGroupSPMMMargin | 商品按方向列出持仓和开仓冻结。商品群的多头风险 3000、空头风险 2000，含冻结合计 5000 |
| InvestorProdRCAMSMargin | UseMargin 为 2000，UseFrozenMargin 为 3000 |
| InvestorProdRULEMargin | 买卖标准持仓各一手，开仓冻结分别为两手和一手。Margin 与 FrozenMargin 分列 |
| RCAMSInvestorCombPosition | 独立多空仓不组成组合。仅显式模拟组合操作产生腿记录。按组合方向及目录中的腿方向、倍数计算数量，拆分到零后返回空末包 |
| InvestorInfoCommRec | 统计 TEST99 已受理委托及进入撤单流程的委托笔数，本例 2 笔报单、0 笔撤单。模拟账户不收申报费 |

[独立 C++17 回归](margin_models_test.cpp)使用原版 SDK 头，逐项检查请求号、错误、行数、末包、过滤条件、账户核对以及组合和拆分后的查询。
