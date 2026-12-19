# GRO2 冷恢复与独立归档核验的解码空间

2026-12-19 · [#337](https://github.com/spafee/GTraderPlatform/issues/337) · 基线 [#364 的 59b07b92](https://github.com/spafee/GTraderPlatform/commit/59b07b92d2b3cf07285b26673451e68a9ed27523)

## 边界

此前[分块重读](../2026-12-18-archive-blocks/README.md)针对已验证的不可变镜像。冷启动、独立复核和原始 Unknown 取证仍需核对完整逻辑内容。现在每次解码至多 64 帧（25,856 字节），用现有 Runtime 的 Sha256PrefixV1 续算原始逻辑字节摘要。保留物理文件身份、原始编码摘要、G2Z1 列规范性、GRO2 帧形状、CRC、版本、逻辑偏移、重复风险令牌及完整逻辑摘要的核验。原子发布顺序和活动段的校验、仲裁要求不变。

解码期间只构造私有候选。末尾出现非规范原始列、逻辑摘要错误、回调失败或目录复核失败时，丢弃候选或标记 WAL 损坏，不能对外返回中间证据。旧 SDK 如缺少增量摘要接口，仍会一次性展开。保留兼容解码入口。物理镜像、计划索引、令牌向量及封存段仍按既有规模计费。此次只限制解码工作区，不改变整个恢复过程的线性读取和索引建造成本。

## 本机短对照

macOS 26.7.3 arm64，Apple Clang 21.0.0，Release。两份程序使用相同的[离线探针](probe.cpp)和 12 个不规则列。先旧、新，再新、旧。每种规模每个程序各跑两组，每组各执行六次完整归档核验和六次末笔 Unknown 冷取证，固定剔除第零轮，各保留十个计时样本。[原始数据](samples.csv)包含全部 192 条。最大分配只看当前线程在单次调用中向普通 C++ operator new 请求的最大字节数，两条路径一致。它不涵盖栈、系统分配器或整个进程的峰值。计时包括分配探针和文件操作，未清 OS 页缓存，主机并行构建可能干扰结果。

| 历史对数 | 最大单次申请，旧 → 新（字节） | 核验中位数，旧 → 新（ms） | 末笔取证中位数，旧 → 新（ms） |
| ---: | ---: | ---: | ---: |
| 256 | 206,848 → 24,994 | 0.398 → 0.375 | 0.650 → 0.640 |
| 4,096 | 3,309,568 → 393,634 | 3.517 → 4.318 | 5.654 → 6.308 |
| 32,768 | 26,476,544 → 3,146,146 | 31.123 → 34.517 | 52.194 → 54.720 |
| 41,527 | 33,553,816 → 3,987,010 | 36.375 → 35.335 | 61.791 → 60.819 |

最大申请从整份逻辑内容缩至编码镜像。4,096 与 32,768 对的核验和取证都变慢，短测不足以得出延迟普遍改善的结论。未重测 20 对每秒的 30 秒或 300 秒完整滚动窗口，原结果仍未通过。未验证独立故障域、整机掉电、RPO 或恢复接单 RTO。交易线程不依赖此路径。

## 复现

在当前提交的仓库根目录执行，要求本地存在基线提交。仅在临时源码中添加探针目标。

```sh
set -eu
base=59b07b92d2b3cf07285b26673451e68a9ed27523
out=$(mktemp -d)
for version in before after; do
  rev=HEAD
  if [ "$version" = before ]; then rev=$base; fi
  src="$out/$version"
  mkdir "$src"
  git archive "$rev" | tar -x -C "$src"
  cp docs/verification/2026-12-19-cold-recovery/probe.cpp "$src/cold_probe.cpp"
  cat >> "$src/CMakeLists.txt" <<'CMAKE'

add_executable(cold_probe cold_probe.cpp)
target_link_libraries(cold_probe PRIVATE gtrader_ems_sim)
CMAKE
  cmake -S "$src" -B "$src/build" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$src/build" -j2 --target cold_probe
done
trial=0
for version in before after after before; do
  trial=$((trial+1))
  "$out/$version/build/cold_probe" > "$out/$trial-$version.csv"
done
b="$out/after/build"
cmake --build "$b" -j2 --target gtrader_gro2_wal_v1_test gtrader_gro2_frame_v1_test \
  gtrader_gro2_packed_history_v1_test gtrader_gro2_process_store_v1_test \
  gtrader_gro2_quorum_head_v1_test gtrader_grc2_route_outbox_v1_test
ctest --test-dir "$b" -R '^gro2_.*_v1$' --output-on-failure
```

反例包括第 63、64、65、128、129 帧边界，第二块回调失败，已暂存两块后才发现的非规范原始列，以及目录与收据同时给出错误逻辑摘要。后者保留物理数据不变，首帧已有匹配证据时仍须拒绝整个结果。移除注入后，核对末对逻辑偏移并拒绝将最后一条孤立 Ready 当成 Unknown。
