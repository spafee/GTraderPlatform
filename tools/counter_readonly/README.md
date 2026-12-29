# CTP 和境外易盛模拟环境只读联调

该目录是与交易程序独立的单进程检查工具，不加入默认 CMake、CI 或生产路由。每次仅对一个已核实的模拟站点执行一次检查，禁止使用实盘站点、实盘身份、强制改密或结算确认。命令行开关表明调用方的选择，不能独立鉴定远端是否为模拟环境。调用方须用本机可信资料独立核对站点、账户归属和获授权的测试时段，按模拟站点白名单取值。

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
