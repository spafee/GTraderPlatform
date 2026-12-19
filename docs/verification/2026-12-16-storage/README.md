# G2W5 存储路径的同源离线对照

**20 对/秒门禁仍未通过。** 候选在 300 秒内完成 5,999 对。第 6,000 对在 300,008 毫秒完成，不能补计。最慢的完整滚动秒有 14 对。这里使用带仲裁和持久化确认的 GRO2 夹具，不能将其吞吐或服务时间用作内存交易路径的结果。

历史 5,983/6,000、滚动最低 9 来自提交 605cd11 的 G2W5 报告，SHA-256 为 c0e8571e05dae74e46b8b3551e1b12ecd6e48461ee531dea81f492d33a5fac4b。该次 300 秒试验的固定秒最低为 12，滚动最低起点为 265,264 毫秒。比较改动效果时使用下面同一提交的重测。

| 实测 | 秒 | 窗口内完成 | 固定秒最低 | 滚动秒最低 | 首次最低起点 ms | 最后完成 ms |
|---|---:|---:|---:|---:|---:|---:|
| 基线 | 30 | 600/600 | 19 | 18 | 20193 | 29999 |
| 基线 | 300 | 5937/6000 | 17 | 16 | 204173 | 303295 |
| 候选 | 30 | 600/600 | 19 | 17 | 12145 | 29986 |
| 候选 | 300 | 5999/6000 | 15 | 14 | 11268 | 300008 |

同源对照中，候选在 300 秒内多完成 62 对，但 30 秒和 300 秒的滚动最低分别减少 1 对和 2 对。两轮退出码均为 1。

## 300 秒请求开销

| 实测 | 每对读 MB | 其中提交位置 MB | 每对子进程 CPU ms | 每对仲裁 ms | 服务 p50 / p99 / p99.9 ms | Ready / Claim 排队 p99 μs |
|---|---:|---:|---:|---:|---:|---:|
| 基线 | 37.399 | 20.202 | 7.068 | 31.171 | 35.61 / 51.06 / 120.11 | 58.7 / 60.5 |
| 候选 | 34.488 | 17.317 | 6.504 | 28.437 | 33.92 / 48.78 / 98.54 | 59.4 / 61.2 |

两轮 6,000 对都执行 120,012 次子进程请求、144,016 次仲裁调用、12,000 次日志同步及 12,002 次见证同步，均完成两次轮换，前台归档比对均为 151,506,380 字节。候选请求读取量减少 7.78%，提交位置读取减少 14.28%，pread 次数减少 19.07%。另有 298 次完整巡检上报，合计 2,856,145,320 字节。请求数量和读量可逐对复查。耗时受共享主机调度影响，单次对照无法归因到某一个改动。

候选最慢窗口从第 226 对到第 239 对，仲裁用时中位数 40.55 ms，子进程往返中位数 51.93 ms。全程对应为 27.73 ms 和 34.73 ms。存储进程请求仍串行。父进程前、后半段 RSS 中位数从 23.22 MB 增至 25.92 MB，原报告标记 growing。未验证长期内存稳定性。

## 同一候选二进制的短时历史对照

每组均保留原门槛。表中列出 5 秒组，每组的 2 秒数据也在逐次指标中。MB 按十进制计量。

| 版本与历史对数 | 窗口内完成 | 滚动秒最低 | 每对读 MB | 每对 CPU ms | 服务 p99 ms | RSS 峰值 MB |
|---|---:|---:|---:|---:|---:|---:|
| G2W5 256 | 99/100 | 18 | 1.795 | 4.083 | 48.97 | 11.70 |
| G2W5 4,096 | 100/100 | 19 | 1.795 | 4.005 | 40.94 | 19.15 |
| G2W5 32,768 | 100/100 | 19 | 1.795 | 3.998 | 36.85 | 73.71 |
| G2W5 41,527 | 100/100 | 19 | 1.795 | 4.203 | 40.03 | 90.62 |
| G2W4 41,527 | 97/100 | 18 | 169.419 | 19.564 | 45.01 | 90.59 |

