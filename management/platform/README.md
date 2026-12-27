# 离线管理明细读取

`manager_inspect RUN SCENARIO` 只读取已停止的连续模拟运行目录、同级 `RUN.control` 和原场景文件。它复用内核的独立回演与结算回执查询。运行前停止所有相关写入。不要将该程序挂接到交易线程。

## 独立构建和验证

在仓库根目录使用 CMake 3.20 以上、C++20 和 Python 3.9 以上运行以下命令。

```sh
cmake -S management/platform -B build-reader -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build-reader --parallel 2
ctest --test-dir build-reader -R '^manager_inspect$' --output-on-failure --no-tests=error
```

只构建读取器时可用 `-DBUILD_TESTING=OFF` 和 `--target manager_inspect`。根工程的普通构建复用 `gtrader_continuous_sim` 测试同一个读取器。

## 明细格式

- `manager_inspect RUN SCENARIO` 保持已有管理端逐行比对的字段及取值，限两位小数的 USD。结束行增加汇总字段。原记录复查或缺失回执补查必须沿用同一明细格式。
- `manager_inspect RUN SCENARIO --extended` 另列币种和精度、委托意图、发送及受理状态、柜台来源与修订标识，供新消费者核账。不得把已有记录原地改成扩展格式，或跳过字段差异核对。
- 两种格式共用同一次回演和相同的冻结判定。未知选项直接拒绝。

## 结果边界

- 标准输出为每行一个 JSON 对象，整数以十进制字符串保存。消费端应暂存全部明细，读到唯一的末行 `kind=end`、到达文件尾且进程正常返回 0 后才可采用。尾段或最终截止核对失败时丢弃整个结果。
- 每行携带交易日、账户、代次、段号和截止。扩展格式按来源身份把柜台 `fill` 与 `effective` 的原成交关联。原始价格和数量不被改写，更正保留最后一次生效的来源及前序版本。委托提交、受理、撤单请求和撤单确认分列。
- `basis=segment_projection` 表示各段的只读投影。资金和逐单金额按段内凭据及币种最小单位核对，不能累加各段可用余额。该格式没有完整的日终费率表、今昨仓结转或跨日历史更正链，不能据此证明 [ADR 0047](../../docs/architecture/ADR-0047-RECOVERY-AND-RATES.md) 的日终账簿已上场。
- `frozen=1` 时保留冻结。回执缺失或冲突会计入 `unknown` 或 `conflicts`，未确认段的成交量计入 `unsettled_lots`，在途委托量单列为 `frozen_lots`。关闭截止缺失时，即便各段都已确认，结果也保持冻结。任何历史结果均不授予发送、重试或记账权限。
