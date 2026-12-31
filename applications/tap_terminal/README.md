# GTraderPlatform 交易终端 · 易盛开平设置

这是独立的离线终端。桌面窗口只与本机 GTraderPlatform 服务进程通信。服务进程持有场景、交易员偏好和统一柜台路由。本次开放易盛期货单腿场景，不连接 ggtrader、管理端或外部柜台。

```text
Qt Widgets 终端   ⇄   GTraderPlatform 本地服务   →   CounterRoutesV1
 gtrader_tap_terminal      gtrader_terminal_service          ↓
                         交易员偏好工作线程         ContinuousCounterV1<TapProtocol>
                                                          ↓
                                                   内存中的模拟请求
```

## 构建与启动

使用 C++20、Qt 6.2 以上版本的 Widgets 与 Test，以及独立的 TAP 交易和行情数据头。默认构建不依赖 Qt。Ubuntu 可安装 qt6-base-dev。提供 `iTapTradeAPIDataType.h` 和 `TapQuoteAPIDataType.h` 所在的同一目录。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DGTRADER_TAP_INCLUDE="$TAP_HEADERS" -DGTRADER_TAP_TERMINAL=ON
cmake --build build --parallel 2 --target gtrader_tap_terminal \
  gtrader_tap_terminal_test gtrader_tap_trader_preferences_test gtrader_tap_offline_desk_test
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^tap_(terminal|terminal_protocol|trader_preferences|offline_desk)$'
build/applications/tap_terminal/gtrader_tap_terminal --tenant 1 --trader Alice
```

程序默认使用模拟租户 1、交易员 Demo。命令行参数仅表示本地模拟身份，没有生产认证或委托权限。试验其他身份时使用不同的租户或交易员标识。两份可执行程序须位于同一目录。

## 操作与验收

1. 在左栏交易设置中选择跟随品种、N 或 C/T。跟随品种沿用平台配置，本场景 NX 按 N，CX 和 TX 默认开仓。选择 N 后仅选买卖方向。选择 C/T 后另选开仓、平仓或平今。
2. 选择先进入草稿，未应用时停用模拟提交。取消退回现行设置。恢复默认先选中跟随品种，点击应用后生效。重启后按原身份读取，其他交易员互不覆盖。
3. 右栏显示服务返回的合成合约、期初空仓、限价、数量和原生开平标志。选择 N 后买入 CX 将得到 C，买入 TX 将得到 T。选择 C/T 后在 NX 买开会被拦截，买平可转为 N。切换设置、合约、方向或输入标志只更新预览。
4. 按确认模拟委托后复核身份、合约、方向、手数、限价与开平标志。取消不提交。确认后平台检查预览编号，再经过风险预留与原生编码。预览仅对本进程会话生效，限用一次，最多 30 秒。后续请求会使旧预览失效。断开或超时不自动重发。
5. 模拟委托仅生成内存请求。不生成假成交或自动解冻。跨模式委托在途时，其他依赖同一库存的委托会被拦截。切换偏好不能解除保护。每次启动创建独立的离线场景，退出销毁临时模拟归档。多窗口不共享交易账簿，不能用于接管未决业务。

## 身份与存储

服务以启动身份绑定会话，窗口与服务通过专用标准流交换单行 JSON。请求不接受其他身份、任意站点或交易凭证。客户端仅链接 Qt，服务链接统一柜台和离线协议。交易路径只读已应用的内存选择，设置工作线程串行完成加载、版本检查、原子替换及同步，写入确认后才发布新选择。

偏好位于 Qt 的 AppLocalDataLocation 下的 `terminal/modes`，独立目录权限 0700，文件权限 0600。记录仅含格式版本、租户与交易员键、修订号和模式。首次无记录时默认跟随品种。记录损坏、身份不符、权限异常及过期写入都会停止本会话新单，修复后可重新读取偏好。会话拒绝低于已确认版本的记录，也拒绝同一版本下不同的选择。进程重启后以有效的磁盘记录为准，没有独立的历史版本校验。其他终端已保存的选择需主动重读或重启才在本窗口生效。

[转换规则](../../docs/interfaces/TAP_TRADER_MODES_V1.md)采用明确指定的离线期初持仓与昨仓优先配置。模拟主站的实际优先级需另行查证，不从 N 或账户偏好推断。GitHub 托管 Ubuntu Release 执行四项新增回归和原有全量柜台性能验收，界面无单独时延门槛。
