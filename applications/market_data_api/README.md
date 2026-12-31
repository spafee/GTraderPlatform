# 离线 CTP 行情与交易客户端库

两套库在同一进程里也各自持有会话。沿用原版 CTP 头文件的类、虚函数、结构体、字段和枚举。客户端可分别创建 `CThostFtdcMdApi` 和 `CThostFtdcTraderApi`。本地模拟没有网络传输，另支持[双网关跨机联调](../client_gateway/README.md)，不需要连接实盘或模拟站点，不要输入真实凭据或覆盖已有柜台库。

## 平台与接口

| 环境 | 行情库 | 交易库 | 链接方式 |
| --- | --- | --- | --- |
| Linux x86_64 | `thostmduserapi_se.so` | `thosttraderapi_se.so` | 直接链接 `lib/` 中的目标文件 |
| Windows x64，MSVC | `thostmduserapi_se.dll` | `thosttraderapi_se.dll` | 使用配套 `thostmduserapi_se.lib`、`thosttraderapi_se.lib` |
| Windows x64，LLVM-MinGW | 同上 | 同上 | 使用配套 `libthostmduserapi_se.dll.a`、`libthosttraderapi_se.dll.a` |

必须使用匹配目标架构、SDK 和 C++ ABI 的库。MinGW 和 MSVC 需要分别构建。Windows 客户端定义 `WIN32`、`ISLIB`，导出宏仅在编译对应 DLL 时定义。两个 DLL 放在示例 EXE 所在目录。Linux 从隔离的库目录加载同名库。库名相同不能保证任意旧客户端可直接替换。

提供同一 SDK 的四份原版头文件即可，不需要厂商动态库。开发包不包含这些原始文件。

- `ThostFtdcMdApi.h`、`ThostFtdcTraderApi.h`
- `ThostFtdcUserApiDataType.h`、`ThostFtdcUserApiStruct.h`

## CTP Md 名称对照

标准客户端只需包含 `ThostFtdcMdApi.h`。工厂返回 `CThostFtdcMdApi*`，回调类继承 `CThostFtdcMdSpi`。直接使用 SDK 提供的结构体、字段类型、枚举和常量。模拟回放扩展 `CThostFtdcMdReplay` 单独声明，不增删标准 API 或 SPI 的虚函数。

| 用途 | CThostFtdcMdApi | CThostFtdcMdSpi |
| --- | --- | --- |
| 创建与释放 | `CreateFtdcMdApi`、`GetApiVersion`、`Release`、`Join` | |
| 前置与会话 | `RegisterSpi`、`RegisterFront`、`RegisterNameServer`、`RegisterFensUserInfo`、`Init` | `OnFrontConnected`、`OnFrontDisconnected`、`OnHeartBeatWarning` |
| 登录与登出 | `ReqUserLogin`、`ReqUserLogout`、`GetTradingDay` | `OnRspUserLogin`、`OnRspUserLogout`、`OnRspError` |
| 行情 | `SubscribeMarketData`、`UnSubscribeMarketData` | `OnRspSubMarketData`、`OnRspUnSubMarketData`、`OnRtnDepthMarketData` |
| 询价 | `SubscribeForQuoteRsp`、`UnSubscribeForQuoteRsp` | `OnRspSubForQuoteRsp`、`OnRspUnSubForQuoteRsp`、`OnRtnForQuoteRsp` |
| 组播合约 | `ReqQryMulticastInstrument` | `OnRspQryMulticastInstrument` |

例如，`OnRtnDepthMarketData(CThostFtdcDepthMarketDataField* pDepthMarketData)` 的五档行情直接读取 `InstrumentID`、`ExchangeID`、`LastPrice`、`BidPrice1`、`BidVolume1`、`AskPrice1`、`AskVolume1` 等原字段。订阅应答使用 `CThostFtdcSpecificInstrumentField`，询价推送使用 `CThostFtdcForQuoteRspField`，错误信息使用 `CThostFtdcRspInfoField` 的 `ErrorID` 和 `ErrorMsg`。

