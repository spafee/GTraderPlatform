# #337 冻结开发线逐文件核对

[交付记录](https://github.com/spafee/GTraderPlatform/issues/396)按 PR 跟踪合并与 CI。此处只登记文件去向。
比较起点为 69c02518，冻结快照为本地 f2fdcfea。83 个提交共改动 346 个路径。
[清单](files.tsv)按路径唯一列出 Git 文件模式和对象 ID。冻结快照包含未发布的原始数据，不要求从远端下载它。
清单记录交付时的文件版本，后续改动应通过 Git 历史追溯，不作为永久版本锁定。

| 去向 | 文件数 | 核对结果 |
|---|---:|---|
| exact | 128 | 内容与模式均相同，包括全部应用源码 |
| adapted | 18 | 保留主干校验、修订说明或整合测试注册 |
| archive | 86 | 旧实验笔记、专用驱动与复算脚本，保留在冻结分支 |
| raw | 114 | 排除历史输出，包括 50 个二进制文件 |

## 适配说明

- CMakeLists.txt 保留主干独立配置、恢复与守护测试，避免重复链接历史读取器和重复注册契约测试。两个并行读取选项默认关闭。
- [ADR 0031](../../architecture/ADR-0031-GRO2-HISTORY-VERIFICATION.md)保留核验分工、单代规则和后续条件。ADR 0032 沿用当前业务职责。MEMORY-TRADING-BOUNDARIES 和 12 月 18 日旁路说明区分历史限流对照与整代预留。
- 12 月 22 日内存压力说明和槽位交接的 README、DAILY、OVERNIGHT 保留原实验的适用版本、现行配置和长稳保护停止记录。未跑满不能计为通过。
- gro2_wal 测试保留自定义分配失败探针。两个释放入口禁止内联，带大小的入口委托给同一释放函数，避免 GCC Release 将探针误判为分配与释放不匹配。
- gro2_owner_reads 测试增加轮换开始数、整数类型和正见证次数检查。gro2_persistent_soak 工具与测试同时保留主干的段内读取斜率和冻结分支的轮换分段计量。
- memory_generation 测试显式包含所用头文件，全天模式检查指定配置。无参数功能用例按计划时间校验行情，输出标记 functional_only。显式压测继续用实测时钟执行 50 毫秒保护。verify_sidecar_sync 与 sidecar_sync_parser 测试分别核对旧水位样本和整代事实数。
- memory_delivery 清单保留配置与守护检查。run_daily_soak 记录保护停止原因，避免子进程正常退出覆盖保护结果。

## 实验筛选

| 日期及目录后缀 | 留在历史分支的原因及本次替代证据 |
|---|---|
| 21 日 gro2、architecture、handoff、owner、permit、serial、tip | 原始跟踪、压缩表格或当时的程序布局是复算前提。当前读取量用 [逐对检查](../../../tests/gro2_owner_reads_v1_test.py)复核 |
| 22 日 admission、monitor、readers、seal-monitor、trace | 多组脚本串联导入旧实验数据。改用当前跨进程刷新、监测及排队事件回归 |
| 22 日 fence、parent、drain、seal-cost、seal-tail | 依赖特定构建、地址、插桩副本或微基准。不能代替故障和全读覆盖验证 |
| 22 日 backend、balanced、cadence、members、quorum-readers、quorum-tip、reservation、reserved-window、reserved-worker | 同机仲裁与调参实验。保留当前仲裁实验工具与回归，不将同盘结果外推为独立容灾 |
| 22 日 active、evidence、handoff、idle-notice、observe、publication-check、publication-gate、queued-events、reacquire | 特定轨迹的分段归因、旧版本对照或单次实验记录。发布许可、失效、崩溃和接管使用现行测试 |
| 22 日 business、performance-gate | 旧结论早于现行业务估算。保留可单独运行的恢复计时与滚动复算，交易验收另见 [#397](https://github.com/spafee/GTraderPlatform/issues/397) |

## 复核

在本次交付树根目录检查清单。使用现有离线构建，恢复计时仅覆盖快照重建。
滚动复算读取自行生成的 20 对每秒专项报告与对应 JSONL，要求完整的串行输入时钟。
这两项都不能用来认定交易吞吐或异机恢复通过。

```sh
python3 - <<'PY'
from pathlib import Path
import csv, collections, subprocess
path = Path('docs/verification/2026-12-23-337-delivery/files.tsv')
rows = list(csv.DictReader(path.open(), delimiter='\t'))
listing = subprocess.check_output(['git','ls-tree','-r','HEAD'], text=True)
tree = {p: m.split()[0]+':'+m.split()[2] for m,p in
        (line.split('\t',1) for line in listing.splitlines())}
assert len(rows) == len({r['path'] for r in rows}) == 346
for r in rows:
    current = tree.get(r['path'], '-')
    assert current == r['delivered_mode_oid'], r['path']
    assert (current == r['frozen_mode_oid']) == (r['disposition'] == 'exact')
    assert (current == '-') == (r['disposition'] in ('archive', 'raw'))
print(collections.Counter(r['disposition'] for r in rows))
PY
python3 -B docs/verification/2026-12-22-gro2-business/recovery.py build/gtrader_grc2_route_outbox_v1_test --rounds 1
python3 -B docs/verification/2026-12-22-gro2-performance-gate/audit.py "$REPORT_DIR"
```
