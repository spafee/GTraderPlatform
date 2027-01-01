# 部署与验收

[组合账簿、多市场结算与持仓调整](PORTFOLIO.md)

[结算更正、历史追溯与重新上场](SETTLEMENT-REVISIONS.md)

## 数据环境与回退

首次建库在同一事务中记录 manager_installation 的环境和结构版本 14（兼容从版本 1 至 13 迁移）。第 14 版扩展费率层级并在新定价快照中记录原归属，不回填旧结算卡。第 13 版识别授权快照中的柜台账户名单。旧进程无法核验该字段，升级须在独立库预演，同步更新管理端、交易员模拟进程和 Web，禁止旧进程共用升级后的库。第 12 版增加独立模拟账簿计划内交接记录，不补造历史。第 11 版按交易日固定模拟账簿实例，旧交易员会话不再有效。迁移前须核实旧实例没有未决模拟委托，不得将旧账簿视为空。第 10 版增加交易员默认子账户和登录起止时间，已有政策不指定默认账户、不新增时间边界。第 9 版增加交易员登录政策和独立交易会话，新旧交易员均默认限制 MAC 地址且无预设登录密钥。升级时排除旧登录会话，保留登录政策及复核历史。第 8 版增加组合账簿开户归属和柜台核对凭据，不回填旧归属。第 7 版保留旧账户与模板用途，新增柜台账户、市场路由、批次编号关联和柜台分账，迁移规则见[账户配置](ACCOUNTS.md)。升级前备份管理库，按现有迁移流程升级并配套更新管理服务和 Web 客户端。第 5 版为独立核账增加可空的批次汇总。旧批次保留明细和原回执计数，未重新核账前汇总显示为不可用。新业务归档使用 manager-business-v5-copy1，离线恢复演练按原列顺序读取第 4 版归档，两版都只在独立只读模式核对。默认 empty 只允许 MANAGER_MODE=migrate，不启动模拟 API 或后台任务。它不创建样例账户、交易、资金、行情和交易日期。演示部署的迁移、API、worker、settlement 必须各自设置 MANAGER_DATA_PROFILE=demo。Compose 已显式选择 demo。不得将演示配置指向业务数据库。

旧版无环境标志的管理库只允许在核实为离线演示库并备份后以 demo 迁移。禁止手改环境标志、跨版本强行启动。升级前在独立库恢复备份，验证迁移与回执数量，再给新实例分配独立目录和端口。失败时回到保留的原实例，隔离新库与新指令目录。已有指令未决时只能核对原回执，禁止从备份自动重放。

## 数据来源和核对

| 记录 | 来源与业务标识 | 不能由此推断 |
| --- | --- | --- |
| 管理操作 | 服务端请求号 X-Request-ID、权限范围与操作日志 | API 成功不保证异步生效 |
| 时间计划 | 市场、交易日、计划版本、批次和步骤 | 自然日不能代替市场交易日 |
| 更正 | 原结算日、历史卡片、修订任务、原指令号和回执序号 | 改价引起每手保证金变化时，结算参数另行生成版本，盘中原费率保持不变 |
| 账簿 | 已上场回执关联的结算单及历史修订 | 试算、实时监控和未决结果均不能记账 |
| 交易明细 | 当前为离线样例或模拟投影 | 尚未证明与独立柜台原始事实同截止一致 |

全范围审计员从方案或更正申请的操作记录查看执行追踪。GET /api/audit/trace 通过 requestId 查询最多 100 项，指令号为持久化 nonce。历史无关联号的记录保留未知。回执记录状态与业务成功分开核对。

## 本地进程

