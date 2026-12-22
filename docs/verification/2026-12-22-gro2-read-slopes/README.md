# #337 持续输入时的两类读取增量

基线 69c02518。离线报告每轮新增 read_slopes。先按每对两帧确认序号和代次，再按位置比较。给出差值样本数与最小、最大值，保留负差值。没有样本时上下界为空。奇数段宽可能让一对跨段，aligned 为假，只统计轮换对及其总量。以下字节均为应用读取计数，不能推导物理磁盘流量。

- archive_per_generation 在相邻两代中取同一非首位置，比较归档读取量。最后一代不完整时只用有对应位置的样本。
- read_per_pair 在每代去掉首对后做相邻差分，cut_per_pair 为其中切点文件部分，non_cut_per_pair 是逐对相减后的剩余增量。首对与第二对之间不作差。
- rotation_pairs 统计发生轮换的交易对数。rotation_read_bytes 和 rotation_archive_bytes 是这些对的全部对应读取量，包含业务工作，不能全算作轮换开销。初始对没有轮换时不计入。

## 两组证据

用 #392 保留的 60 轮原始数据做回归。六轮 41,527 对历史、4,096 帧段宽、300 秒样本，每轮有 3,950 个跨代差值，均为 34,760,544 B。每轮 5,994 个段内差值，均为 31,848 B，其中切点增加 14,880 B，剩余 16,968 B。两次轮换所在交易对的 GRO2 读取合计 382,592,336 B，归档读取合计 536,582,348 B。原吞吐失败记录保留。

本次另在 macOS 和 Linux Release 分别运行 256 对初始历史、8 帧段宽、每秒 10 对的独立见证测试。2 秒及 3 秒两轮各有 12、19 个跨代差值，均为 77,952 B。段内各有 10、14 个差值，仍为 31,848 B。

在 gro2_wal_v1.cpp 的 visit_verified_sealed 中，每代读取封存内容一次，前后各读 96 B 激活标记及 144 B 封存标记。两种实测均符合 21 × (段宽 × 404 + 2 × (96 + 144))。段内余量等于 21 × 808。相等关系为归因线索，尚未独立追踪全部调用点。不要据此删去核验。测试锁定历史样本的数值，不限制后续实现降低成本。

## 复现

```sh
set -e
for cfg in Release Debug; do
  cmake -S . -B ../slopes22-$cfg -DCMAKE_BUILD_TYPE=$cfg
  cmake --build ../slopes22-$cfg --parallel 6 --target gtrader_grc2_route_outbox_v1_test
  ctest --test-dir ../slopes22-$cfg --no-tests=error --output-on-failure -R '^gro2_worker_(auto_rotation|crash_before_gateway_publish)_v1$'
  GTRADER_GRC2_BENCHMARK_BINARY="$PWD/../slopes22-$cfg/gtrader_grc2_route_outbox_v1_test" python3 -B tests/gro2_persistent_soak_test.py
done
python3 -B tools/gro2_persistent_soak.py --binary ../slopes22-Release/gtrader_grc2_route_outbox_v1_test --build-type Release --output-dir ../slopes22-witness --history-format packed-varied-witness --history-pairs 256 --active-segment-frames 8 --durations 2 3 --rate 10
```

Linux 复用测试环境 GCC 13、临时 sysroot 和已配置的 CURL_INCLUDE_DIR、CURL_LIBRARY。四种配置各通过 CTest 2/2、报告和集成测试 43/43。未重新执行 300 秒门槛测试。
