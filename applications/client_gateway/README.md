# GTrader 双网关联调

这是离线测试入口。仅使用合成账户和合成行情，禁止输入真实凭据。客户端沿用 CTP 风格的类和回调，线上报文为项目自己的 GTF1。不要把地址改成期货公司前置，不要覆盖厂商库。

```text
GTraderDesk ── TraderApi ──── 交易网关进程 ── 内存风控与 OMS、模拟成交
                                  │
                         仅行情快照 ↓
GTraderDesk ── MdApi ──────── 行情网关进程 ── 模拟行情或核心盘口
```

- 交易进程只链接交易库。通过项目已有的 OfflineTrader 和 PreallocatedRiskOmsV1 管理模拟委托、交易回报和风险预占。每个模拟模式有独立的内存账簿。客户端关闭后仍保留，交易网关进程退出后清空。没有连接外部柜台或接管其他在运行的交易实例。
- 行情进程只链接行情库。模拟报价使用独立模拟时钟。核心盘口由行情进程连接同机交易进程的只读通道获取，每个活跃模式约 500 毫秒取一次快照，经 MdApi 按订阅推送。只读通道只接受心跳，没有交易命令处理权限。核心模式依赖对应的交易登录。行情进程可独立停止，交易查询和撤单继续可用。
- 每个端口只监听 IPv4 回环。远端用 SSH 本地转发。GTF1 本身没有鉴权和加密，模拟账号不能证明身份。仅在可信、隔离且无其他不受信用户的主机上运行。

## 启动

服务器和客户端分别使用各自平台的构建产物。服务端不依赖 Qt。以下命令从安装目录或独立构建目录执行，各服务单独开一个终端，端口可自选。Windows 使用对应的 .exe，DLL 放在同目录。

```sh
./bin/gtrader_trade_gateway 19001
./bin/gtrader_md_gateway 19002 19001
```

行情进程第二个参数是同机交易快照源端口，省略时只提供模拟报价。服务输出 READY 和实际端口后再连接。端口 0 可由系统分配。跨机时在客户端机器保留以下 SSH 会话，同机跳过此步。

```sh
ssh -N -o ExitOnForwardFailure=yes -o ServerAliveInterval=10 \
  -L 127.0.0.1:19001:127.0.0.1:19001 \
  -L 127.0.0.1:19002:127.0.0.1:19002 user@test-host
```

在客户端另开终端，按平台选择一条启动命令。两个变量都未设置时使用本地模拟。仅设置一个、端口无效或端口相同时登录失败。环境变量指向客户端本机的端口，网关失败不会转入本地模拟。

```sh
GTRADER_TRADE_PORT=19001 GTRADER_MD_PORT=19002 ./bin/GTraderDesk
GTRADER_TRADE_PORT=19001 GTRADER_MD_PORT=19002 ./GTraderDesk.app/Contents/MacOS/GTraderDesk
```

```powershell
$env:GTRADER_TRADE_PORT = '19001'
$env:GTRADER_MD_PORT = '19002'
.\bin\GTraderDesk.exe
```

登录使用经纪商 9999、账号 10，密码留空。选择“每单成交一手”和“核心盘口”，用 TEST99 限价 100 买开 2 手。应看到 1 手成交、多仓 1 手、买一挂量 1 手。关闭客户端后重登，查询到原单再撤余量。已成交部分保留，迟到成交风险的冻结不自动释放。

## API 范围

| RegisterFront 地址 | 用途 |
| --- | --- |
| `gt://127.0.0.1:19001/partial` | 交易，每单成交一手 |
| `gt://127.0.0.1:19001/offline` | 交易，仅挂单 |
| `gt://127.0.0.1:19002/md` | 独立模拟行情 |
| `gt://127.0.0.1:19002/md-partial`、`gt://127.0.0.1:19002/md-offline` | 相应交易模式的只读核心盘口 |
| `sim://partial`、`sim://offline`、`sim://replay` | 保持原本地行为，地址须与各 API 支持的模式匹配 |

远程使用快速私有流和非负请求号。交易支持登录、登出、普通限价开仓、撤单、委托、成交、资金、持仓及深度行情查询，推送订单、成交、资金和持仓。行情支持登录、登出、批量订退和五档推送。其他本地接口没有全部映射到网络，调用方须检查同步返回码。两端使用相同协议版本，字段逐项编解码，整型和双精度数使用网络字节序。登录只传交易日、经纪商和用户标识。

每个交易模式仅允许一个交易连接，第二个连接被拒绝。断开时排队登出，旧请求处理完后才允许下一会话进入。若登出屏障失败，该账簿停止接纳新会话。网络线程处理收发，回调只把有界报文放入内存队列。握手后约每两秒发送心跳，客户端连续八秒未收到确认则断开。断线或超时不自动重报，重登后先查四类快照再允许报撤。交易网关重启会丢失内存状态，不能据此推断此前未决委托已撤销。

## 独立构建与测试

提供原版 SDK 的四个头文件。服务端构建可去掉 GTRADER_ORDER_CLIENT 和 Qt 前缀。原始 SDK 不随产物分发。

```sh
cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DGTRADER_CTP_CLIENT_ONLY=ON -DGTRADER_CTP_INCLUDE="$SDK" \
  -DGTRADER_ORDER_CLIENT=ON -DCMAKE_PREFIX_PATH="$QT_PREFIX"
cmake --build "$build" --config Release --parallel 4
ctest --test-dir "$build" -C Release --output-on-failure
```

gateway_md_batch 验证多合约应答序号、末包和单项错误。order_client_gateways 启动临时服务并操作 Qt 窗口，验证跨进程交易、订退、核心盘口、账簿续查和逐个停服。它使用回环，跨机验收需在另一台机器实际运行网关。
