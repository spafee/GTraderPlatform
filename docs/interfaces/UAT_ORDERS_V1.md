# UAT 1.0 双柜台报撤核对

关联 [#337](https://github.com/spafee/GTraderPlatform/issues/337)。易盛方向转换依赖 [#601](https://github.com/spafee/GTraderPlatform/pull/601)。本用例把 C++17 客户端、平台风控和 OMS、两个离线柜台、管理端只读命令与浏览器核对页接到同一批次。它只链接本项目的兼容库，读取原厂声明，不加载厂商交易库，不使用真实账户。桌面客户端、外部测试站点、正式业务入账和 #399 的物理接管均需独立验收。

## 复现

在仓库根目录运行，需 CMake、C++20 编译器、Python 3、Go 1.26。用同一套 CTP 头编译客户端与柜台协议。可以直接指定已核实的本地 SDK 目录，或像 CI 一样使用以下固定版本。只有准备头文件的步骤需要网络。不要把头文件加入仓库。

```sh
set -eu
work=$(mktemp -d)
sdk=$(python3 -B tools/fetch_counter_headers.py "$work")
cmake -S . -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DGTRADER_CTP_INCLUDE="$sdk/ctp" -DGTRADER_TAP_INCLUDE="$sdk/tap"
cmake --build "$work/build" --parallel 2 --target uat_orders
ctest --test-dir "$work/build" -R '^uat_orders$' --no-tests=error --output-on-failure
run=offline-001
"$work/build/uat_orders" "$work/$run" "$run"
cd management/server
export GOPROXY=off GOTOOLCHAIN=local
go test -count=1 ./cmd/uat-orders
go run ./cmd/uat-orders "$work/$run" "$run" > "$work/report.html"
printf '%s\n' "$work/report.html"
```

用新的批次目录运行，重复指定已有目录会失败。客户端和库必须在同一构建树、同版本声明及同一提交下重新编译。切换接口时不能让旧二进制加载新库。

## 一笔订单如何核验

1. [C++17 客户端](../../tests/uat/client.cpp)通过显式工厂注入一个独立模拟前置，注册 `sim://uat` 和私有流。常规 CTP 工厂不识别该地址。只有普通登录、报单、撤单和查询原单可用，客户端密码不进入模拟前置。订阅、请求队列、私有序号及回调沿用兼容库。每个前置只对应一个实例，由调用者持有直至工作线程退出。
2. [离线场景](../../tests/uat/session.cpp)对每家柜台分别建立独立资金域。模拟交易日为 20241128。SHFE rb2501 和 CME ES2412 各有一笔一手限价买开，价格固定为 100 跳。两个会话故意使用相同报单引用。该场景限定了方向、数量与价格，只允许与预配置的单一策略分区一致的请求。错误用户、未登录报单、两手、重复单、错误系统号撤单和结算确认都不得产生额外外发。
3. CTP 的[结算查询与资金证明](CTP_UAT_V1.md)使用同一模拟会话。易盛在零仓位、显式开平意图和 N 模式下转换成不区分开平的原生委托。行情用户单独配置。测试保留行情交易日、币种和交易状态三个空字段，核对交易日历和品种资料，并提供[单笔模拟状态证明](TAP_UAT_QUOTE_V1.md)。没有这样的独立合约状态时必须拒绝。模拟柜台只按脚本返回已报与已撤，不模拟盘口撮合，价格与合约均不可用于真实下单。
4. 全内存预留和提交产生原生委托。柜台使用该请求返回系统号，客户端从回报取原单标识发起撤单。平台核验原生撤单与回报，客户端再查询同一委托。零成交，未关闭迟到成交窗口的预占继续冻结。没有盲重发或自动平仓。
5. 交易期间使用异步归档。请求循环结束后，在所有者线程取得归档边界，校验柜台事件与业务回演。平台记录来自重新读取的封存事件，客户端记录来自私有回调，柜台记录来自原生模拟回报。三份 TSV 只在停写后生成。[管理端命令](../../management/server/cmd/uat-orders/README.md)独立读取三份记录，按批次、柜台、交易日、合约、报单引用、系统号、方向、价量、状态与成交量逐项比较。文件未签名，同一模拟进程中的三路观测不能证明三台独立设备、在线报单或真实资金变化。

## 管理端浏览器核对

按[管理工作台配置](../../management/server/cmd/uat-orders/README.md#管理工作台)指定只读目录和批次。管理员在「交易查询 → UAT 报撤核对」查看同笔订单。默认关闭，普通查询用户无权访问。离线双柜台记录与单独授权取得的外部模拟单柜台记录分开读取。后者每份只接受一笔先已报后已撤的零成交记录。系统号前导空格参与比较。文件未签名，页面只能验证三方记录一致性，不能据此入账、解冻或发单。

## 外部联调的独立验收条件

- CTP 在指定 SimNow 会话接入真实查询回调，验证响应完整性、当日确认状态和账户归属。此用例不发结算确认。
- 易盛需确认测试用户和授权码对应站点，获取实际合约的独立交易状态，核实状态变更、时钟和失效规则。不能把行情 NUL 当作连续交易。
- 管理端须以本轮原始记录核对原生标识和业务状态。只读核对没有写权限，也不改变 [#599](https://github.com/spafee/GTraderPlatform/issues/599) 的验收状态。
- 实际报撤需要独立授权、单据限额与未决处理。先前单独原生探针的报撤不计入全链路验收。性能沿用 GitHub 托管 Ubuntu Release 标准。

## Qt 离线报撤和管理端自动核对

在同一台机器的两个进程中运行。[Qt 窗口](../../applications/uat_qt/window.cpp)通过专用子进程调用 [C++17 兼容客户端](../../tests/uat/interactive.cpp)。管理服务只读 Qt 提供的本机 Unix 套接字，不从浏览器接收目录、批次或交易指令。该功能只在测试构建中存在。每个进程只接一家合成柜台，不加载外部交易库。

沿用上文的 work 与 sdk，另需 Qt 6 Widgets、Network、Test 和独立测试管理服务所需环境。

```sh
cmake -S . -B "$work/build" -DGTRADER_TAP_TERMINAL=ON
cmake --build "$work/build" --parallel 2 --target gtrader_uat_qt gtrader_uat_qt_test
ctest --test-dir "$work/build" --no-tests=error --output-on-failure -R '^uat_(orders|qt)$'
(
  cd management/server
  GTRADER_UAT_BUILD="$work/build" go test -tags uatqt -count=1 -run '^TestQtOrderMirror$' .
)
export MANAGER_UAT_RUN=desk-001 MANAGER_UAT_SOURCE=qt MANAGER_UAT_VENDOR=TAP
export MANAGER_UAT_DIR="$(mktemp -d /tmp/gtrader.XXXXXXXX)/desk"
"$work/build/gtrader_uat_qt" "$MANAGER_UAT_DIR" "$MANAGER_UAT_RUN" "$MANAGER_UAT_VENDOR" &
```

带 `uatqt` 的测试通过离屏 Qt 窗口分别点击 CTP 和易盛的模拟报单、撤单。在允许下一次点击前，管理端处理函数通过同一本机套接字读取快照，核对三方原始字段、已撤前缀与零成交。另验易盛缺状态时两个按钮均禁用且管理端为 BLOCKED，窗口退出后读取返回 409，不能显示旧订单。该测试不启动 HTTP 监听、不依赖数据库，不覆盖登录权限、浏览器渲染或外部柜台。执行前需准备好管理服务的 Go 依赖。

另可在本机用浏览器贯通核验。在项目根目录使用上述绝对路径 `work`，先按[管理端测试说明](../../management/README.md)构建管理前端、准备 Playwright 浏览器和独立的 PostgreSQL 测试库，设置 `TEST_DATABASE_URL`。已有 Chrome 时可指定 `MANAGER_CHROME`。以下命令限定本机单个浏览器测试文件，不适用于 CI。无需手动启动 Qt 窗口或管理端。

```sh
(
  cd management/server
  GTRADER_UAT_BUILD="$work/build" MANAGER_BROWSER_TESTS=1 \
    go test -tags uatqt -count=1 -v -run '^TestQtOrderBrowser$' .
)
```

每个场景独立启动离屏 Qt、本机回环 HTTP 服务和临时数据库 schema。普通查看者不能访问核对入口。管理员打开一次弹窗，测试通过本地同步文件逐步放行 Qt 点击，等待页面自动刷新，逐行核对三方的已报、已撤、系统号、报单引用及零成交。易盛缺状态场景预先指定为禁止报单，须显示空订单和拦截原因。窗口退出后三个场景皆须返回 409 且页面清除旧记录。浏览器不通过管理接口发交易指令，测试不连接外部柜台。

在同一 shell 继承上述四个环境变量，按[管理端说明](../../management/server/cmd/uat-orders/README.md#管理工作台)启动已配置的隔离管理服务。Qt 创建新目录并限定当前用户访问，使用短路径以适配 Unix 套接字长度。切换柜台、批次或重测时使用新目录，重启测试管理服务。CTP 将 vendor 改为 CTP。易盛缺少状态的反例在 TAP 命令最后追加 `--missing-state`，平台拒绝预占，Qt 两个按钮均禁用。

1. 管理员进入「交易查询 → UAT 报撤核对」。本地 Qt 登录期间显示“等待平台登录”，只有收到就绪信号后才显示“等待 Qt 报单”。若易盛合约状态缺失，直接显示未预占并禁止报单。查看角色没有入口，直接读接口返回 403。
2. 点击 Qt「模拟报单」。客户端按固定合约买开一手，限价 100 跳。平台按现有订阅、逐笔状态、风控和 OMS 路径处理。兼容层私有回报、异步归档队列已接收的平台事件和模拟柜台原生通知分别取值。主线程按 SPI 完成信号读取内存副本，交易线程不写界面、不等待管理员。
3. 管理端在撤单前核对 WORKING 和三方原始标识。此时无终态。点击 Qt「撤销原单」，只能使用原报单引用、系统号、前置与会话。未取得回报的撤单申请保持待确认。终态需要原单查询和封存回演一致。TAP 为 ES2412 / T042，CTP 为 rb2501 / C042，报单引用都为 000042。
4. 工作台打开时每个成功响应后 500 毫秒再读一次。每次都读取当前会话全量前缀，快速撤单或中途打开也能看到已报和已撤。仅接收约定的三行或六行，缺行、跨批、标识变化、阶段回退、断线与超时清除结果。重连需明确点击重新核对。关闭窗口不补发任何指令。

仅本地离线来源 `qt` 允许 `UAT1` 的 `STARTING` 帧。启动时只发送首行，不附订单。首次就绪或拦截后不可回退到启动阶段。旧版管理端会拒绝未知阶段，联调时先更新管理端。

本机数据为未签名的离线观察值，不能确认外部柜台身份、结算、入账或释放预占。固定 TSV 核对仍独立工作。已报的即时观察不代表已完成归档。测试进程可用 Qt Test 在离屏平台驱动真实按钮，和 Chrome 测试通过单独的本地测试屏障协调，普通窗口不读取任何屏障文件。

### Qt 历史回放和模拟站点只读观察

历史回放使用显式入口。示例使用已脱敏的离线测试记录。将 `EVIDENCE` 指向只含同一批次、同一柜台的三份完整 TSV 的目录。

```sh
export MANAGER_UAT_RUN=replay-check MANAGER_UAT_VENDOR=CTP MANAGER_UAT_SOURCE=qt-replay
export MANAGER_UAT_DIR="$(mktemp -d /tmp/uat.XXXXXXXX)/session"
build/gtrader_uat_qt "$MANAGER_UAT_DIR" "$MANAGER_UAT_RUN" "$MANAGER_UAT_VENDOR" --replay "$EVIDENCE"
```

按上节说明将四个环境变量传给隔离管理服务。Qt 先完整读取 client.tsv、platform.tsv、counter.tsv。每份必须依序包含一条 WORKING 和一条 CANCELED，限价买一手、零成交。三方身份字段和两次回报必须逐字节对应。点击两次回放按钮依次展示已报和已撤，管理端标明历史来源。该入口没有柜台连接、报单或撤单功能。回放展示时刻不能用于衡量原始链路延迟。

| 固定来源 | 本机只读帧首列 | 允许阶段 |
| --- | --- | --- |
| `qt` | `UAT1` | 原离线模拟流程 |
| `qt-replay` | `UAT1REPLAY` | WAITING、WORKING、CANCELED |
| `qt-simulator` | `UAT1SIM` | WAITING、BLOCKED、INSERTING、WORKING、CANCELING、CANCELED |

后两种来源沿用单柜台 simulator 的编号约束。ref 为 1 至 12 位数字，sys 总长 1 至 20，允许前导 ASCII 空格和其后的 ASCII 字母数字。不能删去前导空格。帧首行其余三列为批次、柜台、阶段。前三种无订单阶段 WAITING、BLOCKED、INSERTING 只有首行。WORKING、CANCELING 依次附上 client、platform、counter 的三条 WORKING，CANCELED 再追加三条 CANCELED。每行以 LF 结束。BLOCKED 只允许在尚未报单时出现，此后不可回退或转入报单。

`qt-simulator` 只读取另行部署的隔离观察程序，不在仓库内启动外部连接。必须固定来源，禁止用回放数据代替当前会话。行情可用、登录成功、存在合约或查询完成均不足以确认合约连续交易。缺少可核实状态时观察程序须拦截并报告 BLOCKED。管理端只读，不能通过套接字放行、重发、解冻或改变柜台状态。所有本机帧均未签名，不能单独证明柜台身份或真实发单。
