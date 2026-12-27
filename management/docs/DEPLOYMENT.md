# 部署与验收

[组合账簿、多市场结算与持仓调整](PORTFOLIO.md)

[结算更正、历史追溯与重新上场](SETTLEMENT-REVISIONS.md)

## 数据环境与回退

首次建库在同一事务中记录 manager_installation 的环境和结构版本 3（迁移兼容版本 1、2）。默认 empty 只允许 MANAGER_MODE=migrate，不启动模拟 API 或后台任务。它不创建样例账户、交易、资金、行情和交易日期。演示部署的迁移、API、worker、settlement 必须各自设置 MANAGER_DATA_PROFILE=demo。Compose 已显式选择 demo。不得将演示配置指向业务数据库。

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

运行观测按 [#474 候选快照](https://github.com/spafee/GTraderPlatform/blob/80adf85c1f8645fb82ee405fcd7356fc721c5b61/schemas/trading-management-v2.schema.json) 的 runtime 子集实现。独立读取每个模拟运行的汇总计数、主写积压、保护状态、订单槽和延迟分布。保留每批最新 120 条不同序号，重复采样不会重置源时间。超过 30 秒、无法核对或同序冲突时只展示已保留的历史。该数据不能证明账户映射、授权、成交、结算或异机接管。当前未导入该候选的逐事件轮转文件。

## 容量检查

从 server 目录设置 TEST_DATABASE_URL 指向可创建临时 schema 的独立测试库，再执行以下命令。

```sh
export MANAGER_TEST_BINARY="$(mktemp -d)/manager"
go build -trimpath -ldflags="-s -w" -o "$MANAGER_TEST_BINARY" .
MANAGER_CAPACITY_TEST=1 MANAGER_REPORT_LOAD_TEST=1 go test -v -count=1 -run '^Test(MillionReport|ProcessWorker|ReportStreamVolume)$' .
```

TestMillionReport 生成 10,000 户连续 100 天的独立历史行，核对 4 个月的户数、样本数、权益和盈亏，核对刷新前后的来源版本并逐行比较汇总与预聚合结果，再核对百万行明细首尾两页的日期和账户顺序。查询受服务端 15 秒上下文及 14 秒 SQL 语句上限约束。TestProcessWorker 在临时 schema 运行迁移和单独的 worker 可执行程序，验证实际创建并下载工作簿。TestReportStreamVolume 另生成 25,000 行明细，下载 Excel 后重新打开并核对数据行数。仅托管 Ubuntu Release 容量作业设置 GTRADER_ENFORCE_PERFORMANCE=1，单列提交、原始耗时与行数。当前管理应用无额外的吞吐或分位延迟门槛。协议超时和数据一致性检查适用于所有运行环境。该测试未覆盖并发多租户吞吐、全天持续压力、跨故障域接管或生产交易性能。
