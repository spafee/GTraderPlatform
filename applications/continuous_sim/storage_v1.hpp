#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <fcntl.h>
#include <unistd.h>

namespace gtrader::continuous_sim {

// One private, newly created simulation root. All methods run off the
// trading path. The controller owns publication of admission decisions.
class StorageV1 final {
  using U=std::uint64_t;
  using Path=std::filesystem::path;
  static constexpr U max=std::numeric_limits<U>::max();
public:
  struct Limits {
    U memory_bytes=1ULL<<30;
    U worker_bytes=4ULL<<20;
    U reserve_disk_bytes=64ULL<<20;
    U warm_segments=2;
  };
  struct Stats {
    U bytes{},available{},warm{},cold{},peak_bytes{},primaries{};
    bool pressure{},failed{};
  };

  explicit StorageV1(Path root):StorageV1(std::move(root),Limits{}) {}
  StorageV1(Path root,Limits limits):root_(std::move(root)),limits_(limits) {
    if (!directory(root_) || !limits.memory_bytes || !limits.worker_bytes ||
        !std::filesystem::create_directory(root_/"warm") ||
        !std::filesystem::create_directory(root_/"cold") || !sync(root_))
      throw std::runtime_error("new simulation history directories required");
  }

  // Aggregate planned capacity including the prospective workers. Never
  // treat unavailable free space or an overflowing estimate as headroom.
  [[nodiscard]] bool sample(U live,U preparing,U workers) {
    std::error_code error;
    const auto free=std::filesystem::space(root_,error).available;
    const bool overflow=preparing>max-live || workers>(max-live-preparing)/limits_.worker_bytes;
    std::lock_guard lock(state_);
    auto& s=stats_;
    s.available=error || free==max ? 0 : free;
    s.bytes=overflow ? max : live+preparing+workers*limits_.worker_bytes;
    s.peak_bytes=std::max(s.bytes,s.peak_bytes);
    s.pressure=overflow || s.bytes>limits_.memory_bytes || s.available<=limits_.reserve_disk_bytes;
    return !s.failed && !s.pressure;
  }

  [[nodiscard]] Stats stats() const {
    std::lock_guard lock(state_);
    return stats_;
  }

  // Accidental corruption check over the exact encoded words read by the
  // confirmed consumer. Neither authentication nor an independent receipt.
  static bool verify_receipt(const Path& dir,U expected) { return valid(dir,expected); }
  static U stamp(std::span<const U> words) {
    return extend(seed,words);
  }

  // Only for a confirmed, controller-retired segment, in contiguous order.
  // Keep the intent marker, hard-linked receipt and copies together. Never
  // recreate a retired intent root or use historical data to resume dispatch.
  [[nodiscard]] bool retire(U term,U confirmed_stamp) try {
    std::lock_guard worker(maintenance_);
    const auto s=stats();
    if (s.failed || !term || term!=s.warm+s.cold+1) return fail();
    const auto hot=root_/std::to_string(term);
    const auto warm=root_/"warm";
    const auto cold=root_/"cold";
    if (!directory(warm) || !directory(cold) || !valid(hot,confirmed_stamp)) return fail();
    if (s.warm==limits_.warm_segments && s.warm) {
      const auto name=std::to_string(s.cold+1);
      if (!valid(warm/name,stamps_.front()) || !move(warm/name,cold/name)) return fail();
      stamps_.pop_front();
      std::lock_guard lock(state_);
      --stats_.warm;
      ++stats_.cold;
    }
    const bool keep=limits_.warm_segments!=0;
    if (keep) stamps_.push_back(confirmed_stamp);
    if (!move(hot,(keep ? warm : cold)/hot.filename())) return fail();
    std::lock_guard lock(state_);
    ++(keep ? stats_.warm : stats_.cold);
    return true;
  } catch (...) { return fail(); }