在独立测试库中按[启动说明](../README.md#本地启动)设置环境变量并构建 web/dist。Go 可执行程序的工作目录为 management/server。未配置 MANAGER_MODE 时，API 进程同时负责初始化、后台任务和心跳。本地服务默认监听 127.0.0.1:8080，可用 MANAGER_LOCAL_PORT 指定 1024–65535 之间的本地端口。需要独立模拟进程时参阅[分市场调度](MARKET-SCHEDULE.md)。分进程时使用同一专用管理库，先初始化，再分别启动服务。

```sh
cd management/server
go build -o /tmp/gtrader-manager .
MANAGER_MODE=migrate /tmp/gtrader-manager
MANAGER_MODE=worker /tmp/gtrader-manager
```

在另一个终端设置同一 DATABASE_URL，并按启动说明另行设置管理用户密码。

```sh
cd management/server
MANAGER_MODE=api /tmp/gtrader-manager
```

- migrate 在事务中串行安装和升级表、视图、索引及模拟资料，完成后退出。部署前备份原有管理库，先在单独副本验证升级。回退程序时核对数据库兼容性，保留资金、授权、审计和未决记录。
- API 通过同一管理库维护登录和会话，校验角色、账户、组及字段权限，每 30 秒记录一次本服务采样。管理库第 4 版仅存随机会话凭据的摘要和授权版本，最长八小时。退出、强制下线、角色或数据范围变化与审计同事务生效。HTTP 在下次请求核验，订阅在下次五秒心跳核验。各实例需使用一致的内置用户配置。升级时先停止旧管理 API，检查后台任务，清空恢复副本的 manager_sessions 后再开放管理登录。内置用户轮换时也需撤销既有会话。
- worker 单独执行 Excel 任务、定时日切、运行观测和月度预聚合。Excel 每秒尝试领取一项，报表与日切使用各自的任务循环。任务上下文有截止时间。结算提交只由授权人员明确操作，后台任务不重发任何未知命令。
- 独立模拟平台可按[模拟程序说明](TRADING.md)接入。桥、源目录、交易系统不与 API 共用生命周期。未配置时不开放独立采集与结算。保持单一离线桥及原持久目录，避免为同一模拟日另启重复来源。
- 若上游具备独立运行观测，给 API 和 worker 同时设置 MANAGER_OBSERVATION_DIR 和 MANAGER_OBSERVATION_RUN。前者为含 status.json 的本机只读 telemetry 目录绝对路径，后者为本次运行的唯一名称，例如 sim-20261225-01。未配置时监控显示无来源。每个新运行必须换名。

## Docker Compose

需要 Docker 和 Compose v2。以下命令从仓库根目录执行。三个密码自行生成、相互独立，管理账号密码使用 12–72 字节。仅在可信本机独立模拟环境运行。密码不要写入库内文件、镜像或共享日志。

```bash
cd management/deploy
read -rs -p '数据库密码 ' MANAGER_DB_PASSWORD && echo
read -rs -p '管理员密码 ' MANAGER_ADMIN_PASSWORD && echo
read -rs -p '只读用户密码 ' MANAGER_VIEWER_PASSWORD && echo
export MANAGER_DB_PASSWORD MANAGER_ADMIN_PASSWORD MANAGER_VIEWER_PASSWORD
docker compose config -q
docker compose build api
docker compose up -d --no-build
docker compose ps -a
```

浏览器打开 [本机管理工作台](http://127.0.0.1:8080/)。migrate 应成功退出，db、worker、api 保持运行。可以用 MANAGER_PORT 改变主机端口。Compose 只发布主机回环端口，数据库仅在内部网络使用。停止时用 `docker compose down` 保留数据卷。更改已有数据卷上的数据库密码需另行在 PostgreSQL 中同步。容器默认不挂载交易目录、离线桥和状态文件。

应用容器以非 root 用户运行，文件系统只读，仅 /tmp 允许写临时文件。后台任务容器为工作簿预留最大 1 GiB 的临时文件系统，内存上限为 1.5 GiB。数据库、API 和后台任务异常退出时最多重启三次。仅进程在线或管理端采样正常不能证明后台任务可用。专用容器检查在一次性模拟库上实际提交日报，核对生成状态、行数和下载文件结构。超大工作簿如耗尽内存或临时空间，应缩小筛选区间并核对原任务。当前示例的数据库迁移、API 和 worker 共用一个管理库角色，尚未做数据库级角色拆分。不要作为生产公网服务部署。真实网关、TLS 入口、生产身份源、审计外存、异地灾备与密钥管理均不在此模拟环境。

## 协议与复核

[OpenAPI 3.0](../contracts/openapi.json) 覆盖所有管理 HTTP 操作，包括登录、同源请求头、路径变量、常用筛选、主要命令及下载。它是接口索引，部分复杂请求只声明对象类型。业务字段、枚举、精度和角色组合仍以对应 Go 结构、测试和模块说明为准。TestHTTPContract 比较每个方法、路径与操作编号。gRPC 使用 [offline.proto](../server/bridge/offline.proto)。运行观测的 PostgreSQL 访问代码由 sqlc 1.32.0 生成，管理端其余查询直接使用参数化 pgx，动态查询仅拼接经服务端目录验证的字段。

```sh
cd management/server
sqlc generate
protoc --go_out=. --go_opt=paths=source_relative \
  --go-grpc_out=. --go-grpc_opt=paths=source_relative bridge/offline.proto
git diff -- internal/runtimequery bridge
```

运行观测按 [#474 候选快照](https://github.com/spafee/GTraderPlatform/blob/80adf85c1f8645fb82ee405fcd7356fc721c5b61/schemas/trading-management-v2.schema.json) 的 runtime 子集实现。独立读取每个模拟运行的汇总计数、主写积压、保护状态、订单槽和延迟分布。保留每批最新 120 条不同序号，重复采样不会重置源时间。超过 30 秒、无法核对或同序冲突时只展示已保留的历史。该数据不能证明账户映射、授权、成交、结算或异机接管。逐事件轮转文件使用单独的只读投影，关停的独立模拟可以运行 inspect 核账。

## 容量检查

从 server 目录设置 TEST_DATABASE_URL 指向可创建临时 schema 的独立测试库，再执行以下命令。

```sh
export MANAGER_TEST_BINARY="$(mktemp -d)/manager"
go build -trimpath -ldflags="-s -w" -o "$MANAGER_TEST_BINARY" .
MANAGER_CAPACITY_TEST=1 MANAGER_REPORT_LOAD_TEST=1 go test -v -count=1 -run '^Test(MillionReport|ProcessWorker|ReportStreamVolume)$' .
```

TestMillionReport 生成 10,000 户连续 100 天的独立历史行，核对 4 个月的户数、样本数、权益和盈亏，核对刷新前后的来源版本并逐行比较汇总与预聚合结果，再核对百万行明细首尾两页的日期和账户顺序。查询受服务端 15 秒上下文及 14 秒 SQL 语句上限约束。TestProcessWorker 在临时 schema 运行迁移和单独的 worker 可执行程序，验证实际创建并下载工作簿。TestReportStreamVolume 另生成 25,000 行明细，下载 Excel 后重新打开并核对数据行数。仅托管 Ubuntu Release 容量作业设置 GTRADER_ENFORCE_PERFORMANCE=1，单列提交、原始耗时与行数。当前管理应用无额外的吞吐或分位延迟门槛。协议超时和数据一致性检查适用于所有运行环境。该测试未覆盖并发多租户吞吐、全天持续压力、跨故障域接管或生产交易性能。

## 管理后台接替

同一管理库、同一 schema 的多个 worker 和 settlement 实例按 control、analytics、settlement 三类任务分别竞争 PostgreSQL 会话锁。每条任务通道额外使用一条数据库连接。会话锁必须直连相同的 PostgreSQL 主库，不能使用事务级连接复用代理。管理日志记录取得执行权的通道。主实例正常退出时先取消任务并等候已登记工作收尾，再断开专用连接。备用实例每秒尝试获取锁。失联时仍依靠业务意图、原回执和账户版本防重，不能把管理端选举用于授予交易发送权。

1. 升级前确认管理库版本、未决意图、原交易模拟桥目录和源运行标识，保留原始归档及数据库完整备份。禁止复制后重启两个模拟柜台。
2. 在独立环境演练迁移。按原数据库变更流程在维护窗口切换管理 API、worker 与 settlement，不停止交易。先核对 API、统计、日切和计算进程，再检查原任务。出现未决时保持冻结，只允许授权人员查证原指令。
3. 回退须保证程序与数据库结构版本匹配。只读归档不可用作可运行主库。新旧数据库如果已分叉，停止新增管理指令，保留现场并逐项核对。不能自动重发旧任务。

## 业务归档及恢复演练

仅适用于离线管理库。以与源库相同的 PostgreSQL 主版本及同版管理程序执行。DATABASE_URL 指向专用库，MANAGER_DATA_PROFILE=demo。先在源端设置 MANAGER_ARCHIVE_DIR 为受限目录下全新绝对路径，使用 MANAGER_MODE=snapshot 启动一次。用独立渠道保留 manifest_sha256。输出包含敏感交易资料，目录权限 0700、文件 0600，生产环境另需加密、异地保管和保留策略。过程中断时保留原件，换用新目录，禁止覆盖。

在独立目标库完成空白演练环境准备后，用目标库连接、同一归档目录和受信任的 MANAGER_ARCHIVE_SHA256 运行 MANAGER_MODE=rehearse。程序事务内新建 drill_ 命名空间，逐表校验输入、行数和落库后重新读出的摘要。完成后打印只读命名空间、原始结算、更正条目、缺失回执计数。核对原件和当前主库。缺失数量为零也不代表所有回执都已确认。禁止把恢复结果用于调度或解冻。损坏或不完整输入整批回滚。

业务归档按 archive.go 白名单保存，不含用户、密码、登录态、授权副本、工作簿、交易进程文件或可运行授权。只读副本不恢复索引、外键、任务执行能力或管理员权限。完整管理库灾备仍需独立的 PostgreSQL 全库备份、日志恢复和授权核对。依赖同一数据库的管理接替不覆盖主库丢失、断网双主和异机唯一发送权。

## 跨日持续验证

使用 `python3 management/deploy/soak.py /绝对路径/manager_market_source /受限目录/新路径 smoke` 快速验证。将最后一项改为 24h 启动单独的真实时间离线模拟，标准输出保留状态、累计成交、代号及结算证据。模拟业务日自 2026-12-01 起，起点、12 小时和 24 小时各完成一次独立切换。每分钟核验进度，低频阶段每 600 秒一笔，超过 720 秒无进展失败。仅完整运行且出现 PASS duration_seconds 86400 才计作该项通过。它覆盖一个合成市场，与多市场压力、跨机容灾、正式性能分别验收。

## 独立交易员模拟进程

适用于同一离线测试库的两个服务。先完成迁移并核对环境与交易日。使用同一管理程序、数据库、数据环境和运行来源，分别指定下列进程参数。runtime 须已完成独立核账。空白环境不能开通交易。

| 进程 | 独立参数示例 | 对外入口 |
|---|---|---|
| 管理 API | `MANAGER_MODE=api MANAGER_SEPARATE_TRADER=1 MANAGER_LOCAL_PORT=8080` | 管理登录、账户配置、审批、报表及管理试算 |
| 交易员 | `MANAGER_MODE=trader MANAGER_LOCAL_PORT=8081` | 交易员登录、模拟委托、查撤及资金快照 |

两个进程按原配置提供 MANAGER_MARKET_SOURCE 的绝对路径。交易员进程只监听本机独立端口，不传管理员和查看员密码，不启动后台调度。TLS 入口将以下路径转到交易员进程，其他请求转管理 API。保留请求头、查询参数和管理登录 Cookie，禁用自动重试和缓存。维持交易员端口和 TLS 入口独立运行。未启用分离时保留原合并模式。

- POST /api/trader/login
- POST /api/trader/simulate
- POST /api/trader/orders
- GET /api/mandates/trading-book（管理会话和原有权限要求不变）

交易员首次有效登录固定该交易日的实例。无论合并或分离，其他实例不得另起相同交易日账簿。更新管理 API 时保留交易员进程和原数据库。不得以切库、删绑定或重启交易员进程的方式恢复额度。若账簿进程异常丢失或无有效交接记录，暂停该日模拟，核对原始回执及未决资金；当前不提供自动恢复。仅验证在数据库、交易员进程和原有权限均有效时管理 API 可短暂停止。数据库不可用、权限过期、运行来源未确认时不得兜底放行。此机制不提供跨机主备授权。

在临时测试数据库中运行 `go test -race -count=1 -run '^TestTraderSplitProcess$' .`。设置 TEST_DATABASE_URL 和 MANAGER_MARKET_SOURCE，另可用 MANAGER_TEST_BINARY 指向独立构建的管理程序。测试使用临时数据库模式及独立回环端口，只停止本次测试启动的子进程。


## 计划内交接

仅用于同一交易日、同一管理库、同版离线模拟核心的独立交易员进程。管理 API 单独更新时保留该进程。确需维护模拟进程时，先停止向其分配新请求，正常发送 SIGTERM 并等待退出，确认原实例退出成功及当日已绑定账簿存在交接记录后再启动替代进程。交接期间模拟入口短暂不可用。在役交易进程不参与。

停止时须排空 HTTP 请求，核对所有回执和私有核心退出结果，在管理库写入事件、摘要及独立计数。最多 12288 个事件、4096 行、64 MiB。启动时先占用监听端口，再锁定交接记录，在隔离的内存核心重放并逐笔核对回执和总数。成功后同一事务注销旧会话并删除交接记录。交易员重新登录后先核对原账簿编号、委托及冻结，再继续模拟。

遇到强制退出、超限、超时、缺失或核对失败，保留原账簿绑定和未决占用，人工核查。不得删除绑定、跨日重放或向柜台发送历史指令。交接记录含交易信息，按管理库相同权限保护。该流程不覆盖进程崩溃或异机灾备。
