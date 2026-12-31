# GTrader 下单测试台

使用 [Trading API](../trading_api/README.md)、[CTP Md 行情接口](../market_data_api/README.md) 和内存交易核心做本地模拟或[双网关跨机联调](../client_gateway/README.md)。默认在进程内模拟。设置 GTRADER_TRADE_PORT 和 GTRADER_MD_PORT 后通过独立网关接入。启动不登录、不发单。只使用模拟账号，不要输入真实口令。

## 看行情与切换合约

使用模拟经纪商 `9999`、资金账号 `10`，密码留空。点击“登录”，交易登录成功后自动订阅合约框中的合约，默认为 `SIM / TEST99`。盘口从上到下是卖五到卖一、最新价和累计成交量、买一到买五。右侧手数底色按当前十档中的最大挂量等比例显示。

- “模拟行情”由 MdApi 每约 500 毫秒推送一帧。行情独立生成，委托成交和账户盈亏由交易核心决定。
- “核心盘口”按当前撮合模式每约 500 毫秒查询一次交易核心，通过行情接口回放快照。只展示核心实际返回的挂量和成交。报价不足五档时空档显示 `—`，无成交时最新价为 `—`、总量为 `0`。核心返回固定模拟时间，同一时间戳的挂量仍可变化。
- 合约框提供 `TEST99`、`TEST98`、`TEST99-C-100` 和 `TEST-SPD`。已订阅时换约会清空旧盘口，退订旧合约，再订阅新合约。手动“退订”后切换合约或来源保持未订阅，点击“订阅”才恢复。退出登录释放行情会话，重登按当前选择重新订阅。
- 只有 `TEST99` 支持开仓，其他合约只看行情。换约不改委托价、手数或已选委托。撤单目标仍是当日委托表中选中的原单。行情不会自动触发交易。
- 未收到首帧或连续 3 秒没有有效行情时不显示旧价格。连接或订退错误可悬停查看原因并点击“订阅”重试。

## 快速试一笔

1. 保留“每单成交一手”，使用经纪商 `9999`、资金账号 `10`，密码留空。点击“登录”。首次登录会看到可用资金 1,000,000.00 元。
2. 保留 `SIM / TEST99`、价格 100、数量 2 手，点击“买开”。委托应为部分成交，成交 1 手，可撤 1 手。无需刷新即可看到多仓 1 手、占用保证金 1,000.00 元、冻结 1,001.00 元和可用资金 997,998.00 元。
3. 在“当日成交”用委托号核对成交记录。回到“当日委托”，选中原单再点“撤单”。收到“已撤单”后可撤量归零，成交记录和多仓仍在。核心保留迟到成交风险预占，未决余量继续冻结。
4. 把价格改为 105，数量改为 1 手，点击“卖开”。应新增一笔全部成交的委托和一手空仓。多空分列，持仓盈亏合计 5.00 元。
5. 点击“刷新查询”，核对委托、成交、持仓和资金。重复刷新不会累加。点击右下角“操作日志”可核对最近 200 条本机操作及回报。表内交易日和时间来自模拟前置，日志时间取自本机。

## 核对核心挂量

新启动程序，选“仅挂单”和“核心盘口”，登录后保留 `TEST99`。用不同价格挂单可观察买价从高到低、卖价从低到高的五档排序。以 99 买开 1 手，再以 99 买开 4 手，买一应合计 5 手。选中第二笔撤单后买一应回到 1 手。随后退订，行情应清空，委托、持仓和资金仍可查询。

## 切换测试场景

| 撮合模式 | 内置前置 | 适用场景 |
| --- | --- | --- |
| 每单成交一手 | `sim://partial` | 每笔受理后按委托价成交一手，其余挂单。可验证全成交、部分成交、撤余量和双向持仓 |
| 仅挂单 | `sim://offline` | 受理后只挂单。可验证撤单、资金冻结、超限拒单和空成交查询 |

退出登录后可换模式。两种模式各自持有一个 API 实例，委托编号、余额、持仓独立。同一进程中重登原模式会查询原账簿。本地模式关闭程序会销毁两套模拟账簿，重新启动后可从初始状态重测。

