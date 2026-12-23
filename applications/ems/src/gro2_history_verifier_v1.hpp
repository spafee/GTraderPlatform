#pragma once
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace gtrader::ems::detail {

bool same_times(const struct stat&,const struct stat&) noexcept;

// Rotation keeps the previous watch alive until the new scan completes.
// Its only operation is to veto. It carries no files or authorization.
class HistoryVeto {
  friend class HistoryCustody;
  friend class Gro2HistoryVerifierV1;
#if defined(__linux__) || defined(__APPLE__)
  struct Watch {
    int fd;
    bool failed{};
    bool add(int input_fd);
#if defined(__APPLE__)
    struct Entry { dev_t device; ino_t inode; int file; };
    std::vector<Entry> files;
#endif
    explicit Watch(int descriptor):fd(descriptor) {}
    ~Watch();
    int get() const noexcept { return failed ? -1 : fd; }
  };
  std::unique_ptr<Watch> changes;
#endif
  [[nodiscard]] bool watch(int fd);
public:
  HistoryVeto()=default;
  HistoryVeto(const HistoryVeto&)=delete;
  HistoryVeto& operator=(const HistoryVeto&)=delete;
  HistoryVeto(HistoryVeto&&)=default;
  HistoryVeto& operator=(HistoryVeto&&)=default;
  [[nodiscard]] bool no_changes() const noexcept;
};

// A set of revocation conditions for one physical scan. Never a receipt
// that a different writer can present as evidence of a successful read.
class HistoryCustody {
  friend class Gro2HistoryVerifierV1;
  struct File { std::filesystem::path path; struct stat snapshot; };
  [[nodiscard]] bool same_coverage(const HistoryCustody&) const noexcept;
  std::vector<File> files;
  std::filesystem::path absent_seal;
  HistoryVeto veto;
public:
  [[nodiscard]] bool watch(int fd) { return veto.watch(fd); }
  [[nodiscard]] bool no_changes() const noexcept { return veto.no_changes(); }
  void record(const std::filesystem::path& path,const struct stat& snapshot);
  void require_absent(std::filesystem::path path) { absent_seal=std::move(path); }
  [[nodiscard]] bool matches() const noexcept;
};

// Serialized by one storage worker. Full is mandatory for local storage.
// Patrol denotes only the existing isolated quorum experiment.
class Gro2HistoryVerifierV1 final {
public:
  enum class Mode { Full, WatchedFull, NotifiedFull, Patrol };
  using Deadline=std::chrono::steady_clock::time_point;
  Gro2HistoryVerifierV1(std::uint64_t generation,Mode mode)
      :generation_(generation),mode_(mode) {}
  Gro2HistoryVerifierV1(const Gro2HistoryVerifierV1&)=delete;
  Gro2HistoryVerifierV1& operator=(const Gro2HistoryVerifierV1&)=delete;
  Gro2HistoryVerifierV1(Gro2HistoryVerifierV1&&)=delete;

  // Borrow the event descriptor only until rotation. Never drain it.
  [[nodiscard]] int notification_fd() const noexcept;
  // Reuse the watch queue. Refresh every path and stamp.
  [[nodiscard]] HistoryCustody* start_scan();
  [[nodiscard]] bool renew(std::uint64_t generation,Deadline,HistoryCustody&&);
  [[nodiscard]] bool select(std::uint64_t generation,bool eligible,
      std::uint64_t active_base,std::optional<std::uint64_t> ready_offset) noexcept;
  [[nodiscard]] bool active_only() const noexcept { return selected_; }
  void full_read() noexcept { selected_=false; }
  [[nodiscard]] bool confirm() noexcept;
  [[nodiscard]] bool unchanged() const noexcept;
  [[nodiscard]] bool audited() const noexcept { return mode_==Mode::Patrol && custody_.has_value(); }
  [[nodiscard]] std::optional<HistoryVeto> retire() noexcept;
private:
  const std::uint64_t generation_;
  const Mode mode_;
  std::optional<HistoryCustody> custody_;
  Deadline expires_{};
  bool selected_{},revoked_{};
  bool revoke() noexcept {
    selected_=false;
    revoked_=true;
    return false;
  }
};

} // namespace gtrader::ems::detail
