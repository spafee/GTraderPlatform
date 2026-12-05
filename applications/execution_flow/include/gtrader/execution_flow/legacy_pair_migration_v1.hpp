#pragma once

#include <gtrader/execution_flow/legacy_pair_quarantine_v1.hpp>

namespace gtrader::execution_flow {

enum class LegacyPairMigrationStatusV1 : std::uint8_t {
  Published, Replay, Missing, InvalidEvidence, Conflict, Corrupt, IoError
};

struct LegacyPairMigrationRecordV1 {
  std::filesystem::path inventory_path;
  std::uint64_t inventory_device{},inventory_inode{};
  LegacyPairQuarantineEntryV1 source;
  PairBindingV3 archived_route;
};

struct LegacyPairMigrationRecoveryV1 {
  LegacyPairMigrationStatusV1 status{LegacyPairMigrationStatusV1::IoError};
  std::optional<LegacyPairMigrationRecordV1> record;
};

[[nodiscard]] std::filesystem::path legacy_pair_migration_record_path(
    const std::filesystem::path& directory,std::uint64_t tenant,
    std::uint64_t command);

// Confirm the immutable record and its directory entry on the storage worker.
// Call verifies_legacy_pair_migration before relying on any economic evidence.
[[nodiscard]] LegacyPairMigrationRecoveryV1 recover_legacy_pair_migration(
    const std::filesystem::path& directory,std::uint64_t tenant,
    std::uint64_t command);

[[nodiscard]] bool verifies_legacy_pair_migration(
    const LegacyPairMigrationRecordV1& record,
    const DurablePairRecovery& pair,const LegacyPairQuarantineReaderV1& inventory,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const DurableIngressSourceRegistry& registry,
    const DurableInternalPairRouteV1& route);

// Add one record to a durably provisioned dedicated directory. The archived route
// must come from retained EMS evidence. This operation issues no OMS command.
[[nodiscard]] LegacyPairMigrationStatusV1 persist_legacy_pair_migration(
    const std::filesystem::path& directory,
    const DurablePairRecovery& pair,const LegacyPairQuarantineReaderV1& inventory,
    const PairBindingV3& archived_route,const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const DurableIngressSourceRegistry& registry,
    const DurableInternalPairRouteV1& route,std::function<int(int)> sync={});

} // namespace gtrader::execution_flow
