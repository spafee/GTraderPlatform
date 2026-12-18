# 柜台核账结果与策略归属使用同一截止点

2026-12-18 · [#337](https://github.com/spafee/GTraderPlatform/issues/337) · 离线模拟，基于 [#356](https://github.com/spafee/GTraderPlatform/pull/356) 的 `d2889234`。本批次独立于后台日志改动。

## 账户核对

[恢复适配器](../../../applications/execution_projection/src/counter_recovery_v1.cpp)已核验委托、逐笔成交、持仓和资金。原接口保留了后续报单预算，调用方只能回看自己提供的资金和持仓。现在成功恢复后可以通过 `CounterRecoveryV1::account_cut` 取回同一截止点的核账结果。它和逐笔成交、策略归属、母单查询共用一次发布和同一账户校验。只保存每次恢复的一份已核结果，无需逐笔持久化或增加热链路调用。

- 账户的经纪商、投资者、投资单元、交易所、合约、资金账号、币种、业务类型和交易日必须全部相符。返回的只读指针随恢复对象销毁失效。调用方随后改写原始快照或授权内容不会改写核账结果。
- `cash_only_order_limit` 表示在固定开仓模型下，以已扣除存量冻结的可用资金，按每手保证金、每手手续费和每单手数计算的整单上限。未扣除其他额度、槽位和授权限制。此值只用于解释截止时的预算，不随新成交和撤单变化，禁止用于实时放行。
- 仅在全部核对和要求的网关绑定成功后发布。失败的接管继续遵守原先的防回退限制，外部看不到半成品。带合并委托的恢复只能查账。新发送端仍需独立失权证据和发送授权。历史行情决策不补发。

## 用例

[资金测试](../../../tests/counter_recovery_v1_test.cpp)以期初 132、每手保证金 10、每手手续费 1、成交 5 手、挂单 3 手为例。余额 127，已用保证金 50，冻结保证金 30，冻结手续费 3，可用 44。每单 4 手，可用金额刚好覆盖 1 单。另有零可用、零手续费、待计手续费差一个最小货币单位等边界。

分别改变 8 个持仓字段和 7 个资金字段，每次只加 1，均须拒绝恢复。另核对 9 种作用域错配、原始输入被清除、接收端容量不足及逐次分配失败。独立[接管测试](../../../tests/counter_cold_takeover_v1.cpp)在策略和母单场景中同时核对账户、截止点和分摊结果，继续禁止查询端获取发送权。

[字段表](../../interfaces/COUNTER_RECOVERY_FIELDS_V1.csv)和[逐项说明](../../architecture/COUNTER-RECOVERY-ADAPTER.md)的第 25 项已更正。紧凑编号下本地拒单不消耗报单槽位，[实时准入](../../../applications/execution_projection/src/in_memory_execution_v1.cpp)与[重放](../../../applications/execution_projection/src/memory_reports_v1.cpp)均以意图号构建独立的 Risk 与 OMS 收据键。[拒单再报测试](../../../tests/counter_dense_recovery_v1_test.cpp)覆盖同一槽位前一次被拒、下一次成功及收据耗尽后仍可撤单。其他保护布局仍使用报单事件号。

```sh
python3 -B docs/verification/2026-12-18-counter-cut/verify.py
out=$(mktemp -d)
for mode in Release Debug
do
  cmake -S . -B "$out/$mode" -DCMAKE_BUILD_TYPE="$mode" \
    -DGTRADER_MEMORY_SIM_ONLY=ON -DCMAKE_DISABLE_FIND_PACKAGE_CURL=TRUE
  cmake --build "$out/$mode" --parallel 4
  ctest --test-dir "$out/$mode" --output-on-failure
done
```

字段核对覆盖 17 项柜台来源、12 项可重建、11 项独立保留和 4 项可舍弃内容的编号、名称与分类。代码测试使用单账户、定额保证金、零期初持仓和纯开仓模型。未验证实际柜台能否逐项返回，也未验证生产切换、整机故障或实时可用资金。

## 验证结果

macOS 的 Debug、Release 各通过内建 Runtime 的内存测试 58 项、单独安装前的 Runtime 测试 28 项及安装后的隔离消费测试 32 项。两种配置分别执行 [79 项清单验证](../../../tools/verify_memory_delivery_v1.py)，构建输入摘要均为 `20648deb55aaf4082bc58051e3530c32da134313c64c7671643358df3cdf2245`。

在无目录的普通模拟中，本地仍可交付新的模拟请求，但无法获得柜台接收许可。新成交后，活动持仓由 5 增至 6。账户核账截面仍显示原有 5 手、可用 44 和整单上限 1。实际额度用完后新单继续被拒绝。带策略目录的纯查询端不能报撤单。

[内存规模测试](../../../tests/memory_scale_v1_test.cpp)使用上述 Release 隔离构建，无旁路消费者。按单、合、合、单、单、合的顺序分别运行 `--dense-million` 和 `--pooled-million`。每轮 100 万条行情，末尾 16,384 条各产生一笔报单和一笔成交，积压 32,768 条待交付事实。交易和接收线程各自检查受测范围内无堆分配和释放。每个窗口取 2,048 笔的 P99，表内为三轮中位数，单位微秒。[逐轮测量](scale.csv)列出全部窗口。

| 模式 | 256 笔后路由 | 8,192 笔后路由 | 14,336 笔后路由 | 最后窗口模拟往返 |
| --- | ---: | ---: | ---: | ---: |
| 单一归属 | 2.000 | 2.334 | 1.917 | 7.375 |
| 合并委托 | 1.625 | 1.458 | 2.208 | 5.416 |

往返含两线程同步、模拟柜台接收和回报应用。没有真实网络和磁盘时延。抽样波动不能用于排序两种模式，也不代表后台存储吞吐或生产时延承诺。