从 256 对增加到 41,527 对历史时，每对前台读取字节数不变。同时，RSS 峰值随历史规模增大。上述 G2W5 短测未发生轮换，仍会读取控制文件并执行独立巡检。G2W4 继续完整比对两份历史。两者的归档故障发现时点不同。

## 读路径和完整性边界

下列变更仅对显式启用的 G2W5 生效。

- 同一进程的单写者已经在选择活动段时核验代际、提交见证和完整索引。计划查找不再为进入内存索引额外读取一次提交位置文件。无论命中还是查无结果，活动日志全量比对前后各读一次，回复前再读一次。见证回调内部已在读取清单前确认同一见证，移除紧邻的重复检查。
- 每次新的权威头观测采用一次线性一致的区间读取，同时覆盖头与 `/fault`。只接受一条完整返回，逐一检查集群、修订、键、创建修订、修改修订、版本和含令牌的内容。存在否决、返回不全或不一致时锁定失败。写入的准备和提交仍经 CAS，轮换、重开、历史依赖和完整巡检保持原校验。未跨请求复用权威结果。G2W4 仍走原逻辑。

先在旧实现运行新增断言。模拟返回不完整区间时 `!writer.current()` 断言失败。独立 etcd 进程对照中，活动查询只读三次提交位置文件的断言也失败。新测试覆盖失联、部分返回、计数异常、跨集群、旧修订、错误键、版本、创建或修改修订、令牌不符与真实否决。进程测试保留 G2W4 和 G2W5 逐项结果比对，并核验活动读的三次提交位置读取和六次见证检查。

专项回归中，10 项 CTest、26 项 Python 测试均通过。三成员回环实验正常完成失去多数和恢复，存储故障注入及 G2W4、G2W5 模拟网关发布前的故障用例均通过。此处退出码为 0，独立统计的吞吐门禁仍为 1。

### 首次基线中断

首轮 before 与同用户的故障注入测试重叠。30 秒有 600 条，300 秒有 5,189 条，第 5,189 对在 305,866 ms 完成。随后夹具在 tests/grc2_route_outbox_v1_test.cpp 第 581 行触发断言，退出 -6，缺少完整报告。系统崩溃记录所示的存储线程调用链为 claim_fresh → RetirementPublicationFenceV1 → flock。最后一次完成到集群关闭约 5.07 秒，符合单命令 5 秒时限。同期 --quorum-faults 包含持有同一用户级锁的测试，现场栈不能确认具体持锁者。保留此次失败，以同一二进制串行重跑的 before2 作对照，未放宽时限或改锁。

## 口径和隔离

Apple M2，macOS 26.7.3，Apple Clang 21.0.0，CMake 4.4.3，Python 3.12.1，etcd 3.6.17。三个成员共用一台机器、一个文件系统和回环网络。每次新建空目录及独立集群。仅验证离线模拟路径，无法证明跨故障域存活、生产检测时限、恢复时间或交易端延迟。

原门禁由 tools/gro2_quorum_lab.py 驱动 tools/gro2_persistent_soak.py。41,527 对变化历史，活动段 4,096 帧，20 对/秒。每对经同一常驻进程完成 Ready 和 Claim。按 30 秒、300 秒内的完成时间统计，排空不补计。所有完整半开区间 [t,t+1000) 都须至少 20 对，t 每次前进 1 毫秒。固定整秒仅作诊断。任一门槛未通过，原工具返回 1。实验保留所有失败结果。

[原始完成时间](completion-ms.json) 是两次完整门禁逐对记录的 elapsed_ms，按 JSONL 原序抽取。以下独立枚举每个毫秒起点。输出依次为窗口内完成数、最小滚动秒计数及首次起点。

~~~sh
python3 - <<'PY'
from bisect import bisect_left
import json
for name, t in json.load(open("docs/verification/2026-12-16-storage/completion-ms.json")).items():
    stop = int(name.split("/")[1][:-1]) * 1000
    assert t == sorted(t) and len(t) == stop // 50
    print(name, bisect_left(t, stop), min(
        (bisect_left(t, k+1000) - bisect_left(t, k), k) for k in range(stop-999)))
