# 分市场调度

[组合账簿、多市场结算与持仓调整](PORTFOLIO.md)

[结算更正、历史追溯与重新上场](SETTLEMENT-REVISIONS.md)

从「交易日切换 → 分市场调度」进入，或使用 `/#/rollover?schedule=1`。每个市场有自己的时区、交易日历、计划版本、批次与连续交易模拟进程。新进程用合成成交检查资金、持仓和已上场敞口。原 SIMX 单段演练、管理样本账簿与分市场连续模拟相互隔离，不会互相改写，也不会向真实柜台发出指令。

## 配置和复核

1. 选择市场。先确认当地时区、起始交易日和下一开市日。SIMX 读取独立日历，其他市场读取基础资料的交易所日历。日历参考仅作表单提示，执行状态看批次。中间日期缺行、无下一交易日、当地时刻不存在或有夏令时歧义时暂停对应安排。
2. 申请每日计划或某个交易日的例外。定时精确到当地分钟，日期可选前一自然日、当日、次日。指定日优先，取消例外恢复每日规则。每日计划从指定交易日起生效，之前沿用当日适用的已批版本。停止每日计划不取消指定日安排。已经登记截止的批次保留原版本。
3. 需要执行时绑定账户、合约和首次模拟成交价，核对[两日费率与账簿](DAILY-LEDGER.md)。只维护四个时点的旧计划需要重新绑定及复核。查看调度和复核计划需要全账户范围及账户、资金、交易、结算、费率读取权限。申请、执行及查证另需 settlement.write 和 platform.run，复核另需 review。申请人不能复核本人计划。结算复核人不能是计划申请人或结算执行人。复核结算后，人工上场需由其他执行人操作。
4. 查看每个批次的计划时间、回执时间、代际、成交数、结算依据和人员，操作日志保留申请、复核、登记、执行和查证记录。页面显示的是各步骤回执信息。

| 时点 | 可选方式 | 执行条件及效果 |
| --- | --- | --- |
| 结算截止 | 定时、人工 | 固定当前交易段。其后成交按已批次日费率进入下一次结算，市场日期在日切时变更 |
| 日切 | 定时、人工 | 截止已确认。按日历切至下一交易日，不等待结算、复核或上场 |
| 结算开始 | 定时、人工 | 截止已确认。按先后顺序核验已封存段，形成待复核凭据 |
| 结算数据上场 | 立即、定时、人工 | 结算完成且独立复核通过，核对原凭据并在交易进程中切换已结算前缀 |

后台每秒检查一次，每个市场一次处理一个步骤。立即模式在复核后下一轮执行，定时模式在已到期且满足条件时执行，人工模式须明确提交。已过的定时时点在前置条件满足后可执行。同一轮有多个动作到期时，先查证已提交的未知结果，然后优先日切或截止，再处理最早未上场的结算。定时代表最早可执行时间，不保证在指定秒完成。日切和上场允许先后两种顺序。

## 连续运行与故障

- 管理进程单独持久化计划、执行登记和回执。C++ 模拟进程的交易线程只执行内存切换。下一段准备、归档核账、生成结算凭据和释放旧段都由后台完成。管理端断开时，已启动的模拟市场可以独立继续。
- 每账簿最多三个待上场批次。满额时保留当前交易段并提示，最早批次确认后才允许下一次截止。每个合成段上限 1,536 笔，模拟进程会降低生成频率，达到上限后暂停新增合成成交。这是离线功能演练，不能据此认定全天负载、异机接管或实盘时延验收通过。
- 发送前提交唯一执行登记，发送期间不持数据库锁。断链、回执不匹配或执行登记超过 30 秒无结果时冻结相应步骤。查证只读相同登记号的原回执，禁止重发。缺少原凭据时保留冻结。已截止批次的日切可以独立进行。
- 保留每个市场的原进程和私有目录。模拟进程丢失后不得通过重建空账簿恢复既有批次。该演练不含进程丢失后的连续账簿接管。

## 在隔离环境启用

先按[部署说明](DEPLOYMENT.md)构建 Vue、Go 和独立测试库。以下命令在仓库根目录运行，工作目录应位于本地私有文件系统。独立进程不需要数据库或管理账号。每套演练使用新的私有目录。

```sh
work=$(mktemp -d /tmp/gt-market.XXXXXXXX)
mkdir -m 700 "$work/store"
cmake -S management/platform -B "$work/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$work/build" --target manager_market_source --parallel 2
python3 management/platform/test_market_source.py "$work/build/manager_market_source"
(cd management/server && go build -o "$work/market-bridge" ./cmd/market-bridge)
export MANAGER_MARKET_SOCKET="$work/store/market.sock"
"$work/market-bridge" -store "$work/store" -source "$work/build/manager_market_source" >"$work/bridge.log" 2>&1 &
```

将同一个 MANAGER_MARKET_SOCKET 绝对路径传给 API 和 worker。两者与模拟进程使用同一主机的专用用户。桥接程序仅监听私有 Unix 套接字，首次截止时启动该市场的模拟进程。未配置套接字时可以维护计划，后台不会执行模拟命令。普通 Compose 默认不挂载模拟端。

回归测试使用独立的 TEST_DATABASE_URL。测试会创建临时 schema 和新的私有模拟目录，不使用正在运行的市场。

```sh
export MANAGER_MARKET_SOURCE="$work/build/manager_market_source"
export MANAGER_MARKET_BRIDGE="$work/market-bridge"
(cd management/server && go test -race -count=1 -run '^Test(Daily|Rate|Settlement|Schedule|MarketSchedule|MarketIntent|MarketReceipt)' .)
```
