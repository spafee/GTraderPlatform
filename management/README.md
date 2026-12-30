# GTrader Manager 管理工作台

[八阶段离线联验记录](docs/OPERATIONS-ACCEPTANCE.md)

[组合账簿、多市场结算与持仓调整](docs/PORTFOLIO.md)

[结算更正、历史追溯与重新上场](docs/SETTLEMENT-REVISIONS.md)

[七期交付清单](docs/DELIVERY.md) · [部署与验收](docs/DEPLOYMENT.md) · [综合报表](docs/REPORTS.md) · [参数发布和运行监控](docs/OPERATIONS.md) · [接口索引](contracts/openapi.json)

[每日无负债结算](docs/DAILY-LEDGER.md) · [结算、核账与日切](docs/SETTLEMENT.md) · [交易、风险及平台接入](docs/TRADING.md) · [资金与对账](docs/FUNDS.md) · [账户、权限与费率](docs/ACCOUNTS.md) · [基础数据与日历](docs/REFERENCE.md) · [用户与权限](docs/access-1440.png) · [操作日志](docs/audit-1440.png)

工作台采用 B 方案的蓝白工作台和 C 方案的紧凑表格，主表行高 37 px。桌面端点选账户后可在右侧对照资金、权限和费率，窄屏端通过抽屉查看详情。用 Ctrl+K 或 ⌘K 搜索账户。

[系统总览](docs/home-1440.png) · [账户管理](docs/accounts-1440.png) · [手机总览](docs/home-390.png) · [手机账户列表](docs/accounts-390.png) · [综合报表](docs/reports-1440.png) · [手机报表](docs/reports-390.png) · [审批中心](docs/approvals-1440.png) · [运行监控](docs/monitor-1440.png) · [手机参数发布](docs/policy-390.png)

![系统总览，模拟人民币账户](docs/home-1440.png)

## 本版范围

| 页面 | 可操作内容 | 数据边界 |
| --- | --- | --- |
| 系统总览、资金统计 | 分组下钻、7 / 30 / 90 个快照的权益与盈亏趋势、筛选、排序、分页、CSV | 基线为 2026-12-25 15:00 北京时间的 12 个模拟账户，人民币口径。资金业务变动更新当期权益和可用。历史按工作日生成，未套用实际休市安排 |
| 综合报表 | 日报、月报、资金、成交、持仓、盈亏、手续费、风险、结算及对账差异，支持组合分组、图表、下钻、方案及异步 Excel | 按来源和当前授权取数，币种分开。缺失手续费收入、策略实例等依据时保留不可用。结算报表仅含单户试算 |
| 审批中心 | 我的待办、我的申请、审批记录与原申请定位。复核由原业务页面执行 | 只显示可见的九类业务，受理前再次检查权限、范围与状态。未决结算只能查证 |
| 参数发布、运行监控 | 版本申请、复核、回退、离线导出、采样心跳、告警、终端和独立运行观测 | 管理与告警参数只影响本工作台。交易侧四类配置仅作离线复核。缺少独立凭据时网关、主备、恢复等状态保持不可用 |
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
| 结算试算、平台结算、交易日切换 | 范围试算、更正与重算、独立复核、消费查证、结算单、分市场手动与定时切换 | 独立 SIMX 模拟段须核验原回执，未决及缺少跨日承接证明时保留冻结。[分市场调度](docs/MARKET-SCHEDULE.md)另用连续模拟进程，独立配置四个时点，支持立即、定时或人工上场 |
| 用户与权限 | 管理操作员、角色、用户组、按组及单户授权、会话查询、禁用与强制下线 | 内置管理员专用。会话列表和强制下线只覆盖当前服务实例 |
| 操作日志 | 按日期、操作人、动作、对象、结果或请求编号筛选，核对前后值与同一对象的记录 | 需要日志权限及全账户范围 |

**仅限离线模拟。** 管理服务独立于 C++ 交易进程、交易内存和异步持久化路径。没有实盘交易、划款、清算、参数发布或切日权限。遵循[当前架构](../docs/architecture/CURRENT.md)和[结算消费契约](../docs/architecture/MEMORY-SETTLEMENT-CONSUMER.md)。仅独立 SIMX 演练允许在共享截止、prepare_current 核账和平台回执核实后执行离线结算及一次跨日结转。

## 试用顺序

