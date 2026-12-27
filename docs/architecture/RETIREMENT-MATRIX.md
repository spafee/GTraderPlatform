# 退役业务对照

以 [#396](https://github.com/spafee/GTraderPlatform/issues/396) 的 140 个历史测试名为索引。迁移按仍有效的业务约束核对，旧路由的写盘顺序、claim 和旧授权协议不再实现。表中列出检查入口，不表示旧测试二进制重跑或已具备实盘等价性。资源隔离、全天长稳、异机接管对应 [Linux 第 6 至 8 项](../verification/linux-20261227/README.md)，须按受测提交独立留证。

- [业务组](../../tests/memory_business_group_v1_test.cpp) 的 scenario 覆盖内部 4 手、余量 4 手、撤余、迟到成交、改价和冲销。same_quote 核对共用行情的两笔委托与不同归属。verify_mixed_receipt 核对双边金额和丢回执查证。daily_capacity 的跨代恢复由 Ubuntu Release 强制执行。
- [插件部署](../../tests/durable_common_plugin_deployment_v1_test.cpp) 中的 memory_delivery、sparse_delivery 由工作流的受控插件步骤执行。[回归入口](../../CMakeLists.txt) 定义同名 CTest。接管模拟只检查进程行为。
- [依赖保护](../../tests/retired_routing_test.py) 限定只读适配。历史库仅供 archive_frame_v1、crossing_route_owner_v1 和 settlement_inbox_v1 验证旧凭证。其余消费者与无测试构建不得链接。保留历史样本用于重复、损坏和冲突反例。管理端同样检查 C++ 来源、服务、客户端、接口契约和部署脚本。前端依赖按声明和锁文件核对，排除本机安装目录、构建结果及浏览器测试输出。

| 原案例 | 处置 | 现行验证入口 | 核对内容 |
| --- | --- | --- | --- |
| `gro2_frame_v1` | 只读 | archive_frame_v1 | 校验历史帧和损坏拒绝 |
| `gro2_active_reads_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_history_reader_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_history_verifier_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_incremental_contract` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_large_archive_corruption_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_loaded_rotation_crash_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_local_owner_crash_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_local_storage_fault_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_check_timeout_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_checked_rotations_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_completion_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_event_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_loss_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_queued_mirror_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_queued_replica_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_queued_seal_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_queued_source_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_recovery_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_report_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_revoke_offer_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_seal_timeout_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_seal_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_monitor_stall_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_owner_reads_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_packed_archive_corruption_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_packed_history_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_process_store_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_process_witness_before_gateway_publish_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_protected_payload_fault_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_publication_gate_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_quorum_head_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_readers_crash_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_readers_event_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_refresh_admission_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_retained_seal_budget_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_sealed_event_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_tip_crash_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_tip_event_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_wal_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_witness_budget_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_worker_auto_rotation_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `gro2_worker_crash_before_gateway_publish_v1` | 退出 | archive_catchup、failures、wedged_primary | 旧存储、见证与监控协议退出，保留异步故障、原件及连续前缀检查 |
| `owner_causal_execution_loop_batched_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_durable_fill_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_full_execution_capacity_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_governed_qd1_recovery_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_interrupted_durable_fill_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_interrupted_fill_intent_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_live_qd1_recovery_replaced_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_live_qd1_recovery_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_live_qd1_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_missing_fill_hold_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_recovery_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_revoked_durable_fill_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_revoked_ingress_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_wrong_binding_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_wrong_candidate_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_causal_execution_loop_wrong_live_scope_v1` | 迁移 | memory_delivery、sparse_delivery、shared_feed_boundaries、continuous | 行情、授权、归属和在途预占，旧 QD1 门禁退出 |
| `owner_durable_boundary_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_gateway_stop_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_grc1_ack_lost_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_grc1_short_write_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_grc1_stop_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_grc1_sync_fault_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_invalid_execution_raw_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_outbox_stop_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_quiesce_inflight_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_quiesce_pending_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_ready_recover_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_reconciled_raw_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_recoverable_raw_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_replay_during_retirement_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_wrong_price_raw_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_durable_wrong_session_new_sequence_v1` | 迁移 | failures、archive_catchup、counter_discrepancy、wedged_primary | 不等提交，未知保持冻结，错序和冲突拒绝 |
| `owner_promoted_gro2_active_correction_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_active_replace_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_correction_anchor_revoked_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_correction_capacity_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_correction_revoked_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_correction_route_revoked_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_correction_witness_revoked_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_grouped_recovery_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_ingress_tamper_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_over_limit_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_ready_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_successive_correction_recovery_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_successive_corrections_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `owner_promoted_gro2_wrong_session_v1` | 迁移 | scenario、verify_mixed_receipt、group_takeover | 跨日更正与冲销、撤权、恢复和错配拒绝 |
| `trading_application_host_group_retained_gro2_backpressure_v1` | 退出 | rolling、live_prefix、archive_relay | 旧保留段退出，保留积压、恢复与前缀反例 |
| `trading_application_host_group_retained_gro2_recovery_v1` | 退出 | rolling、live_prefix、archive_relay | 旧保留段退出，保留积压、恢复与前缀反例 |
| `trading_application_host_backpressure_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_cross_domain_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_early_producer_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_execution_fault_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_cross_domain_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_dual_execution_fault_recovery_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_dual_execution_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_dual_recovered_fill_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_execution_recovery_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_load_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_parallel_execution_load_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_process_crash_under_load_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_process_crash_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_restart_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `trading_application_host_group_rotation_crash_v1` | 迁移 | continuous、many_accounts、restart、wedged_primary、counter_host_loss_v1 | 多分区与进程级故障，真实硬隔离、长稳和整机另验 |
| `crossing_gro2_migrated_residual_v1` | 迁移 | scenario、continuous、withdrawal | 双边撮合、剩余量外发、撤余与未发撤回，旧 Outbox 退出 |
| `crossing_gro2_migrated_shared_residual_v1` | 迁移 | scenario、continuous、withdrawal | 双边撮合、剩余量外发、撤余与未发撤回，旧 Outbox 退出 |
| `crossing_gro2_route_outbox_v1` | 迁移 | scenario、continuous、withdrawal | 双边撮合、剩余量外发、撤余与未发撤回，旧 Outbox 退出 |
| `causal_recovery_cancel_then_fill_v1` | 迁移 | same_quote、scenario、verify_mixed_receipt | 迟到成交、跨日冲销、重开及单次入账 |
| `causal_recovery_correction_then_cancel_v1` | 迁移 | same_quote、scenario、verify_mixed_receipt | 迟到成交、跨日冲销、重开及单次入账 |
| `causal_recovery_correction_then_durable_cancel_v1` | 迁移 | same_quote、scenario、verify_mixed_receipt | 迟到成交、跨日冲销、重开及单次入账 |
| `causal_recovery_pending_cancel_v1` | 迁移 | same_quote、scenario、verify_mixed_receipt | 迟到成交、跨日冲销、重开及单次入账 |
| `causal_recovery_v1` | 迁移 | same_quote、scenario、verify_mixed_receipt | 迟到成交、跨日冲销、重开及单次入账 |
| `causal_settlement_live_qd1_restart_v1` | 迁移 | same_quote、scenario、verify_mixed_receipt | 迟到成交、跨日冲销、重开及单次入账 |
| `causal_settlement_live_qd1_v1` | 迁移 | same_quote、scenario、verify_mixed_receipt | 迟到成交、跨日冲销、重开及单次入账 |
| `causal_settlement_wrong_session_v1` | 迁移 | same_quote、scenario、verify_mixed_receipt | 迟到成交、跨日冲销、重开及单次入账 |
| `grc2_trade_stream_authenticated-tcp_v1` | 迁移 | transport、trade_report_wire | Unix、TCP 和认证 TCP 的身份、归属及重复拒绝 |
| `grc2_trade_stream_tcp_v1` | 迁移 | transport、trade_report_wire | Unix、TCP 和认证 TCP 的身份、归属及重复拒绝 |
| `grc2_trade_stream_unix_v1` | 迁移 | transport、trade_report_wire | Unix、TCP 和认证 TCP 的身份、归属及重复拒绝 |
| `grc2_causal_flow_quote_bus_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `grc2_causal_flow_quote_tcp_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `grc2_causal_flow_quote_unix_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `grc2_causal_flow_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `live_qd1_grc2_route_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `live_qd1_replaced_before_claim_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `live_qd1_replaced_before_ingress_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `live_qd1_restart_after_claim_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `live_qd1_restart_before_claim_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `live_qd1_resume_after_claim_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `live_qd1_resume_before_claim_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `live_qd1_wrong_quote_epoch_v1` | 迁移 | memory_delivery、sparse_delivery、transport、restart | 行情绑定、撤权与重开，旧 claim 和外发链退出 |
| `async_grc1_outbox_gateway_v1` | 退出 | retired_routing_test.py、memory_business_dependencies_v1 | 移除旧提交、存储和基准路径，禁止回接 |
| `durable_grc1_route_outbox_v1` | 退出 | retired_routing_test.py、memory_business_dependencies_v1 | 移除旧提交、存储和基准路径，禁止回接 |
| `grc2_commit_gate_v1` | 退出 | retired_routing_test.py、memory_business_dependencies_v1 | 移除旧提交、存储和基准路径，禁止回接 |
| `grc2_route_outbox_v1` | 退出 | retired_routing_test.py、memory_business_dependencies_v1 | 移除旧提交、存储和基准路径，禁止回接 |
| `in_memory_execution_comparison_v1` | 退出 | retired_routing_test.py、memory_business_dependencies_v1 | 移除旧提交、存储和基准路径，禁止回接 |
| `partition_storage_owner_v1` | 退出 | retired_routing_test.py、memory_business_dependencies_v1 | 移除旧提交、存储和基准路径，禁止回接 |
| `ingress_projection_bridge_v1` | 迁移 | verify_mixed_receipt、daily_capacity | 核对来源序列、订单归属、更正和下游回执 |
