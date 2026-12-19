# 接管只重建一次，旁路独立写入

[权威边界](../../architecture/ADR-0030-TRADING-RECOVERY-AND-STORAGE.md#谁对哪些事实负责) · [基线 #369](https://github.com/spafee/GTraderPlatform/commit/8200e720faa58af8a4613b48bddee67474722e5e) · [被测实现](https://github.com/spafee/GTraderPlatform/commit/c06bc3f6e29bf78192941113930fc4b3496e2085) · 离线模拟

## 删除的重复工作

- 预留空接收端，在已有的订单槽、事实槽和索引上直接核账。成功后交回同一块存储，只建立通道需要的回报序号索引。接管期间不接受并发写入。未成功交接时，来源须保留未接纳的回报。旧请求不进入新发送队列。
- 绑定网关时，会话和接管依据共享已核验的槽位，按序号逐字段复核旁路记录。无网关时会话只引用已核实的旁路快照。随后直接追加会分离快照。绑定后的写入不再维护完整历史缓存。接收端、旁路文件和会话可以按不同顺序退出。
- 交易、旁路写入和柜台接管分为三个构建目标。[链接回归](../../../tests/memory_sidecar_dependencies.cmake)同时检查旁路的 CMake 依赖及产物符号。只有使用柜台查询接管时才需要链接 `gtrader_counter_recovery_sim`。调用方须重新编译，并[显式提供期初资金和手续费](../../architecture/COUNTER-RECOVERY-ADAPTER.md)。

不能删去未决敞口、上一代已核实的下界和外部身份。端点不可借用时仍独立核算，不能借此取得许可。绑定失败不得回退已核实的内容。借出的槽位若无法发布，先释放可释放的临时存储，再重建干净的空端点。内存不足时停用该端点。恢复、重新授权、冷读及旁路同步均在交易窗口之外。

## 16,384 笔委托的同容量对照

两台 Linux 各自交替启动两个版本。每版各五次独立进程，顺序在两机相反。取各列中位数。使用相同的[模拟驱动](../2026-12-18-recovery-backlog/scale.cpp)和 32,769 个队列槽。8,192 笔全成，8,192 笔存续。恢复阶段不启动旁路消费者。程序同时检查逐笔策略归属、重复成交、持仓、预占、过期行情及新指令的原始编号。

| 指标 | [A 原始记录](a.csv) | [B 原始记录](b.csv) |
| --- | ---: | ---: |
| 进程峰值内存，KiB | 137,116 → 110,188 | 135,176 → 108,512 |
| 峰值下降 | 19.64% | 19.73% |
| 恢复函数耗时，毫秒 | 113.799 → 81.961 | 99.416 → 71.942 |
| 从注入故障到接收新单，毫秒 | 157.600 → 125.544 | 136.741 → 109.282 |

`trial=0` 的独立边界样本不参与中位数。两版在 24,575 槽均拒绝接管，24,576 和 32,768 槽可保护撤单但禁止新增，32,769 槽可按新行情接单。成功接管时 32,768 条待补、24,576 个保护槽、实时队列实际占用为零。每次成功后启动旁路并重开，逐条核对 32,769 条记录。两机两版合计 12 次重开。未通过减少在途保护或提前确认来降低内存。

## 复算及复现

```sh
set -eu
evidence=docs/verification/2026-12-18-simplify
python3 -B "$evidence/verify.py"
work=$(mktemp -d)
cmake -G "Unix Makefiles" -S . -B "$work/build" -DGTRADER_MEMORY_SIM_ONLY=ON -DCMAKE_BUILD_TYPE=Release
cmake --build "$work/build" --parallel 4
ctest --test-dir "$work/build" --output-on-failure
cp "$evidence/../2026-12-18-recovery-backlog/scale.cpp" "$evidence/../2026-12-18-recovery-backlog/build.py" "$work/"
python3 -B "$work/build.py" "$work/build"
"$work/scale" 16384 32769
for n in 24575 24576 32768 32769; do VERIFY_ALL=1 "$work/scale" 16384 "$n"; done
```

对基线也使用当前版本的驱动和独立构建目录。CSV 的 `status` 为 0 表示就绪，6 表示保护容量不足。`ready_us` 记录从故障注入到恢复返回的总时间，失败时也记录。`new_order_us` 为 −1 表示未接新单。`peak_rss_kib` 为 Linux 父进程峰值，包含查询构造、交易投影、接收端和核对过程。单机模拟采用预设查询，未计入生产网络及真实柜台等待。该样本只比较两版实现，不据此承诺生产 RTO 和 RPO。

两台机器分别跟踪了旁路停滞时的 4 个窗口、接收端重启后的 6 个窗口、旧端隔离后备用端的 8 个窗口。窗口内未观察到系统调用。三组均检出故意加入的文件打开。这些检查覆盖指定路径，未验证操作系统换页、全部异常分支或真实柜台 SDK。
