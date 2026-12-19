# 全内存交易应用集成与回演联测

基线为 main 95049432 和 #371 eed14e5f。应用取自 #370 60c0cbf7 的
tools/memory_delivery_v1.txt。该清单用于独立消费，包含未改动的头文件，
不直接作为合并清单。主干保留原有成交账本和持久入口实现。将旧调用方的
行情、风控、路由、入口流和模拟成交定义改为引用共同定义，避免两套类型或
重复链接。接收端租约与旁路恢复为模拟应用依赖，不加入公共 SDK 安装面。
主干构建仍执行原持久化测试，未带入 GRO2 历史归档和远程仲裁改动。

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

独立消费默认只要求 #371。额外的回演联测须显式启用并使用含 #372 的 SDK。
测试在 Event Loop 回调中重算行情决策、路由和风险预占，通过 try_report 和
try_cancel 应用模拟柜台事件。录制的请求只用作比对，不再次注入。交易端没有
接入真实网关。行情 A 触发十手委托，受理后行情 B 不发单。首笔四手成交和
撤单请求同刻，分别验证两种合法次序。再成交两手，撤成四手。保留四手预占
保护迟到成交，不作最终资金释放。故意改错第 4 条预占必须在该处停止。

只覆盖单日单分区的内存场景。正式合并前仍需独立评审。合入后须重新验证
主干、安装消费、目标依赖与热路径。真实柜台、物理断电和存储吞吐另行验收。
