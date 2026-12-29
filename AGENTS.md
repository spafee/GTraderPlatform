# GTraderPlatform 任务入口

> 全项目所有现有及新增功能的性能验收只看 GitHub Actions 托管 Ubuntu Release。macOS、.4、.5 和其他环境仅提供性能诊断，不参与通过或否决。见[统一验收规则](docs/architecture/CURRENT.md#全项目性能验收)。

> [ADR 0051](docs/architecture/ADR-0051-DAILY-FAILOVER.md) 规定日交易进程故障收权、独立组恢复、改单凭据和三槽多日结算。原始凭据不全时保留冻结。

> [ADR 0045](docs/architecture/ADR-0045-KERNEL-RUNTIME.md) 规定 K1–K8 与 R1–R8 的多户结算、原生通知、跨进程检查点、回演及性能要求。

> [ADR 0043](docs/architecture/ADR-0043-CONTINUOUS-APPLICATION.md) 规定 A1–A8 持续交易、完整应用负载、跨段只读核账和监控契约。第 6–8 项由独立 Linux 任务负责。沿用 [ADR 0042](docs/architecture/ADR-0042-CONTROLLER.md)。

所有开发、测试、评审和每日增量任务先读[当前架构与派工](docs/architecture/CURRENT.md)，再核对 GitHub [交接总单 #337](https://github.com/spafee/GTraderPlatform/issues/337)、对应子单、最新 main 和开放 PR。旧工作树、旧任务说明、历史验收报告与现行架构冲突时，按现行架构重新划分工作。发现冲突先在交接中注明，不沿旧链路继续提交。

- 旧测试按[迁移对照](docs/architecture/RETIREMENT-MATRIX.md)查找现行回归。新结算从共享截止读取，采用 prepare_current。[Linux 验收记录](docs/verification/linux-20261227/README.md)以受测提交为准。第 6 项补隔离缺口，第 7 项已在 0fa983a8 通过，第 8 项已做[三机进程演练](docs/verification/linux-399-1229/README.md)，独立物理故障域和整机接管仍待验。
- 唯一交易路径为全内存交易、异步持久化。GRO1、GRO2 外发和专属专项已退役。禁止以可靠性、兼容或性能为由恢复同步存储门禁、重复外发或历史开仓权。
- 开工前确认缺口、依赖和文件范围。核查已有 PR，避免重复修改。仅在隔离工作树内提交本任务的文件。候选能力与已合入能力分列。
- 仅离线模拟。未决保留冻结，禁止盲重发。每次交接写明对应任务、实际提交、验证环境、未覆盖风险和下一步。不得用本机回环代替异机接管、短测代替全天或以未运行作通过。
- 按仓库交付约定提交 Draft PR。核实本次合并授权、适用验证和评审后再合入，主干另验。
