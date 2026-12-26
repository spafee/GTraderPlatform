# GTrader Manager 管理工作台

[七期交付清单](docs/DELIVERY.md) · [结算、核账与日切](docs/SETTLEMENT.md) · [交易、风险及平台接入](docs/TRADING.md) · [资金与对账](docs/FUNDS.md) · [账户、权限与费率](docs/ACCOUNTS.md) · [基础数据与日历](docs/REFERENCE.md) · [用户与权限](docs/access-1440.png) · [操作日志](docs/audit-1440.png)

工作台采用 B 方案的蓝白工作台和 C 方案的紧凑表格，主表行高 37 px。桌面端点选账户后可在右侧对照资金、权限和费率，窄屏端通过抽屉查看详情。用 Ctrl+K 或 ⌘K 搜索账户。

[系统总览](docs/home-1440.png) · [账户管理](docs/accounts-1440.png) · [手机总览](docs/home-390.png) · [手机账户列表](docs/accounts-390.png)

![系统总览，模拟人民币账户](docs/home-1440.png)

## 本版范围

| 页面 | 可操作内容 | 数据边界 |
| --- | --- | --- |
| 系统总览、资金统计 | 分组下钻、7 / 30 / 90 个快照的权益与盈亏趋势、筛选、排序、分页、CSV | 基线为 2026-12-25 15:00 北京时间的 12 个模拟账户，人民币口径。资金业务变动更新当期权益和可用。历史按工作日生成，未套用实际休市安排 |
| 账户管理、账户档案 | 账户层级、类型、分组、绑定、状态、终端、模板批量开户及复制 | 终端和柜台关系均为离线样本，原 IF 参数留作档案草稿 |
| 交易权限 | 独立或按模板批量申请、复核、生效查询、交易和资金权限试算 | 需独立复核。无有效授权时不放行 |
| 保证金与手续费 | 分层参数、交易所约束、按日试算、审批、历史与来源 | 缺少适用底线显示不可用，不改变真实交易参数或持仓 |
| 资金管理、资金流水、资金对账 | 多币种余额、出入金、划拨、换汇、冻结、复核、冲正、流水下钻、外部对账与汇兑损益 | 仅在独立管理库模拟记账。缺失汇率和柜台余额不会用零补齐 |
| 账户交易明细 | 按账户查看委托、成交和根据样本成交汇总的持仓 | 11 个初始账户各有 CFFEX IF2701 单合约示例。无样本时显示空表，不能据此进行全账户对账 |
| 交易查询、平台接入 | 分来源查询、原始及有效成交、生命周期、持仓明细、内外部对照、离线模拟段与回执核验 | 同源订阅刷新，按账户范围查询。每段只映射一个账户与一笔平台成交 |
| 风险处置 | 监控限额、日内亏损和回撤、集中度、处置申请与独立复核 | 仅管理端观察及审批，不发送交易指令 |
| 风险监控 | 预警过滤和风险度排序 | 演示预警线固定 65%，风险度为占用保证金除以权益。零权益时显示不可用 |
| 基础数据、交易日历、系统参数 | 14 类资料的查询与编辑、Excel / CSV 导入导出、历史恢复、跨夜时段预览、预警线及单笔手数上限草稿 | 仅明确的结算汇率可用于换汇与折算。草稿按市场和拟生效日区分，未发布 |
| 结算中心 | 按日检查各市场日历和截至当日的候选参数 | 缺项保留为未维护或不可用。查询日期不会切换交易日 |
| 结算试算、平台结算、交易日切换 | 范围试算、更正与重算、独立复核、消费查证、结算单、分市场手动与定时切换 | 独立 SIMX 模拟段须核验原回执，未决及缺少跨日承接证明时保留冻结。其他市场只开放资料检查和试算 |
| 用户与权限 | 管理操作员、角色、用户组、按组及单户授权、会话查询、禁用与强制下线 | 内置管理员专用。会话列表和强制下线只覆盖当前服务实例 |
| 操作日志 | 按日期、操作人、动作、对象、结果或请求编号筛选，核对前后值与同一对象的记录 | 需要日志权限及全账户范围 |

**仅限离线模拟。** 管理服务独立于 C++ 交易进程、交易内存和异步持久化路径。没有实盘交易、划款、清算、参数发布或切日权限。遵循[当前架构](../docs/architecture/CURRENT.md)和[结算消费契约](../docs/architecture/MEMORY-SETTLEMENT-CONSUMER.md)。在共享截止、prepare_current 核账和平台回执接入前，正式结算与切日保持冻结。

## 本地启动

使用 Node.js 24.15 或更高的 24.x 版本、Go 1.26 或更高版本和 PostgreSQL 17。使用独立空库，服务启动时在事务中创建管理表并补齐内置样本。已有记录保留。不要连接生产库，也不要填写真实交易凭据。