普通报单仅支持投机、当日有效的限价买开和卖开，价格为 1 到 10 亿的整数，单笔 1 到 100 手。账户有 100 手预占上限，剩余可用额度以核心回报为准。仅挂单模式下先报 100 手，同向再报 1 手可观察拒单码 `9006`。本程序没有平仓、外部柜台、多用户并发写同一账户或实盘功能。

## 构建

从仓库根目录执行。需要项目的 C++20 工具链、CMake、Python 3 和 Qt 6.2 以上的 Widgets、Test。客户端自身用 C++17。设置 `SDK` 为包含原始 `ThostFtdcTraderApi.h`、`ThostFtdcMdApi.h`、`ThostFtdcUserApiStruct.h`、`ThostFtdcUserApiDataType.h` 的目录，`QT_PREFIX` 指向 Qt 安装前缀。不同版 SDK 使用独立构建目录。只读取头文件，链接项目自建的 `GTrader::TradingApi` 与 `GTrader::MdApi`，不要混用同名的厂商库。

```sh
build="$HOME/Library/Caches/GTraderPlatform/desk-front/Release-build"
cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DCMAKE_PREFIX_PATH="$QT_PREFIX" -DGTRADER_TRADER_API_INCLUDE="$SDK" \
  -DGTRADER_ORDER_CLIENT=ON
cmake --build "$build" --target gtrader_order_client order_client_test market_session_test order_gateway_test gateway_md_batch_test trading_api_tests market_data_api_tests --parallel 3
ctest --test-dir "$build" -R '^(order_client(_market_session|_gateways)?$|gateway_md_batch$|ctp_|gtrader_trading_api$)' --output-on-failure --no-tests=error
```

也可在单独目录使用 `-DGTRADER_CTP_CLIENT_ONLY=ON -DGTRADER_CTP_INCLUDE="$SDK" -DGTRADER_ORDER_CLIENT=ON` 只构建客户端与所需的交易核心。此时执行文件在构建目录的 `bin` 下。两套 API 使用同一 SDK 目录。

按上述完整构建命令，macOS 可运行 `open "$build/applications/order_client/GTraderDesk.app"`。Linux 在桌面会话运行 `"$build/applications/order_client/GTraderDesk"`。直接运行构建目录中的程序时请保留同一构建目录的动态库。客户端开关默认关闭，普通平台构建不需要额外安装 Qt 或配置 SDK。

## 联调机制

- `MarketSession` 独立登录行情。SPI 复制快照并排队到 Qt 主线程。订退请求逐项应答，按当前会话、交易日、交易所和目标合约过滤迟到帧。远程时两种报价均由行情网关推送。进程内模拟模式使用 `sim://offline`，核心模式将 `ReqQryDepthMarketData` 返回的快照送入 `sim://replay`。面板只读取 `OnRtnDepthMarketData` 的回调值。
- `TradingSession` 在 `Init` 前订阅私有流 QUICK。登录成功后从 `MaxOrderRef` 继续编号。查询按请求号和末包汇总，四组结果全部成功后才开放报撤单。空末包清空相应列表，查询失败保留上次数据并暂停交易。
- SPI 继承 `CThostFtdcTraderSpiEx`。在回调中复制数据，再排队交给 Qt 主线程。委托按委托号、成交按成交号、持仓按合约和方向覆盖更新。资金来自 `OnRtnTradingAccount`，持仓来自 `OnRtnInvestorPosition`。冻结资金由冻结保证金、冻结手续费和冻结现金相加，缺值显示为破折号。
- 同一时刻只发起一次报单或撤单。撤单使用原委托的交易所、系统单号及委托号，新增委托不会改变已选择的撤单目标。超时不重发，待查询核对。核心若报告账户冻结，只允许查询和退出。
- `order_client` 测试通过 Qt 的 offscreen 插件操作真实窗口控件，调用本仓库离线 API。可设置 `GTRADER_ORDER_SHOTS` 为输出目录保存窗口截图。
