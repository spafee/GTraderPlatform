#pragma once
#include <gtrader/execution_projection/counter_checkpoint_v1.hpp>
#include <gtrader/runtime/checkpoint_service_v1.hpp>
#include <deque>

namespace gtrader::execution_projection::counter {
// Worker-private speculative images. Only finalize() can bind them to
// independently sealed input. Supply an exclusive per-run directory.
class CounterSnapshotV1 final {
  using C=CounterCheckpointV1;
  using Path=C::Path;
  using File=C::File;
  using Seal=C::Seal;
  using Crc=runtime::JournalCrc32V1;
  static constexpr U stride=runtime::owner_frame_header_and_trailer_v1+8*CounterCodecV1::width;
  struct Image {
    Path path;
    C::Receipt receipt;
    File prefix;
    Crc cumulative;
  };
  Path source_,directory_;
  runtime::ReplayManifestV1 manifest_;
  C::Budget budget_;
  std::deque<Image> images_;
  U peak_orders_{},peak_entries_{};
  runtime::CheckpointServiceV1 service_;

  // Only the final, independently sealed suffix is copied to another file.
  bool copy_tail(const Image& previous,const Seal& seal,const Path& path,File& out) const {
    const U start=previous.receipt.ordinal,end=seal.cut.attempted;
    if (start>=end || end>budget_.records || previous.prefix.length!=start*stride ||
        previous.prefix.device!=seal.file.device || previous.prefix.inode!=seal.file.inode ||
        path.native().find('\0')!=std::string::npos) return false;
    C::Descriptor input{::open(source_.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY)};
    if (!input.matches(seal.file)) return false;
    C::Descriptor output{::open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600)};
    if (output.fd<0) return false;
    Crc part,cumulative=previous.cumulative;
    std::array<std::uint8_t,65536> bytes;
    for (U i=start*stride;i<end*stride;) {
      auto buf=std::span{bytes}.first(std::min<U>(bytes.size(),end*stride-i));
      if (!runtime::journal_read_exact_v1(input.fd,i,buf.data(),buf.size()) ||
          !runtime::journal_write_exact_v1(output.fd,buf.data(),buf.size())) return false;
      part.update(buf);
      cumulative.update(buf);
      i+=buf.size();
    }
    if (cumulative.value()!=seal.file.crc32 || !input.matches(seal.file) || ::fsync(output.fd)) return false;
    const auto file=runtime::verified_file_cut_v1(path);
    struct stat named{};
    if (::lstat(source_.c_str(),&named) || !S_ISREG(named.st_mode) || named.st_size<0 ||
        U(named.st_dev)!=seal.file.device || U(named.st_ino)!=seal.file.inode ||
        U(named.st_size)!=seal.file.file_size || !input.matches(seal.file)) return false;
    if (!file || !output.matches(*file) || file->length!=(end-start)*stride ||
        file->crc32!=part.value() || ::close(std::exchange(output.fd,-1))) return false;
    out=*file;
    return true;
  }
  bool advance(U after,U end) {
    if (after>=end || end>budget_.records || end>INT64_MAX/stride ||
        (images_.empty()?0:images_.back().receipt.ordinal)!=after) return false;
    Image next;
    CounterReplayV1::State state;
    File unused{};
    if (!images_.empty()) {
      const auto& old=images_.back();
      if (!C::load(old.path,old.receipt,{manifest_,after,old.prefix},budget_,state,unused)) return false;
      next.prefix=old.prefix;
      next.cumulative=old.cumulative;
    }
    auto part=C::apply(manifest_,budget_,after,end,std::move(state),nullptr,
        [&](auto stage,auto& diagnostic) {
          return runtime::scan_confirmed_ordinal_range_v1<CounterEventV1,CounterViewV1>(
              source_,manifest_,CounterCodecV1{},budget_.records,after,end,stage,diagnostic,
              next.cumulative,next.prefix);
        });
    if (!part.complete) return false;
    peak_orders_=std::max(peak_orders_,part.peak_orders);
    peak_entries_=std::max(peak_entries_,part.peak_entries);
    next.path=directory_/("image-"+std::to_string(end));
    if (!C::save(next.path,{manifest_,end,next.prefix},end,part.state,budget_,next.receipt,{})) return false;
    images_.push_back(std::move(next));
    if (images_.size()>2) {
      if (!std::filesystem::remove(images_.front().path)) return false;
      images_.pop_front();
    }
    return true;
  }
public:
  CounterSnapshotV1(const CounterJournalV1& journal,runtime::ReplayManifestV1 manifest,
                    C::Budget budget,Path source,Path directory)
    :source_(std::move(source)),directory_(std::move(directory)),manifest_(manifest),budget_(budget),
     service_([&journal]()->std::optional<U>{
       if (journal.failed()) return {};
       return journal.progress().confirmed;
     },[this](U from,U to){return advance(from,to);}) {}
  bool request(U at) noexcept { return service_.request(at); }
  U images() const noexcept {return service_.images();}
  U completed() const noexcept {return service_.completed();}
  U peak_orders() const noexcept {return peak_orders_;}
  U peak_entries() const noexcept {return peak_entries_;}
  // No recovery from speculative state alone. A damaged latest image can
  // be skipped only by replaying a longer tail from a previous good image.
  std::optional<C::Receipt> finalize(const Seal& sealed,const Path& image,const Path& tail) noexcept try {
    if (runtime::HotPathIoScopeV1::active() || !service_.drain() ||
        sealed.manifest!=manifest_ || !manifest_.valid() || manifest_.experiment ||
        sealed.cut.scope!=manifest_.scope || sealed.cut.first_loss ||
        sealed.cut.attempted>INT64_MAX/stride || sealed.file.length!=stride*sealed.cut.attempted ||
        sealed.file.file_size!=sealed.file.length || images_.empty()) return {};
    // A damaged image may be skipped, but the source may never rewind,
    // even to an otherwise valid earlier file size on the same inode.
    const auto& newest=images_.back();
    if (newest.receipt.ordinal>sealed.cut.attempted ||
        newest.prefix.file_size>sealed.file.file_size ||
        newest.prefix.device!=sealed.file.device || newest.prefix.inode!=sealed.file.inode) return {};
    for (auto i=images_.rbegin();i!=images_.rend();++i) {
      const U n=i->receipt.ordinal;
      if (n>=sealed.cut.attempted) continue;
      CounterReplayV1::State state;
      File unused{};
      if (!C::load(i->path,i->receipt,{manifest_,n,i->prefix},budget_,state,unused)) continue;
      File suffix;
      C::Receipt receipt;
      if (!copy_tail(*i,sealed,tail,suffix) ||
          !C::save(image,sealed,n,state,budget_,receipt,suffix)) return {};
      return receipt;
    }
    return {};
  } catch (...) { return {}; }
};
}
