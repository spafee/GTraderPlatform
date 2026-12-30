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
