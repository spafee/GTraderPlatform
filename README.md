# GTraderPlatform

> 全项目所有现有及新增功能的性能验收只看 GitHub Actions 托管 Ubuntu Release。macOS、.4、.5 和其他环境仅提供性能诊断，不参与通过或否决。见[统一验收规则](docs/architecture/CURRENT.md#全项目性能验收)。

> [ADR 0047](docs/architecture/ADR-0047-RECOVERY-AND-RATES.md) 规定分段计费、历史更正、增量恢复与联合负载，承接 [ADR 0046](docs/architecture/ADR-0046-RUNTIME-BOUNDS.md) 的资源和故障边界。[ADR 0043](docs/architecture/ADR-0043-CONTINUOUS-APPLICATION.md) 的 A1–A8 已随 #474 交付，与 [ADR 0042](docs/architecture/ADR-0042-CONTROLLER.md) 一同保留为回归基线。Linux 第 6–8 项由独立任务验收。

> [ADR 0039](docs/architecture/ADR-0039-MEMORY-CONVERGENCE.md) 规定归档进度、历史兼容隔离及双平台功能与 Ubuntu 性能验收。

> [ADR 0038](docs/architecture/ADR-0038-ORDER-CAPACITY.md) 更新容量约束，默认 50 万个活跃槽位。旧的固定事件上限已取消。

> [ADR 0037](docs/architecture/ADR-0037-CONTINUOUS-MEMORY.md) 支持多账户、多策略、多合约连续接单，同一账户共享预占额度。

> [ADR 0036](docs/architecture/ADR-0036-MEMORY-BUSINESS-GROUP.md) 更新插件、交叉撮合余量、跨日更正与分组恢复的离线迁移范围。旧账本仍然隔离。

> 全内存交易为唯一目标。订单和回报统一异步持久化，GRO1、GRO2 外发与滚动吞吐专项已退役。见 [ADR 0034](docs/architecture/ADR-0034-MEMORY-ONLY-EXECUTION.md) 和 [ADR 0035](docs/architecture/ADR-0035-RETIRE-GRO1.md)。

**任务入口**　[当前架构、优先级与交付条件](docs/architecture/CURRENT.md) · [GitHub 架构交接 #337](https://github.com/spafee/GTraderPlatform/issues/337) · [协作约定](AGENTS.md)

Global Trading Platform · 全球统一交易平台

> 项目阶段：架构与原型集成阶段。此仓库尚不代表已具备真实交易或生产部署能力。

[离线测试服务器与内存预检](docs/verification/2026-12-22-slot-handoff/DAILY.md)

## 建设目标

GTraderPlatform 以 **完整、可运行、可持续演进的全球交易系统** 为最终目标。建设工作分成三条同步推进的主线：

1. **业务功能架构**：系统定位、能力地图、模块职责与边界、业务流程、数据及状态所有权。
2. **C++ 技术底座**：Trading Runtime、事件驱动、通信、分区状态、持久化、回演、插件化、容灾、灰度升级。
3. **业务应用系统**：逐步实现并集成行情、策略、做市、OMS、EMS、风险、网关、执行事实、持仓投影与下游接口。

全局数据模型与模块接口契约是贯穿三条主线的核心交付物。

**平台支持约束：** macOS 与 Linux。C++ 功能变更需要在两种系统上完成构建与测试，验证范围和当前结果按[项目架构总纲](docs/architecture/PROJECT_CHARTER.md)记录。

## 业务范围与边界

面向多资产、多市场、境内外交易，支持自营、做市、策略执行、场外衍生品对冲和经批准的经纪执行能力复用。投资决策、OTC 产品全生命周期、权威清算结算及经纪客户业务控制不由交易执行平台直接替代。各业务的账户、权限、风控及数据必须按适用规则隔离。

## 目标工程结构

```text
docs/
  business/         # 能力地图、模块边界、业务流程
  data-model/       # 领域模型、数据字典、Schema
  interfaces/       # 命令、事件、API、契约及兼容性
  architecture/     # 运行架构、ADR、部署、可靠性与性能
schemas/            # 版本化的跨模块数据契约
runtime/            # C++ Trading Runtime
applications/       # OMS、EMS、Risk、Strategy、MarketData...
gateways/           # 交易所/Broker/OTC 接入适配
tests/              # 单测、集成、故障注入、契约测试
benchmarks/         # 性能基准
examples/           # 端到端模拟场景
.github/workflows/  # CI
```

目录为目标结构，**尚未全部创建或实现**，以后根据实际代码演进调整。

## 研发原则

- 以真实交易场景驱动功能设计和技术架构，业务域与部署单元分开建模。
- 明确每个模块负责/不负责、权威状态、输入输出、失败语义、排序与幂等要求。
- 统一语义，区分高性能进程内结构、跨模块交换 Schema、外部协议。
- C++ 业务应用应通过 Runtime SDK 获取基础能力；生产安全检查不得被插件绕过。
- 对代码、性能及高可用性只报告实际完成的构建与验证，禁止将 POC 视为生产就绪。
- 通过分支、PR、CI 和 ADR 跟踪设计及代码变更。

## 独立构建 Trading Runtime

C++20 SDK 可直接从 `runtime/` 构建和安装。外部 CMake 项目使用
`find_package(GTraderRuntime CONFIG REQUIRED)` 和 `GTraderRuntime::runtime`。
构建、版本及支持范围见 [Trading Runtime SDK](runtime/README.md)。
组件职责和验证标准见 [Runtime 基础架构](docs/architecture/TRADING_RUNTIME_FOUNDATION.md)。

平台也可使用独立安装的 SDK。配置平台时加上
`-DGTRADER_USE_INSTALLED_RUNTIME=ON`，并通过 `CMAKE_PREFIX_PATH`
指定 SDK 安装目录。常规平台构建直接使用仓库内的 Runtime 源码。

### 复核最小交付

从仓库根目录运行。先独立构建并安装同一配置的 SDK，再由[交付脚本](tools/verify_memory_delivery_v1.py)按[源码清单](tools/memory_delivery_v1.txt)建立隔离工程。`--with-replay` 额外加入回演测试并比对安装的 Runtime 头文件。脚本生成逐文件摘要，核对已注册测试后执行。

```sh
work=$(mktemp -d)
cp -R runtime "$work/runtime"
cmake -S "$work/runtime" -B "$work/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$work/build" --parallel 4
ctest --test-dir "$work/build" --output-on-failure --no-tests=error
cmake --install "$work/build" --prefix "$work/sdk"
python3 -B tools/verify_memory_delivery_v1.py --with-replay \
  --sdk "$work/sdk" --work "$work/delivery" --config Release --jobs 4
python3 -B tests/retired_routing_test.py
```

保留 `$work/delivery/sources.sha256` 供按提交复核。最小交付覆盖不依赖厂商数据头的离线协议回归。[五柜台联合负载](docs/interfaces/COUNTER_LOAD_V1.md)与管理端候选单独构建、单独验收。历史只读适配的保留依据见[退役对照](docs/architecture/RETIREMENT-MATRIX.md)。

## 资料基线

之前已有 GTEP Runtime v0.2–v0.6 的离线原型资料，**尚未作为此仓库中的集成代码基线提交**。导入时需检查历史源码、构建方式、许可证及测试，再建立可复现基线。

见 [项目架构总纲](docs/architecture/PROJECT_CHARTER.md) 与 [模块边界工作规范](docs/business/MODULE_BOUNDARIES.md)。
