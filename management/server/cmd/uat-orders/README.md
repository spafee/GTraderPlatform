# UAT 1.0 管理端报撤核对

本命令只读客户端、交易平台和模拟柜台各自完成的本地快照。它不启动管理服务，不访问网络、数据库或账户，也不触发报单、撤单、授权或解冻。仅适用于本地离线模拟。

在 `management/server` 下使用本机 Go 1.26 工具链。将 `dir` 指向本次停写后的目录，`run` 设为本次模拟时独立指定的批次。输出路径须与输入文件分开。

```sh
export GOPROXY=off GOTOOLCHAIN=local
go test -count=1 ./cmd/uat-orders
go run ./cmd/uat-orders "$dir" "$run" > "$dir/report.html"
```

成功后可直接打开 `report.html`。每笔订单显示三方共同的价量与标识，以及各自的报撤状态和原始行号。输入错误时命令向标准错误报告首处异常，退出码非零，标准输出为空。Shell 的重定向仍会创建或清空目标文件，应检查退出码。

也可用 `go run ./cmd/uat-orders "$dir"` 检查文件内的共同批次。该模式无法识别整体错批，页面会注明未指定预期批次。

## 输入约定

三个文件的文件名和 `source` 分别是 `client.tsv` 与 `client`、`platform.tsv` 与 `platform`、`counter.tsv` 与 `counter`。每份是最多 1024 字节的普通文件，禁止符号链接。表头与四行数据用单个制表符分列，每行以 LF 结束，无 BOM、引号或空行。

```tsv
source	run	vendor	day	symbol	ref	sys	side	price_ticks	lots	state	filled
```

- `run` 在全部记录中相同，限 1–32 个 ASCII 字母、数字、下划线或短横线。
- `vendor` 为 CTP 或 TAP。每家一笔，按文件顺序先 WORKING 后 CANCELED，每个状态恰好一次。两家记录允许交错，可复用报单引用和柜台系统号。
- `day` 为有效公历日期 YYYYMMDD。`symbol` 限 1–24 个 ASCII 字母或数字，`ref` 为六位数字，`sys` 限 1–12 个 ASCII 字母或数字。
- 本场景只接受 `side=BUY`、`lots=1`、`filled=0`。`price_ticks` 为十进制正整数，取值 1 至 9223372036854775807，无符号、无前导零。
- 同一柜台在两次状态和三个来源中的批次、交易日、合约、报单引用、系统号、方向、价格、手数和成交量须一致。

输入应来自可信的已停写目录。核对可发现重复行、顺序错误、混单或三方矛盾。无真实性签名，无准入权。即使指定批次，也无法排除三方同时被伪造或同批完整文件被重放。静态报告不能证明真实柜台执行、管理服务接入或异机恢复。

## 管理工作台

管理服务与本命令共用三方比对逻辑。本命令仍仅支持双柜台离线文件。管理服务启动时固定一个独立批次。核对逻辑按需重读三份停写文件，不读取柜台凭据，不连接柜台，不写业务账簿。TSV 没有账户字段，无法据此确认账户归属、授权范围或资金变动。核对结果不触发入账、撤单、解冻或重发。

先按[管理端本地启动](../../../README.md#本地启动)构建前端、准备独立管理库和管理登录环境。以下示例在 `management/server` 下替换原启动命令。使用新的服务实例和未占用端口，目录必须是独立、可信、停写的绝对路径。三份 TSV 请放在静态资源目录之外，管理服务仅需读取权限。

```sh
MANAGER_UAT_DIR="$dir" MANAGER_UAT_RUN="$run" MANAGER_UAT_SOURCE=offline \
  MANAGER_LOCAL_PORT=18081 go run .
```

浏览器访问 [交易查询](http://127.0.0.1:18081/#/trading)，管理员登录后打开「UAT 报撤核对」。若登录后回到总览，点击「交易查询」。每次打开或重新核对都会读取指定批次。查询失败时清除先前结果。时间是服务端核对时间，交易日来自文件。

| 服务端配置 | 接受的记录 |
| --- | --- |
| 四项全部为空 | 默认禁用，管理员无入口 |
| 指定独立目录、批次、`MANAGER_UAT_SOURCE=qt` 和 `MANAGER_UAT_VENDOR=CTP` 或 `TAP` | [Qt 离线模拟](../../../../docs/interfaces/UAT_ORDERS_V1.md#qt-离线报撤和管理端自动核对)。从本机 orders.sock 自动核对已报、撤单待确认和已撤，断线清除。仅管理服务启用，命令行仍按固定批次工作 |
| 指定 `MANAGER_UAT_DIR`、`MANAGER_UAT_RUN`，`MANAGER_UAT_SOURCE` 留空或为 `offline`，`MANAGER_UAT_VENDOR` 留空 | 上述双柜台四行协议 |
| 固定独立目录、批次和单一柜台，指定 `MANAGER_UAT_SOURCE=qt-replay` 或 `qt-simulator` | [Qt 历史回放和模拟站点只读观察](../../../../docs/interfaces/UAT_ORDERS_V1.md#qt-历史回放和模拟站点只读观察)。仅服务端使用。不同来源的帧不可混用，回放不会连接柜台，缺少状态时禁止报单 |
| 另经授权核对外部模拟站点记录，指定目录、批次、`MANAGER_UAT_SOURCE=simulator` 和 `MANAGER_UAT_VENDOR=CTP` 或 `TAP` | 每个文件只含指定柜台一笔两行，先 WORKING 后 CANCELED。ref 为 1–12 位数字。sys 总长 1–20，可有前导 ASCII 空格，其余为一个或多个 ASCII 字母或数字。逐字节比对并保留前导空格。其他规则不变 |

其他组合拒绝启动。禁止跨来源、跨柜台拼接文件。来源由服务端配置声明，三份未签名记录即使一致也不能排除伪造、错标或重放。外部模拟文件读取权限不提供外部报撤权限。

仅内置管理员可用 `GET /api/uat/orders`。接口不接受查询参数和请求体，不允许选择批次、柜台或路径。未登录返回 401，无权限返回 403，未启用返回 404，文件不可读、错批、缺行或不一致返回 409。成功响应带有 `readOnly=true` 和 `signed=false`，按柜台返回三个来源的原始标识、十进制字符串、状态与行号。

在已配置专用 `TEST_DATABASE_URL` 且装好 Playwright 浏览器后，可用以下命令验证。浏览器测试会创建临时数据库模式并启动回环服务。最后一条为本机指定文件的定向验收。

```sh
go test -count=1 ./cmd/uat-orders
go test -count=1 -run '^(TestUAT.*|TestHTTPContract)$' .
MANAGER_UAT_DIR="$dir" MANAGER_UAT_RUN="$run" MANAGER_UAT_SOURCE=offline \
  MANAGER_BROWSER_TESTS=1 MANAGER_E2E_FILE=uat-orders.spec.ts \
  go test -count=1 -v -run '^TestBrowser$' .
```
