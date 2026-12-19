# 全内存交易应用集成与回演联测

应用基于 #374 291818f9，依赖 #371 eed14e5f。最初的应用提取与 #374
重叠，已统一采用 #374 的代码、单写入器和同步期间变更检测。增量只保留
可选业务测试、构建选项及本文档。独立 SDK 和应用的边界见
[全内存交易边界](MEMORY-TRADING-BOUNDARIES.md)。

## 独立复核

#338 0a71321f 的文件校验改用公共流式 CRC，长度、身份和前后状态核验仍在。
原测试用逐位算法覆盖跨 8192 字节边界的前缀。#371 的索引移动和交换一起
转移节点、根与计数。队列预读先验证当前消费者和已发布范围，再计算偏移。
两项可以在临时工作树联合验证。此处的源码检查和组合构建不代替独立审批。

在应用分支根目录运行。以下命令只在临时目录组合候选。运行前确保本地已有
相应提交。使用独立构建目录，保证消费者只从指定前缀加载已安装的库。

```sh
set -eu
out=$(mktemp -d)
git archive eed14e5f runtime | tar -x -C "$out"
git diff 95049432 0a71321f -- runtime | (cd "$out" && git apply)
git diff 95049432 b429d5d0 -- runtime | (cd "$out" && git apply -C1)
cmake -S "$out/runtime" -B "$out/sdk-build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$out/sdk-build" --parallel 4
ctest --test-dir "$out/sdk-build" --output-on-failure
cmake --install "$out/sdk-build" --prefix "$out/sdk"
python3 -B tools/verify_memory_delivery_v1.py --sdk "$out/sdk" --work "$out/client" --config Release
cmake -S . -B "$out/joint" -DCMAKE_BUILD_TYPE=Release -DGTRADER_MEMORY_SIM_ONLY=ON \
  -DGTRADER_USE_INSTALLED_RUNTIME=ON -DCMAKE_PREFIX_PATH="$out/sdk" -DGTRADER_TEST_OWNER_REPLAY=ON
cmake --build "$out/joint" --target gtrader_memory_owner_replay_v1_test --parallel 4
ctest --test-dir "$out/joint" -R '^memory_owner_replay_v1$' --output-on-failure
```

## 业务路径

独立消费默认只要求 #371。安装消费联测须显式启用并使用含 #372 的 SDK。
使用源码 Runtime 的全新构建在检测到回演头文件时默认启用。
测试在 Event Loop 回调中重算行情决策、路由和风险预占，通过 try_report 和
try_cancel 应用模拟柜台事件。录制的请求只用作比对，不再次注入。交易端没有
接入真实网关。行情 A 触发十手委托，受理后行情 B 不发单。首笔四手成交和
撤单请求同刻，分别验证两种合法次序。再成交两手，撤成四手。保留四手预占
保护迟到成交，不作最终资金释放。故意改错第 4 条预占必须在该处停止。

只覆盖单日单分区的内存场景。正式合并前仍需独立评审。合入后须重新验证
主干、安装消费、目标依赖与热路径。真实柜台、物理断电和存储吞吐另行验收。

## 12 月 19 日联合检查

联合树 5771ec57 固定 #373、#372、#338 三个父提交，#373 已包含 #374 和
#371。分支保留两套 SDK 示例与打包测试。使用 CTest 3.21 及以上生成 JUnit，
对源码构建、安装消费和不含公共 Runtime 源头文件的独立消费，分别要求
memory_owner_replay_v1 恰好执行一次且通过。完整测试集合再单独执行。
独立消费还核对关键安装头文件内容与本次检出一致。SDK 只从本次构建的
安装前缀选择，不从旧版工作区借用缺失的类型。

在联合分支根目录，使用上文相同的独立构建目录和安装前缀，可直接运行
`python3 -B tools/check_owner_replay_v1.py "$out/joint"`。独立消费工具增加
`--with-replay` 时会从当前检出暂存该业务测试。运行
`python3 -B tests/check_owner_replay_v1_test.py` 验证缺项、错名、禁用、跳过
和失败均不能通过。联合检查保留单分区模拟边界，仍需独立审批和主干复验。