  // After the controller reports drained writers. Never touch an active,
  // failed, divergent or unretired segment. Constant scratch space per scan.
  [[nodiscard]] bool finish(U first_generation=0) try {
    std::lock_guard worker(maintenance_);
    const auto s=stats();
    if (s.failed) return false;
    for (U i=s.primaries;i<s.cold+s.warm;++i) {
      const auto name=std::to_string(i+1);
      const auto file=root_/("primary-"+name);
      const auto dir=root_/(i<s.cold ? "cold" : "warm")/name;
      if (!directory(dir.parent_path()) || !directory(dir) ||
          !regular(dir/"local")) return fail();
      if (same(file,dir/"local")) {
        if (!move(file,dir/"primary")) return fail();
      } else {
        // A failed primary stays in place. Only a byte-exact independent
        // replacement may satisfy coverage. Never overwrite the primary.
        bool covered=false;
        for (U attempt=1;first_generation && attempt<=2;++attempt) {
          const auto spare=root_/("standby-"+std::to_string(first_generation+i)+"-"+std::to_string(attempt));
          if (same(spare,dir/"local")) {
            covered=move(spare,dir/"standby");
            break;
          }
        }
        if (!covered) return fail();
      }
      std::lock_guard lock(state_);
      ++stats_.primaries;
    }
    return true;
  } catch (...) { return fail(); }

private:
  static constexpr U seed=14695981039346656037ULL;
  static U extend(U value,std::span<const U> words) {
    for (auto word:words) value=(value^word)*1099511628211ULL;
    return value;
  }
  static bool directory(const Path& p) {
    return std::filesystem::is_directory(std::filesystem::symlink_status(p));
  }
  static bool regular(const Path& p) {
    return std::filesystem::is_regular_file(std::filesystem::symlink_status(p));
  }
  static bool sync(const Path& p) {
    const int fd=::open(p.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return false;
    const int status=::fsync(fd);
    return !::close(fd) && !status;
  }
  static bool move(const Path& from,const Path& to) {
#if defined(__APPLE__)
    if (::renamex_np(from.c_str(),to.c_str(),RENAME_EXCL)) return false;
#elif defined(__linux__)
    if (::renameat2(AT_FDCWD,from.c_str(),AT_FDCWD,to.c_str(),RENAME_NOREPLACE)) return false;
#else
    return false;
#endif
    return sync(to.parent_path()) && sync(from.parent_path());
  }
  static bool same(const Path& a,const Path& b) {
    namespace fs=std::filesystem;
    if (!regular(a) || !regular(b) || fs::equivalent(a,b)) return false;
    auto left=fs::file_size(a);
    if (!left || left!=fs::file_size(b)) return false;
    std::ifstream x(a,std::ios::binary),y(b,std::ios::binary);
    std::array<char,8192> first,second;
    while (left) {
      const auto n=std::min<std::uintmax_t>(left,first.size());
      if (!x.read(first.data(),n) || !y.read(second.data(),n) ||
          !std::equal(first.begin(),first.begin()+n,second.begin())) return false;
      left-=n;
    }
    return true;
  }
  static bool valid(const Path& dir,U expected) {
    namespace fs=std::filesystem;
    const auto receipt=dir/"committed";
    if (!directory(dir) || !regular(receipt) || !regular(dir/"pending") ||
        !fs::equivalent(receipt,dir/"pending")) return false;
    const auto size=fs::file_size(receipt);
    std::array<U,6> key{};
    if (size%sizeof(U) || size<=sizeof(key)) return false;
    std::ifstream input(receipt,std::ios::binary);
    if (!input.read(reinterpret_cast<char*>(key.data()),sizeof(key))) return false;
    auto hash=stamp(key);
    std::array<U,1024> block;
    auto left=size/sizeof(U)-key.size();
    while (left) {
      const auto count=std::min<std::uintmax_t>(left,block.size());
      if (!input.read(reinterpret_cast<char*>(block.data()),count*sizeof(U))) return false;
      hash=extend(hash,{block.data(),count});
      left-=count;
    }
    if (hash!=expected) return false;
    std::string name="settlement-v1";
    for (auto word:key) {
      name.push_back('-');
      name+=std::to_string(word);
    }
    // A second delivery intent could still be unresolved. This simulator
    // owns exactly one intent per segment. Leave unfamiliar evidence in place.
    for (const auto& entry:fs::directory_iterator(dir)) {
      const auto file=entry.path().filename();
      if (file!="local" && file!="origin" && file!="pending" &&
          file!="committed" && file!="primary" && file!="standby" && file!=name) return false;
    }
    const auto marker=dir/name;
    if (!regular(marker) || fs::file_size(marker)!=name.size()) return false;
    std::ifstream intent(marker,std::ios::binary);
    std::string content(name.size(),'\0');
    return intent.read(content.data(),content.size()) && content==name &&
           same(dir/"local",dir/"origin");
  }
  bool fail() {
    std::lock_guard lock(state_);
    stats_.failed=true;
    return false;
  }
  const Path root_;
  const Limits limits_;
  mutable std::mutex state_;
  std::mutex maintenance_;
  Stats stats_;
  std::deque<U> stamps_;  // One stamp per warm segment only.
};
}
