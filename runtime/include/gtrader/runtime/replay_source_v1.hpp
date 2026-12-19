#pragma once

#include <gtrader/runtime/owner_archive_v1.hpp>

#include <utility>

namespace gtrader::runtime {

// Keep an independently supplied seal and its verified rows together.
// Experiments can be inspected but cannot enter an exact replay session.
template<class Input,class Observation> class ReplaySourceV1 {
  using Record=OwnerRecordV1<Input,Observation>;
  friend class OwnerReplayV1<Input,Observation>;
  ReplaySealV1 seal_;
  std::vector<Record> rows_;

  ReplaySourceV1(ReplaySealV1 seal,std::vector<Record> rows)
      :seal_(seal),rows_(std::move(rows)) {}
public:
  ReplaySourceV1(ReplaySourceV1&&)=default;

  template<class Codec>
  [[nodiscard]] static std::optional<ReplaySourceV1> load(
      const std::filesystem::path& path,ReplaySealV1 seal,Codec&& codec) noexcept {
    try {
      // Construct the low-level reader's by-value codec inside this guard.
      auto rows=load_owner_archive_v1<Input,Observation>(
          path,seal.manifest,seal,std::forward<Codec>(codec));
      if (!rows) return std::nullopt;
      return ReplaySourceV1(seal,std::move(*rows));
    } catch (...) { return std::nullopt; }
  }
  [[nodiscard]] const ReplayManifestV1& manifest() const noexcept { return seal_.manifest; }
  // For inspection and explicit fault experiments only. Detached records
  // do not retain the manifest or prove an exact reproduction.
  [[nodiscard]] const std::vector<Record>& records() const noexcept { return rows_; }
};

template<class Input,class Observation>
OwnerReplayV1<Input,Observation>::OwnerReplayV1(
    ReplayManifestV1 requested,const ReplaySourceV1<Input,Observation>& source) {
  if (requested.experiment || requested!=source.manifest()) {
    error_={1,"manifest"};
    return;
  }
  rows_=std::vector<Record>(source.rows_);
  error_=validate(requested.scope,source.seal_.cut);
}

} // namespace gtrader::runtime