| 已核对的 SDK | 行情工厂参数个数 | 10 个结构体的字段总数 | 相比上一行的变化 |
| --- | ---: | ---: | --- |
| 6.7.10 | 3 | 104 | 含保留字段 |
| 6.7.11 | 4 | 106 | 工厂增加 `bIsProductionMode`，`CThostFtdcRspUserLoginField` 增加 `LastLoginTime` 和 `ReserveInfo` |
| 6.7.13 | 4 | 107 | `CThostFtdcReqUserLoginField` 增加 `SMSCode` |

三个版本的 `CThostFtdcDepthMarketDataField` 均有 48 个字段。即使工厂签名相同，登录结构体也可能不同。请用同一版本的 SDK 分别编译库和客户端。仓库的 `md_contract_test.cpp` 在构建 `ctp_md_test` 时直接核对上述方法签名和字段名、类型。字段存在不代表模拟器有对应的真实数据，取值规则见下文。

## 用安装包验证接入

从解压目录运行。将 `SDK` 替换为对应头文件目录。需要支持 C++17 的匹配工具链。Windows 选择与安装包相同的编译器，LLVM-MinGW 请在其工具链环境中使用 Ninja，MSVC 可用 Visual Studio 的 x64 命令行。

```sh
cmake -S examples -B client-build -DGTRADER_CTP_INCLUDE="SDK" -DCMAKE_BUILD_TYPE=Release
cmake --build client-build --config Release
ctest --test-dir client-build -C Release --output-on-failure --no-tests=error
```

`md_client_example.cpp` 演示登录、订阅 TEST99、接收至少两帧、退订和退出。`ctp_client_example.cpp` 演示模拟登录、交易、撤单和查询。两份示例各自只使用对应的标准 API 头文件。

## 从平台源码构建

在仓库根目录运行。独立构建需要 CMake 3.20 以上、Python 3 和 C++20 编译器。每个平台和 SDK 使用单独的构建目录。这里以 Linux 为例。

```sh
cmake -S . -B build-api -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DGTRADER_CTP_CLIENT_ONLY=ON -DGTRADER_CTP_INCLUDE="$SDK"
cmake --build build-api --parallel 2
ctest --test-dir build-api --output-on-failure --no-tests=error
cmake --install build-api --prefix package
```

Windows PowerShell 使用 Visual Studio 2022 x64 时，设置 `$SDK` 后执行以下命令。

```powershell
cmake -S . -B build-win -G "Visual Studio 17 2022" -A x64 -DGTRADER_CTP_CLIENT_ONLY=ON -DGTRADER_CTP_INCLUDE="$SDK" -DBUILD_TESTING=ON
cmake --build build-win --config Release --parallel 2
ctest --test-dir build-win -C Release --output-on-failure --no-tests=error
cmake --install build-win --config Release --prefix package
```

独立构建只编译客户端库、示例、测试和交易所需的内存风控与 OMS。平台完整构建可以分别设置 `GTRADER_MD_API_INCLUDE` 和 `GTRADER_TRADER_API_INCLUDE`，同一目录时可同时验证双库。使用 CMake 目标 `GTrader::MdApi`、`GTrader::TradingApi`。若未提供行情头文件，完整构建保持原有行为。

## 行情使用步骤

1. 调用 `CThostFtdcMdApi::CreateFtdcMdApi()`，以 `RegisterSpi` 注册 `CThostFtdcMdSpi` 子类，通过 `RegisterFront` 指定下表中的地址，再调用 `Init()`。有名字服务器配置时 `RegisterNameServer` 优先。FENS 仅接受下述模拟身份和交易模式。其他地址触发 `OnFrontDisconnected(0x1001)`。
2. 在 `OnFrontConnected` 中提交 `ReqUserLogin`。行情允许经纪商和用户都留空，或使用 `9999`、`10`，密码留空。成功响应后才有交易日。交易接口使用具名测试账户，具体过程见交易示例。
3. 调用 `SubscribeMarketData` 和 `SubscribeForQuoteRsp`。每批 1 到 500 项，按原顺序逐项应答，共用批次号，最后一项标记 `bIsLast`。重复订阅仍有应答，同一合约只产生一路推送。行情、询价独立退订，成功退订后不再派发该合约的对应数据。
4. `ReqQryMulticastInstrument` 可按 `TopicID` 和 `InstrumentID` 查询目录。主题 1，主题 0 和空合约为通配。无匹配时返回空末包，不连接组播网络。
5. `ReqUserLogout` 清除订阅。退出前调用 `RegisterSpi(nullptr)` 并调用一次 `Release()`。回调中允许提交后续请求。不要在回调里阻塞等待后续回调或调用 `Join()`。从另一个线程调用 `Join()` 可等待接口线程结束。