PY
~~~

[逐次指标和文件摘要](observations.json) 保存同源前后对照、同一候选四档历史与全验对照。门禁摘要只在两个时长的样本均通过原工具完整性检查后产生。CPU 和读量均为存储子进程请求内累计。读取含活动日志、归档和控制字节，巡检另计。进程往返时间内含仲裁耗时。RSS 是父进程抽样峰值，排队时间分别按 Ready、Claim 统计。计量范围未包含 etcd 自身资源。

## 复现

基线提交为 bc62d58baf26a26668ffc569fa7b183f7ecd5418。基线可执行文件来自修改前的 Release 构建。候选在该提交的独立源码快照中仅替换以下四个文件。报告的工作树状态来自工具运行目录，可能包含并行开发的其他模块。二进制、原始报告和每个 JSONL 分别以 SHA-256 标识。对照所用源文件见 [校验清单](sources.sha256)。

30 和 300 秒试验从启动起使用 bc62d58b 的 gro2_persistent_soak.py，SHA-256 为 fff6c6cc6b2264052414c4ce7f37f14fec84b8f4f6fc82c672c60b5afc66588f。短时对照运行时工具已增加 storage_profile 字段，SHA-256 为 d691c685057496edaed97b73a4bc53b9fb621697b442cbfe535fd4f960d1bb22。核对过差异，两种版本的窗口、阈值和计数逻辑一致。

从本次候选所在的仓库根目录运行，设置 ETCD_DIR 指向含 etcd 与 etcdctl 的目录。每组串行运行，故障注入及其他同用户的发布锁测试不能与测量重叠。项目的用户级退役发布锁跨输出目录共享。

~~~sh
base=bc62d58baf26a26668ffc569fa7b183f7ecd5418
tmp=$(mktemp -d)
mkdir "$tmp/old" "$tmp/new"
git archive "$base" CMakeLists.txt applications runtime schemas examples tests tools third_party | tar -x -C "$tmp/old"
cp -R "$tmp/old/." "$tmp/new/"
for f in applications/ems/src/gro2_quorum_head_v1.cpp applications/ems/src/gro2_wal_v1.cpp \
         tests/gro2_quorum_head_v1_test.cpp tests/gro2_process_store_v1_test.cpp
do
    cp "$f" "$tmp/new/$f"
done
for version in old new
do
    cmake -S "$tmp/$version" -B "$tmp/$version-build" -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Release
    cmake --build "$tmp/$version-build" -j 3 --target gtrader_grc2_route_outbox_v1_test \
        gtrader_gro2_quorum_head_v1_test gtrader_gro2_process_store_v1_test gtrader_gro2_wal_v1_test
done
measure_gro2() {
    python3 -B "$lab" --etcd-dir "$ETCD_DIR" --build "$tmp/$1-build" \
        --output-dir "$tmp/$2" --soak --rate 20 --history-pairs "$3" --durations "$4" "$5" ${6-}
}
lab="$tmp/old/tools/gro2_quorum_lab.py"
measure_gro2 new after 41527 30 300 --tiered
measure_gro2 old before2 41527 30 300 --tiered
lab=tools/gro2_quorum_lab.py
for h in 256 4096 32768 41527
do
    measure_gro2 new "h$h" "$h" 2 5 --tiered
done
measure_gro2 new full 41527 2 5
ctest --test-dir "$tmp/new-build" --output-on-failure \
    -R '^(grc2_route_outbox_v1|gro2_(packed_archive_corruption|large_archive_corruption|wal|quorum_head|process_store|worker_auto_rotation|worker_crash_before_gateway_publish|process_witness_before_gateway_publish|loaded_rotation_crash)_v1)$'
GTRADER_GRC2_BENCHMARK_BINARY="$tmp/new-build/gtrader_grc2_route_outbox_v1_test" python3 -B tests/gro2_persistent_soak_test.py
python3 -B tools/gro2_quorum_lab.py --etcd-dir "$ETCD_DIR" --build "$tmp/new-build" --output-dir "$tmp/faults"
~~~
