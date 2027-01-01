# CTP 和境外易盛模拟环境只读联调

该目录是与交易程序独立的单进程检查工具，不加入默认 CMake、CI 或生产路由。每次仅对一个已核实的模拟站点执行一次检查，禁止使用实盘站点、实盘身份、强制改密或结算确认。命令行开关表明调用方的选择，不能独立鉴定远端是否为模拟环境。调用方须用本机可信资料独立核对站点、账户归属和获授权的测试时段，按模拟站点白名单取值。

以下是原有的连接和查询检查。实际订阅、推送及统一接口回读见[统一行情接口](#统一行情接口)。

| 目标 | 完成条件 |
|---|---|
| CTP 交易 | 连接、认证、登录、查询资金及持仓。请求编号与身份必须一致。持仓可空 |
| CTP 行情 | 连接、登录。单一待完成行情登录可接受请求号零，已返回身份不能冲突。未验证合约订阅和逐笔行情 |
| 易盛外盘交易 | 连接登录并就绪，查询唯一资金账号，按该账号查询资金、持仓。会话号与资金账号必须匹配。持仓可空 |
| 易盛外盘行情 | 登录并就绪，查询品种列表并收到至少一条有效记录。不订阅行情 |

易盛行情逐行核对品种身份。交易所编码和品种编号须在 SDK 字段内以空字符结束，不能为空、纯空格或含控制字符。品种类型须为当前 TapQuote 头文件定义的具体类型。任一行身份无效则整次检查失败。允许在有效记录后收到同会话的空末包。检查不验证价格、合约乘数或其他经济参数。

工具只报告状态、数字错误码和返回行数。行数不能用作余额、手数或核账结论。缺失资金记录、登录后断开、身份不一致、需二次认证、未获授权及超时均不算通过。交易端返回 10004 时应核实模拟用户的交易 API 授权，不自动换账号或密码重试。

## 仅离线回归

在本目录运行，以下路径变量分别指向本机 SDK 的头文件目录。CTP 使用 6.7.13，易盛使用 iTapTrade 39.2 Linux 和 TapQuote Linux。测试从本地头文件生成模拟回调，遇到非预期 API 调用立即失败，不链接厂商动态库，不需要站点和账号。

```sh
python3 -B test_ctp.py "$CTP_TRADE_INCLUDE" "$CTP_MD_INCLUDE"
python3 -B test_tap.py "$TAP_TRADE_INCLUDE" "$TAP_QUOTE_INCLUDE"
python3 -B test_run.py
```

## 单独构建

二进制和厂商库保留在仓库外。CTP 在 macOS 上用两个同版 framework，CTP_FRAMEWORKS 指向它们的上级目录。易盛在 Linux x86_64 构建，两个程序使用各自匹配的头文件和库。OUT 为本机私有构建目录。

```sh
c++ -std=c++17 -pthread -isystem "$CTP_TRADE_INCLUDE" -isystem "$CTP_MD_INCLUDE" \
  -F"$CTP_FRAMEWORKS" -framework thosttraderapi_se -framework thostmduserapi_se \
  -Wl,-rpath,"$CTP_FRAMEWORKS" ctp.cpp -o "$OUT/ctp"
c++ -std=c++17 -pthread -isystem "$TAP_TRADE_INCLUDE" tap_trade.cpp \
  -L"$TAP_TRADE_LIB" -Wl,-rpath-link,"$TAP_TRADE_LIB" -liTapTradeAPI -o "$OUT/tap_trade"
c++ -std=c++17 -pthread -isystem "$TAP_QUOTE_INCLUDE" tap_quote.cpp \
  -L"$TAP_QUOTE_LIB" -Wl,-rpath-link,"$TAP_QUOTE_LIB" -lTapQuoteAPI -o "$OUT/tap_quote"
```

Linux 运行时需能解析对应版本的厂商库和依赖。不要混用同一包内不同年代的头文件与库。

## 输入和运行

从受信任的本机进程用匿名管道向标准输入传值，每项一行，以换行结束。禁止把密钥和密码作为命令行参数或写入 Git、CI、日志。使用已核对的本机可执行文件。按以下格式从管道调用，工具拒绝交互终端输入。

```text
python3 -B run.py --simulation ctp       <CTP程序路径>
python3 -B run.py --simulation tap_trade <易盛交易程序路径>
python3 -B run.py --simulation tap_quote <易盛行情程序路径>
```

- CTP 依次输入 `simulation-trade` 或 `simulation-md`、站点指定的 API 版本、前置地址、经纪公司编号、测试用户、密码、产品信息。仅交易另附应用编号和认证码。SDK 的 `production` 或 `evaluation` 版本字段与站点类型分别判断。
- 易盛依次输入模拟站点主机、端口、对应服务的 512 字节测试授权码、账号、密码。交易与行情使用各自的授权信息。

运行器在私有临时目录启动程序，禁用 core dump，丢弃厂商标准输出和错误输出。仅接收文件描述符 3 的规定字段，检查成功阶段顺序和进程退出状态。只认完整成功序列和退出码 0。CTP 上限 90 秒，易盛上限 60 秒。未纳入正式性能验收，测试结果不能授予任何交易权。

## 统一行情接口

`ctp_market` 和 `tap_market` 只链接各自的行情库。驱动核对登录、请求和订阅回包后，为每个合约建立独立的 [ReadOnlyMarketV1](../../applications/execution_projection/include/gtrader/execution_projection/readonly_market_v1.hpp)。同一所有者串行交付 SDK 回调并通过 `IMarketDataGateway::latest()` 读回 `NormalizedTopOfBookV1`。测试进程的市场、合约、日历与来源数字编号只在本次会话内有效。接入方须提供自己的稳定映射，每次新绑定使用新代号。

- 只读一档以最小变动价位的整数倍和手数表示。回调内完成复制。旧代号不改当前报价，同代号每条回调占一个序号。空盘口、非正价量、交叉或锁定、不符合最小变动价位以及无效时间均清空最新值。禁止用最新成交、二档或旧一档补齐。身份冲突直接终止会话。
- `stamp()` 保留原生日期、日内毫秒、状态与币种。未给出可信时区时 `exchange_time_ns` 为 0，交易日缺失时 `trading_day.valid()` 为假。接收时间不能代替交易所时间。时间戳格式与单调性检查不证明实时性。读到的指针只在下一次回调、退订或断线前有效。
- `subscribe()` 和 `unsubscribe()` 管理本地观察窗口。原生订阅由独立程序发起，结束时清空最新值并释放该次 SDK 会话。默认 CI 只执行 `readonly_market_v1` 的合成回归。模拟行情不进入策略、风险预占或报撤单。

### 构建与离线验证

从仓库根目录运行。按平台分别构建，头文件和动态库须同版。下列测试仅使用本机头文件与模拟回调。

```bash
dir=tools/counter_readonly
incs=(-Ischemas/include -Iruntime/include -Iapplications/ems/include
      -Iapplications/strategy_sim/include -Iapplications/execution_projection/include)
# macOS，CTP 6.7.13
python3 -B "$dir/test_ctp_market.py" "$CTP_MD_INCLUDE"
c++ -std=c++20 -pthread "${incs[@]}" -isystem "$CTP_MD_INCLUDE" \
  -F"$CTP_FRAMEWORKS" -framework thostmduserapi_se -Wl,-rpath,"$CTP_FRAMEWORKS" \
  "$dir/ctp_market.cpp" -o "$OUT/ctp_market"
# Linux x86_64，TapQuote 9.0
python3 -B "$dir/test_tap_market.py" "$TAP_QUOTE_INCLUDE"
c++ -std=c++20 -pthread "${incs[@]}" -isystem "$TAP_QUOTE_INCLUDE" \
  "$dir/tap_market.cpp" -L"$TAP_QUOTE_LIB" -Wl,-rpath-link,"$TAP_QUOTE_LIB" \
  -lTapQuoteAPI -o "$OUT/tap_market"
python3 -B "$dir/test_run.py"
```

### 测试站点订阅

沿用上方站点核验及匿名管道约定。以下为管道接收端示例，合约按实际测试日选择，禁止传入账号、密码或授权码作为命令行参数。

```bash
python3 -B tools/counter_readonly/run.py --simulation ctp_market "$OUT/ctp_market"
python3 -B tools/counter_readonly/run.py --simulation tap_market "$OUT/tap_market" NYMEX CL 2702
```

- CTP 标准输入依次是行情前置、经纪公司编号、用户、密码、产品信息（允许单独空行）、两个不同的 SHFE 合约（各一行）。当前测试配置限定 `rbYYMM`、`agYYMM` 和 `cuYYMM`，对应价位分别为 1、1、10。仅适用于要求 production 版本 API 的模拟前置。若已独立核对的测试站点在成功登录时以全零字节同时省略用户和经纪公司，或行情中省略交易所，可显式追加 `--bound-md`。仍须成功响应及交易日、合约匹配，任何部分缺失的登录身份或显式冲突均失败。该模式无法从回包独立确证缺失的身份。
- CTP 须取得两个订阅确认，150 秒内每个合约至少 2 条有效行情。运行器总上限 190 秒。按输入顺序报告 `first_valid` 和 `second_valid`。CTP 深度回调含首条行情，不另外推断快照类型。
- 易盛标准输入仍为行情主机、端口、512 字节行情授权码、用户及密码。命令行指定交易所、品种、合约月份。按品种查询最小变动价位，按完整单腿期货身份选择唯一合约。不要仅按最近月份选约。初始快照单列，有效盘口和明确双侧全空分别计数，其他异常快照导致失败。订阅后 12 秒内至少 2 条有效 `OnRtnQuote`，快照不抵推送。运行器总上限 60 秒。
- 成功时 `accepted + rejected = pushes`，每条拒收推送只归入首个失败条件。分别统计时间、双侧全空、价格、数量、价差与价位不符。订阅成功后只有空快照或没有连续有效推送，依然超时失败。交易状态缺失按未知处理，不能据此判断开闭市。