1. 打开总览，查看同一币种的权益、盈亏、占用、可用和预警。点选分组或账户查看明细。手机端从左上角展开菜单。
2. 在“综合报表”选“成交报表”，起止日期均选 2026-12-25，筛选账户 8001001。汇总应有 6 笔委托、4 笔有效成交、6 手。下钻核对更正、冲销与未决行，再到任务中心下载 Excel。
3. 在“用户与权限”建立独立的复核员。使用两个浏览器配置文件分别登录，提交申请后在另一会话打开“审批中心”。同一浏览器配置文件中的标签页共用登录状态。
4. 需要演练结算及日切时，另按[独立模拟源](docs/TRADING.md#运行独立模拟源)和[日切说明](docs/SETTLEMENT.md)操作。普通启动不连接交易进程。

## 本地启动

使用容器可直接按 [Docker Compose 说明](docs/DEPLOYMENT.md#docker-compose)部署专用 PostgreSQL、管理服务和后台任务。以下为本机开发启动方式。

使用 Node.js 24.15 或更高的 24.x 版本、Go 1.26 或更高版本和 PostgreSQL 17。使用独立空库，服务启动时在事务中创建管理表并补齐内置样本。已有记录保留。不要连接生产库，也不要填写真实交易凭据。

从仓库根目录执行。下面的 Bash 示例使用本机 PostgreSQL 默认连接，当前用户需有建库权限。也可以使用预先准备的专用库并注入相应的 DATABASE_URL。

```bash
cd management/web
npm ci
npm run build
cd ../server
createdb gtrader_manager_offline
export MANAGER_DATA_PROFILE=demo
export DATABASE_URL='dbname=gtrader_manager_offline'
read -rs -p '设置 admin 密码 ' MANAGER_ADMIN_PASSWORD && echo
read -rs -p '设置 viewer 密码 ' MANAGER_VIEWER_PASSWORD && echo
export MANAGER_ADMIN_PASSWORD MANAGER_VIEWER_PASSWORD
go run .
```

打开 [http://127.0.0.1:8080](http://127.0.0.1:8080)。两组密码须不同，长度各 12–72 字节。admin 可读写本地管理数据、导出和查日志，viewer 仅能查询业务页面。可在用户与权限页新建业务角色及操作员，单个用户经由一个用户组继承一个角色与指定的数据范围。新操作员密码至少 12 个字符，最多 72 字节，需包含字母和数字且无空白。会话保存在进程内，持续 8 小时，重启需重新登录。服务仅监听本机，前后端同源。开发时还可在 web 目录运行 `npm run dev`，Vite 将 /api 代理到本机管理服务。

## UAT 报撤核对

管理 API 可单独启用[指定批次核对](server/cmd/uat-orders/README.md#管理工作台)。登录管理员账号，在「交易查询」页打开「UAT 报撤核对」。只读视图与账户筛选、交易进程核账和管理账簿独立。默认无入口。

## 数据流与接口

Vue 3、TypeScript、Pinia、Element Plus、VXE Table 与 ECharts 构成浏览器客户端。Go 与 Gin 提供同源 HTTP 服务，使用 pgx 和局部 sqlc 生成代码访问 PostgreSQL。后台任务支持独立进程。管理接口与更新通知见[OpenAPI 索引](contracts/openapi.json)，独立模拟消费协议见 [gRPC 契约](server/bridge/offline.proto)。前端采用哈希路由，登录后按需载入页面。服务端校验角色、限定可排序字段并执行分页和汇总。写请求使用 JSON 和 `X-GTrader-Request: 1`，会话使用 HttpOnly、SameSite=Strict Cookie。

- `POST /api/login`、`GET /api/me`、`POST /api/logout` 管理会话。
- `GET /api/access` 列出用户、角色、授权组及在线会话。`POST /api/access/revoke` 使指定用户在同一管理库各实例上的全部会话失效。`POST /api/access/{roles,groups,users}` 建立记录，PUT 携带已有版本更新记录。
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
run_dir=$(mktemp -d /tmp/gtrader-check.XXXXXXXX)
cmake -S ../platform -B "$run_dir/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$run_dir/build" --target manager_offline_source --parallel 2
export MANAGER_TEST_SOURCE="$run_dir/build/manager_offline_source"
export MANAGER_TEST_BRIDGE="$run_dir/bridge"
go build -o "$MANAGER_TEST_BRIDGE" ./cmd/offline-bridge
go test -timeout 18m -v -race -count=1 ./...
```

已有 Chrome 时可设置 MANAGER_CHROME 为该浏览器的可执行文件路径，跳过 Chromium 安装。设置 MANAGER_CAPTURE=1 可将两种视窗的截图输出至忽略目录 evidence。缺少 TEST_DATABASE_URL 时数据库测试会跳过。仅运行 Go 单元测试不能证明浏览器流程或数据库集成通过。

测试覆盖 10,001 户的分页与合计、导出边界、并发版本冲突、审计失败回滚、市场日历隔离、只读权限、各导航页面在 1440×960 和 390×844 视窗的布局。百万行历史聚合、25,000 行 Excel 和独立进程用例需按[容量检查](docs/DEPLOYMENT.md#容量检查)另行执行。本地结果仅说明功能，托管验证见[独立工作流](../.github/workflows/manager.yml)。

[交易运行专用环境与登录管理](docs/RUNTIME.md)
