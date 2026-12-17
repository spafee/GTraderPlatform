# 全内存交易与柜台恢复的独立构建验证

2026-12-17 · [#337](https://github.com/spafee/GTraderPlatform/issues/337) · 仅离线模拟

## 本次可以独立交付什么

在干净目录中，使用已安装的 Runtime、[79 项源码清单](../../../tools/memory_delivery_v1.txt)和原有[根构建文件](../../../CMakeLists.txt)，可以构建并验证内存交易、本地接收租约、异步旁路和柜台查询恢复。清单包括测试及构建文件。它不含 GRO2、etcd 适配器、远程仲裁示例、第三方源码或 Runtime 公共头。原先禁止查找 CURL 时，在配置根项目第 9 行即失败。现在独立模式可在同一条件下通过，默认模式仍要求 CURL。

- 报价、风控、报撤单和回报共用原有 11 个执行源文件。EMS、OMS、Risk、Execution Facts 与 Ingress 在这里仅提供领域头。交易路径维持内存操作，不增加写盘、等旁路确认或逐笔远程仲裁。
- 旁路及冷恢复另用 2 个源文件。租约计数器用 1 个，接收端本地世代和前缀用 2 个。冷启动与旁路允许文件操作。本地接收层不链接远端仲裁，完整构建的仲裁层复用本地接收层。单机模拟租约不提供独立故障域的排他保证。
- 内建 Runtime 时也可指定 `GTRADER_MEMORY_SIM_ONLY=ON`，同时保留 Runtime 自身测试。真正的源码隔离验证还指定 `GTRADER_USE_INSTALLED_RUNTIME=ON`，使用外部新目录和 SDK。完整平台、独立 Runtime、原有 SDK 消费与 Linux 追踪仍各自执行。

## 候选批次与依赖

本次基线 `main=950494323cd5025e6ae96f78baa1f613ba1b937b`，父提交 [#355](https://github.com/spafee/GTraderPlatform/pull/355) `14aa75f89188d2ee9c2480c60115142b15f54a22`。父提交领先主干 74 个提交，涉及 330 个文件。下面的左右数由 `git rev-list --left-right --count A...B` 得到，共同祖先用 `git merge-base A B`。构建清单证明所需输入范围，当前 Git 分支仍有堆叠历史，不能整枝直接并入主干。

| 批次 | 比较及共同祖先 | 应单独评审的变化与验证 |
| --- | --- | --- |
| #336 / #338 文件校验 | main 与 #338 `0a71321f` 为 0 / 1，祖先 main。#338 与 #355 为 1 / 74，祖先 main | 仅 `runtime/src/verified_file_cut_v1.cpp` 和对应测试。内存批次不依赖这项 CRC 复用。与 #355 的虚拟合并无冲突，联合树未验收。合入后重跑文件边界与跨域契约。 |
| 公共 Runtime | main 至 #355 的 SDK 消费差异可单独验证。#335 `369efac0` 与 #355 为 0 / 57，祖先 #335 | 在 main 的 Runtime 上只覆盖 `fixed_index_v1.hpp`、`bounded_spsc_queue_v1.hpp`、其队列测试和 `runtime/CMakeLists.txt` 的安装清单。索引和队列 peek 分别来自 `325a579c` 与 `a5a237ad`。接收端租约保留在应用消费树，不公开为 SDK。需验收独立安装、旧消费者和内存消费者。 |
| 全内存与柜台恢复 | #340 `fcc738b7` 与 #342 `19774659` 为 1 / 22，与 #355 为 1 / 56，共同祖先均为 #339 `bc62d58b`。#342 与 #355 为 0 / 34 | #340 的单独提交改动 4 个文件。#342 在 #341 `5ab22683` 上用 1 个提交、9 个文件协调私有流水和四类查询。保留迁移后的共同资金校验，避免重复应用 #340。按清单验证内存批次，其中相对 main 新增 59 项，修改 9 项，沿用 11 项。最终合入须逐项摘取构建定义和共享领域变更，复验存量消费者及下述联合回归。 |
| 原 GRO2 性能与故障保障 | main 与 #335 为 0 / 17，祖先 main。#335 与 #353 `7ac47d4e` 为 0 / 52，祖先 #335。#353 与 #355 为 0 / 5 | 另审 EMS 持久化、校验、令牌交接、见证、etcd 及故障验证。混合提交按源文件和改动段拆解，不能整段移除。保留 Safe/GRO2 原有可靠提交、故障等价与 20 对每秒滚动门槛。 |

[原专项的 300 秒记录](../2026-12-17-quorum-open/README.md)按期完成 6,000 对，最低一秒 13 对，21,041 / 299,001 个窗口不达标。该门槛仍失败，本次未重测吞吐。#355 的 [Push](https://github.com/spafee/GTraderPlatform/actions/runs/50017144814) 四项成功，[PR 的 macOS Debug 作业](https://github.com/spafee/GTraderPlatform/actions/runs/50017217128/job/154181288856)取消。该作业的 GitHub 注解显示托管运行器多次未领取作业，未执行步骤。旧 PR 仍按 3 / 4 记录。

## 两种恢复路径的联合回归

从 #342 到 #355，`counter_cash_v1.hpp` 和 `memory_gateway_restart_v1_test.cpp` 逐字节一致，查询转换和柜台实现仍有变化。[联合测试](../../../tests/counter_recovery_v1_test.cpp)在同一经济输入下按成交标识核对三笔成交的完整计划、行情序号、手数与价格，另核余额、已用和冻结保证金。合成投递序号不参与比较。查询路径还冻结剩余委托的手续费 6，期初资金 816 时恰好可恢复但不能开新仓，815 时只能通过私有流水校验。

新反例把两笔一手成交的 98 和 99 互换。成交总额、费用与持仓均相同。无共同逐笔证据时两侧都能各自通过，逐笔对照能看到两处差异。已有旁路成交证据时，原号和[数字长号](../2026-12-17-trade-number/README.md)两种模式都须返回 `PrefixConflict`，不发布持仓、预留或待发送事件。这里没有新增母单执行权，母单分配仍只读。

## 复现与验收

在仓库根目录执行，`out` 使用仓库外的新目录。Linux 使用 Python 3.11、GCC 13，macOS 使用 Python 3.12、Apple Clang 21。独立消费者要求 Python 3.9 以上。

```sh
set -e
out="$(mktemp -d)"
for m in Release Debug
do
  cmake -S runtime -B "$out/runtime-$m" -DCMAKE_BUILD_TYPE="$m"
  cmake --build "$out/runtime-$m" --parallel 6
  ctest --test-dir "$out/runtime-$m" --output-on-failure
  cmake --install "$out/runtime-$m" --prefix "$out/sdk-$m"
  python3 -B tools/verify_memory_delivery_v1.py --sdk "$out/sdk-$m" \
    --work "$out/consumer-$m" --config "$m"
  cmake -S . -B "$out/platform-$m" -DCMAKE_BUILD_TYPE="$m"
  cmake --build "$out/platform-$m" --parallel 8
  ctest --test-dir "$out/platform-$m" --output-on-failure
done
```

[验证程序](../../../tools/verify_memory_delivery_v1.py)拒绝复用目录及混用 Debug 和 Release，复制清单后生成 `sources.sha256`，核对 SDK 路径和 CTest 名单后执行。两个平台的 79 项清单回执 SHA-256 均为 `843d8f945847697ef1ddc80b2050924bc6fc180e3044e7a933695cac45b99072`。该值只覆盖此次消费源码及测试，不覆盖 SDK。四文件对照用 `git archive` 先导出 main 的 `runtime`，再从 #355 覆盖上表所列四文件，重新构建安装。

| 提交前离线验证 | 结果 |
| --- | --- |
| macOS Debug、Release | 完整平台各 261 / 261，独立 Runtime 各 28 / 28，原有安装 SDK 消费各 35 / 35，内建 Runtime 的内存配置各 58 / 58，隔离的安装 SDK 消费各 32 / 32。复用目录、配置混用及五种无效清单均被拒绝。 |
| Linux RHEL 8.8 Debug、Release | 两次隔离消费各 32 / 32。仅发送清单、验证工具及另建 SDK 所需源码。正常追踪各覆盖两个交易线程窗口与两个网关窗口，窗口内零被追踪系统调用。注入打开文件均能检出。 |
| main Runtime 加四文件，Release | macOS 与 Linux 的隔离消费均为 32 / 32。该对照验证内存消费者所需的公共 Runtime 变化，未验证四文件与其余平台的合并。 |

Linux 额外的独立 SDK 测试有环境限制。首次构建的插件对组可写，25 / 28。用 `umask 022` 在新目录重建后，两种配置均为 26 / 28。同机 main 的 Release 也为 26 / 28，失败项均为 `approved_plugin_session_v1` 与 `plugin_process_v1`。该机 glibc 为 2.28，[进程启动代码](../../../runtime/src/plugin_process_v1.cpp)在 glibc 低于 2.34 时拒绝启动。未修改主机或插件检查。完整 Linux 验收需查对应提交的 Ubuntu CI。

[持续集成](../../../.github/workflows/cpp.yml)在 macOS 和 Ubuntu 的 Debug、Release 上额外运行隔离消费。Linux 对隔离程序 `gtrader_memory_reports_stall_v1_test` 运行 `python3 tools/check_grc2_hot_path_trace.py --binary "$binary" --reports`，另加 `--inject` 必须检测到保护窗口打开文件。追踪不能排除缺页与调度干扰。独立正式评审、获准合并后的主干四矩阵、安装消费、故障回归与 Linux 追踪仍须分别验收。未验证真实柜台、整机掉电及生产 RTO 或 RPO。
