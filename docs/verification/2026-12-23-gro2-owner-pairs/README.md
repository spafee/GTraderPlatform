# GRO2 逐对读取与计时核验

关联 #337、#396、#398。从冻结快照 f2fdcfea 拆出离线 GRO2 独立见证全读测试。只修改测试与注册，交易热链路无改动。

普通对比较 21 次历史前缀，轮换对 39 次。每对核对七段耗时之和、见证同步、读量及未决数。macOS 和 Linux .4 的 Debug、Release 各通过定向 CTest 3/3 与 Python 43/43。

三文件均为部分提取，剩余模式保留待审。未验收滚动 20 对/秒、恢复时间或生产故障域。

## 拆分与回退

以 ee615fda 为基线。CMakeLists.txt 仅注册 gro2_owner_reads_v1，tests/grc2_route_outbox_v1_test.cpp 复用既有时钟与端点，补齐 Ready 前、Ready 到 Claim、Claim 后三个间隔。tests/gro2_owner_reads_v1_test.py 只迁移 packed-varied-witness 基本场景，按主干全读实现核对字节数。其余见证模式及监控不随本次迁移。可整体回退该提交，无数据迁移。

## 离线复现

在两个平台分别令 cfg 为 Debug、Release，Linux 使用已有 GCC 13 工具链配置。每组用 256 条历史记录，前缀 24994 字节，段宽 8、16、4096 各 20 对，轮换分别为 4、2、0 次。四组均实际执行，无跳过。

```sh
cmake -S . -B ../pairs23-$cfg -DCMAKE_BUILD_TYPE=$cfg $extra
cmake --build ../pairs23-$cfg --parallel 6 --target gtrader_grc2_route_outbox_v1_test
ctest --test-dir ../pairs23-$cfg -V --no-tests=error -R '^gro2_(owner_reads|worker_auto_rotation|worker_crash_before_gateway_publish)_v1$'
GTRADER_GRC2_BENCHMARK_BINARY="$PWD/../pairs23-$cfg/gtrader_grc2_route_outbox_v1_test" python3 -B tests/gro2_persistent_soak_test.py
```
