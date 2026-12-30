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