从仓库根目录执行。下面的 Bash 示例使用本机 PostgreSQL 默认连接，当前用户需有建库权限。也可以使用预先准备的专用库并注入相应的 DATABASE_URL。

```bash
cd management/web
npm ci
npm run build
cd ../server
createdb gtrader_manager_offline
export DATABASE_URL='dbname=gtrader_manager_offline'
read -rs -p '设置 admin 密码 ' MANAGER_ADMIN_PASSWORD && echo
read -rs -p '设置 viewer 密码 ' MANAGER_VIEWER_PASSWORD && echo
export MANAGER_ADMIN_PASSWORD MANAGER_VIEWER_PASSWORD
go run .
```

打开 [http://127.0.0.1:8080](http://127.0.0.1:8080)。两组密码须不同，长度各 12–72 字节。admin 可读写本地管理数据、导出和查日志，viewer 仅能查询业务页面。可在用户与权限页新建业务角色及操作员，单个用户经由一个用户组继承一个角色与指定的数据范围。新操作员密码至少 12 个字符，最多 72 字节，需包含字母和数字且无空白。会话保存在进程内，持续 8 小时，重启需重新登录。服务仅监听本机，前后端同源。开发时还可在 web 目录运行 `npm run dev`，Vite 将 /api 代理到本机管理服务。

## 数据流与接口

Vue 3、TypeScript、Pinia、Element Plus、VXE Table 与 ECharts 构成浏览器客户端。Go 与 Gin 提供单进程 HTTP 服务，使用 pgx 访问 PostgreSQL。前端采用哈希路由，登录后按需载入页面。服务端校验角色、限定可排序字段并执行分页和汇总。写请求使用 JSON 和 `X-GTrader-Request: 1`，会话使用 HttpOnly、SameSite=Strict Cookie。

- `POST /api/login`、`GET /api/me`、`POST /api/logout` 管理会话。
- `GET /api/access` 列出用户、角色、授权组及在线会话。`POST /api/access/revoke` 使指定用户在当前实例上的全部会话失效。`POST /api/access/{roles,groups,users}` 建立记录，PUT 携带已有版本更新记录。
- `GET /api/accounts` 接受 q 模糊搜索、id 精确定位、group、status、alert、sort、dir、page、size 和 days。单页最多 100 条，days 为 0 时跳过历史和分组计算。当前页、全量合计和图表在同一个可重复读事务中计算。资金以十进制字符串传递，费率按百分数填写。0.003 表示 0.003%。
- `GET /api/accounts/export` 要求传入列表返回的 revision，按相同筛选条件导出全部匹配结果，最多 10,000 行。数据变化返回 409，请重新查询。导入电子表格时将账户编号设为文本，保留前导零及长编号。
- `POST /api/accounts` 和 `PUT /api/accounts/:id` 管理账户。修改时提交原版本与原因。版本冲突返回 409，配置与审计同事务写入。操作结果未知时先核对日志和最新记录。
- `GET /api/trades?account=8001001` 按完整编号查询交易样本。`GET /api/audit` 分页查询审计。
- `GET /api/ops/settlement?day=2026-12-25` 检查结算资料。其余 `/api/ops/:kind` 支持 GET、POST、PUT，资料类型、历史恢复和批量协议见[基础数据与日历](docs/REFERENCE.md)。参数草稿使用 parameter。

## 验证

以下命令在完成依赖安装后从仓库根目录运行。测试库用户需有建 schema 权限。每组数据库测试只在随机命名的 schema 内初始化并清理样本。浏览器测试通过 Go 临时启动回环服务，使用刚构建的前端资源。

```bash
cd management/web
npm run build
npm test
./node_modules/.bin/playwright install chromium
cd ../server
createdb gtrader_manager_test
export TEST_DATABASE_URL='dbname=gtrader_manager_test'
export MANAGER_BROWSER_TESTS=1
go mod verify
go vet ./...
go test -v -race -count=1 ./...
```

已有 Chrome 时可设置 MANAGER_CHROME 为该浏览器的可执行文件路径，跳过 Chromium 安装。设置 MANAGER_CAPTURE=1 可将两种视窗的截图输出至忽略目录 evidence。缺少 TEST_DATABASE_URL 时数据库测试会跳过。仅运行 Go 单元测试不能证明浏览器流程或数据库集成通过。

测试覆盖 10,001 户的分页与合计、导出边界、并发版本冲突、审计失败回滚、市场日历隔离、只读权限、各导航页面在 1440×960 和 390×844 视窗的布局。容量与性能验收仍遵循仓库规则，本地结果仅说明功能。
