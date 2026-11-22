#include <gtrader/execution/ingress_journal.hpp>

#include <array>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

// Manual integration probe. Supply only a disposable mounted filesystem.
int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const std::filesystem::path volume(argv[1]);
  struct stat mounted {}, parent {};
  std::error_code error;
  const auto space = std::filesystem::space(volume, error);
  if (error || ::stat(volume.c_str(), &mounted) != 0 ||
      ::stat(volume.parent_path().c_str(), &parent) != 0 ||
      mounted.st_dev == parent.st_dev ||
      space.capacity > 64ULL * 1024 * 1024 ||
      !std::filesystem::is_directory(volume)) {
    std::cerr << "refusing non-disposable or large filesystem\n";
    return 2;
  }

  const auto wal = volume / "gtrader-probe.wal";
  const auto filler = volume / "gtrader-probe.fill";
  if (std::filesystem::exists(wal) || std::filesystem::exists(filler)) return 2;
  const gtrader::execution::IngressStreamV1 stream{1, 90, 7, 42};
  gtrader::execution::ExecutionIngressJournal journal(wal, stream);
  if (!journal.healthy()) return 3;

  const int output = ::open(filler.c_str(), O_WRONLY | O_CREAT | O_EXCL,
                            S_IRUSR | S_IWUSR);
  if (output < 0) return 3;
  const std::array<char, 4096> block{};
  std::uint64_t written = 0;
  int write_error = 0;
  while (written <= space.capacity) {
    const auto count = ::write(output, block.data(), block.size());
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) {
      write_error = count < 0 ? errno : EIO;
      break;
    }
    written += static_cast<std::uint64_t>(count);
  }
  ::close(output);
  if (write_error != ENOSPC) {
    std::cerr << "did not observe ENOSPC: " << write_error << '\n';
    return 3;
  }

  const gtrader::execution::TradeReportV1 report{
      {1, 1, 7, 90, 10, 800, 700, 1}, 500, 101, 3, 10, 4001,
      7, 99, gtrader::contracts::Side::Buy, 4, 12345};
  const auto result = journal.append(report);
  std::cout << "filler_bytes=" << written << " filler_errno=" << write_error
            << " append_status=" << static_cast<int>(result.status)
            << " ack=" << static_cast<int>(result.ack)
            << " healthy=" << journal.healthy()
            << " facts=" << journal.ledger().size() << '\n';
  return result.status == gtrader::execution::IngressAppendStatus::IoError &&
                 result.ack == gtrader::execution::AckLevel::TransportAccepted &&
                 !journal.healthy() && journal.ledger().size() == 0
             ? 0 : 1;
}