| 地址 | 数据来源 |
| --- | --- |
| `sim://offline` | 首次订阅应答后立即发首帧。存在订阅时每约 500 毫秒推进模拟时钟，生成五档报价或模拟询价 |
| `sim://replay` | 没有自动行情。由测试程序显式输入原始 CTP 快照、询价、心跳告警、错误或断线事件 |

远程模式可用 gt:// 回环地址订退五档，详见双网关说明。以上 sim:// 模式只读取本机合成数据。保留原始工厂参数签名，流文件目录、UDP、组播和生产标志都不会启用文件落盘或真实连接。

## 字段与联调

模拟交易日和业务日均为 `20261229`，交易所为 `SIM`。目录有 `TEST99`、`TEST98`、`TEST99-C-100`、`TEST-SPD`。模拟基准价分别为 100、90、8、10，最小变动价位和乘数均为 1。这里的报价不代表交易权限。普通交易接口只接受 TEST99 开仓。自动行情是一组独立测试输入，不跟随交易实例的报单改变。

| 推送字段 | 来源和单位 |
| --- | --- |
| `TradingDay`、`ActionDay`、`UpdateTime`、`UpdateMillisec` | 模拟时钟从 09:00:00.000 开始，每帧推进 500 毫秒，到当日最后一帧停止 |
| `BidPrice1…5`、`AskPrice1…5`、各档数量 | 合成五档快照，买价递减、卖价递增，数量为手 |
| `LastPrice`、`Volume`、`Turnover`、`AveragePrice` | 每帧模拟成交 1 手，累计成交量和金额按合约计算，均价为金额除以手数 |
| `OpenInterest` | 模拟市场持仓量，与登录账户的投资者持仓分开 |
| 昨结、昨收、今结、收盘、涨跌停、Delta 和价格带 | 自动行情没有这些依据，使用 `DBL_MAX` |
| `ForQuoteSysID`、`ForQuoteTime` | 独立询价通知，不会生成交易指令 |

要核对交易核心自己的盘口，可参照仓库中的 `applications/market_data_api/md_trader_test.cpp`。先在回放模式登录并订阅，通过 `dynamic_cast<CThostFtdcMdReplay*>(md)` 取得扩展。复制 `OnRspQryDepthMarketData` 的数据并调用 `ReplayRtnDepthMarketData`，核心返回的有效值和缺失值都按原快照送出。扩展同样支持 `ReplayRtnForQuoteRsp`、`ReplayHeartBeatWarning`、`ReplayRspError` 和 `ReplayFrontDisconnected`。断线清空登录和订阅，回报重新连接后由调用者重新登录和订阅。不会发送交易指令。

请求返回 0 仅表示进入队列。行情同步返回 -1 表示未就绪或参数无效，-2 表示 128 个待处理请求已满，-4 表示当前模式不接受回放。异步应答中的 9001、9002、9003、9004 分别表示未登录、重复登录、模拟身份错误和未知合约。回放的交易日、交易所及合约需匹配，分发时须处于登录且已订阅状态。

回调参数只在调用期间有效。跨线程保存前复制，不能跨库释放内存。静态链接独立 C++ 运行库的客户端应使用普通同步通知，避免在 DLL 工作线程中使用依赖 EXE 线程退出钩子的 `set_value_at_thread_exit`。需要这类钩子时，库和应用应使用同一套共享 C++ 运行库。
