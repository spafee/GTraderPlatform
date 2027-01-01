# 基础数据和分市场日历

[基础数据](reference-1440.png) · [交易日历](calendar-1440.png) · [手机预览](calendar-390.png)

## 录入顺序

1. 先建国家地区、品种类别及币种。币种指定结算小数位数和取整方式。历史库留下的待补全币种必须补录精度与规则才能参与计算。
2. 交易所选择地区并指定 IANA 时区，例如 Asia/Shanghai。品种引用交易所、类别与计价币种。合约引用品种，填写乘数、最小变动价位与到期日。已有品种不可换市场或计价币种，已有合约不可换品种。
3. 合约的事件、期权、交易规则及日价格单独维护。柜台映射分别指定交易所、品种或合约。同一柜台同类外部代码不可重复。
4. 先录入市场交易日，再录入所属时段。日盘、夜盘、集合竞价和休市均有独立起讫日期及当地时间。每段包含开始时刻，不包含结束时刻。同一市场不能重叠，夏令时导致的缺失时刻或重复时刻须重新选取。
5. 汇率按基础币、报价币、日期和口径区分。实时快照来自手工维护或文件导入，没有接入行情源。历史未分类记录不作实时或结算汇率，也不从反向报价推算。空结果代表缺失。

## 核对示例

在交易日历选择 SHFE，将 UTC 时刻设为 2026-12-24 13:00。离线样本当地为 12 月 24 日 21:00，夜盘归属 12 月 25 日。改成 18:30 UTC 时夜盘刚刚结束，此时交易日归属不可用。所属日临时休市时，原有时段保留，时钟优先显示休市。前后交易日取最近已录入且开市的日期，无权替代系统日切检查。

在汇率页分别查询 2026-12-25 的 USD/CNY 结算汇率、实时快照和历史未分类。三个示例值依次为 7.20190000、7.20210000 和 7.20150000。上述市场、时段、汇率及价格均为合成样本。

## 批量处理与恢复

- 以导出的 CSV 或 Excel 作为模板。保留表头和顺序，编号、日期、小数按文本填写。使用 UTF-8 CSV 或单工作表 XLSX。每批最多 1,000 行、2 MiB。导出覆盖当前筛选的全部匹配记录，超限请缩小范围。
- 新行 version 填 0，修改行保留原版本，主键不变。同一批中同一业务键只能出现一次。金额和汇率均按十进制文本传输。
- 预览在回滚事务中执行引用、版本及冲突校验。核对变化后填写原因，在五分钟内提交同一文件。同一操作员、同一类资料只保留最近一次有效预览。校验、版本或审计失败时整批回滚。结果未知先查看日志及最新值。
- 历史恢复引用原审计快照和当前版本，再走一次校验。成功后创建新版本，保留原历史。恢复历史值不会绕开父级限制或覆盖他人刚保存的修改。
- 查询需 reference.read，新增、编辑、批量导入及恢复另需 reference.write，导出另需 reference.export。参数草稿不支持上述批量操作。全局日志仍受独立授权和数据范围限制。

## 接口速查

所有路径前加 /api。GET /ops/{kind} 接收 q、page 及同名字段精确过滤。POST 新建，PUT 更新，提交 fields、version、reason。fields 内的值为字符串，复合主键的各项均需提供。默认每页 20 条。

| kind | 主键 | 其余字段 |
| --- | --- | --- |
| region | code | country, area, regulator |
| category | code | name |
| currency | code | name, digits, rounding |
| exchange | code | name, timezone, region |
| product | code | market, name, currency, category |
| contract | code | product, expires, multiplier, tick |
| lifecycle | contract, day | stage, note |
| option | contract | underlying, strike, side, exercise |
| rule | contract, day | minlots, maxlots, lowerlimit, upperlimit |
| price | contract, day | prevclose, prevsettle, settlement |
| mapping | counter, entity, internal | external |
| fx | base, quote, day, basis | rate |
| calendar | market, day | state, note, daytype |
| session | market, day, slot | phase, startday, starttime, endday, endtime |

- GET /ops/fx?base=USD&quote=CNY&day=2026-12-25&basis=settlement
- GET /market-clock?market=SHFE&at=2026-12-24T13:00:00Z。传入带时区的 RFC 3339 时刻。
- GET /ops/{kind}/export?format=xlsx 支持 csv 或 xlsx。
- POST /ops/{kind}/import/preview 传 format 与 Base64 编码的 content，/import/apply 额外传 previewId、reason。
- GET /ops/{kind}/versions 传完整主键。POST /ops/{kind}/rollback/{id} 传当前字段、当前版本和理由。历史字段由服务端从审计快照提取。

## 开盘前检查

管理员在工作台选择「开盘前检查」（`/#/preopen`），填写交易员、交易子账户、合约、正数试算价、交易日和拟交易的北京时间。例行检查应填写计划进入的有效交易时段，夜盘的自然日期可能早于交易日。输入变化后旧结果立即清空。点击检查项可前往对应管理页面。

- 以同一个只读快照检查绑定、登录策略有效期及 MAC 限制、授权回执、合约、市场时段、主账户路由、费率、汇率和上日组合结算。缺少账户、绑定或合约时停止相关检查。设备身份只在实际登录时核验。柜台启用仅证明配置存在，离线环境的实盘连接始终待核对。
- 一手手工限价买开按投机用途，引用当前管理配置与拟交易日费率，只核对静态规则和资金。没有登录、预占、委托、审批或上场操作。实时持仓、交易核心占用及最终是否接单仍由交易系统决定。其他交易日仅可用于预演。
- 非人民币币种仅取指定交易日该币种对人民币的结算汇率。无该值时提示核对，不使用历史、实时或反向汇率代替。未登记组合、日历缺行或未确认上场时不推断上日已结算。组合历史与更正按已核验的最新有效版本显示，当前待上场单独提示。
- 「未通过」表示当前核对项发现限制，「待核对」表示仍需确认依据。各项独立展示，不提供实盘放行结论。API 为 `POST /api/mandates/preopen`，仅用于查询，不返回终端地址或密钥。

### 品种时段

在「交易日历 → 品种时段」按交易所、品种、所属交易日、市场时段代码维护。未配置或选择「跟随市场」时沿用市场安排。「休市」关闭这一段。「指定时段」只能在已有非休息时段内收窄，使用交易所当地的起止日期和时间，精确到分钟，含开始、不含结束。夜盘使用所属交易日查找配置。若先缩短市场时段会使品种窗口越界，须先调整对应品种。遇到夏令时重复或不存在的时刻，保存会被拒绝。

例如 SHFE 的 AG 在 12 月 25 日 NIGHT 可填写 12 月 24 日 22 时至次日 1 时。CSV 的 openat、closeat 使用 YYYY-MM-DDTHH:MM，跟随市场或休市须留空。市场时钟的查询时刻仍按 UTC 输入。仅当返回 session 且所属交易日匹配时，才通过该项时间检查。开盘前检查和模拟逐单授权读取同一套规则，既有挂单不会因此自动撤销。

管理库从版本 18 升至 19 时新增 manager_ops_productsession。升级前备份，管理 API、独立模拟交易员服务和任务进程须使用同一版本，核实各入口均已升级后再配置品种限制。回退旧版本会失去品种限制，必须先停止该环境的新准入并核对规则。此功能仅适用于隔离模拟，不修改真实柜台时段。
