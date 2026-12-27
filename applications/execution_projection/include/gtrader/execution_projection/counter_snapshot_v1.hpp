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
    Seal local;
    Crc cumulative;
    U device{},inode{};
  };
  Path source_,directory_;
  runtime::ReplayManifestV1 manifest_;
  C::Budget budget_;
  std::deque<Image> images_;
  U peak_orders_{},peak_entries_{};
  runtime::CheckpointServiceV1 service_;

  // Copy only confirmed whole frames. A growing file may change length.
  // The accumulated bytes must later agree with the sealed source CRC.
  bool copy(const Image* previous,U end,const Path& path,Image& out) {
    const U start=previous ? previous->receipt.ordinal : 0;
    if (start>=end || end>budget_.records || end>INT64_MAX/stride) return false;
    C::Descriptor input{::open(source_.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY)};
    struct stat st{};
    if (input.fd<0 || ::fstat(input.fd,&st) || !S_ISREG(st.st_mode) ||
        st.st_size<0 || U(st.st_size)<end*stride) return false;
    out.device=st.st_dev;
    out.inode=st.st_ino;
    if (previous) {
      if (previous->device!=out.device || previous->inode!=out.inode) return false;
      out.cumulative=previous->cumulative;
    }
    C::Descriptor output{::open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600)};
    if (output.fd<0) return false;
    Crc part;
    std::array<std::uint8_t,65536> bytes;
    for (U i=start*stride;i<end*stride;) {
      auto buf=std::span{bytes}.first(std::min<U>(bytes.size(),end*stride-i));
      if (!runtime::journal_read_exact_v1(input.fd,i,buf.data(),buf.size()) ||
          !runtime::journal_write_exact_v1(output.fd,buf.data(),buf.size())) return false;
      part.update(buf);
      out.cumulative.update(buf);
      i+=buf.size();
    }
    if (::fsync(output.fd)) return false;
    const auto file=runtime::verified_file_cut_v1(path);
    if (!file || !output.matches(*file) || file->length!=(end-start)*stride ||
        file->crc32!=part.value() || ::close(std::exchange(output.fd,-1))) return false;
    out.local={manifest_,{manifest_.scope,end,0},*file};
    return true;
  }
  bool advance(U after,U end) {
    Image next;
    const auto prefix=directory_/("prefix-"+std::to_string(end));
    const auto* old=images_.empty()?nullptr:&images_.back();
    if ((old?old->receipt.ordinal:0)!=after || !copy(old,end,prefix,next)) return false;
    CounterReplayV1::State state;
    File unused{};
    if (old && !C::load(old->path,old->receipt,old->local,budget_,state,unused)) return false;
    auto part=C::replay(prefix,manifest_,next.local,budget_,after,end,std::move(state),after);
    if (!part.complete || !std::filesystem::remove(prefix)) return false;
    peak_orders_=std::max(peak_orders_,part.peak_orders);
    peak_entries_=std::max(peak_entries_,part.peak_entries);
    next.path=directory_/("image-"+std::to_string(end));
    if (!C::save(next.path,next.local,end,part.state,budget_,next.receipt,{})) return false;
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
        sealed.file.file_size!=sealed.file.length) return {};
    for (auto i=images_.rbegin();i!=images_.rend();++i) {
      const U n=i->receipt.ordinal;
      if (n>=sealed.cut.attempted) continue;
      CounterReplayV1::State state;
      File unused{};
      if (!C::load(i->path,i->receipt,i->local,budget_,state,unused)) continue;
      Image delta;
      C::Receipt receipt;
      if (!copy(&*i,sealed.cut.attempted,tail,delta) ||
          delta.device!=sealed.file.device || delta.inode!=sealed.file.inode ||
          delta.cumulative.value()!=sealed.file.crc32 ||
          !C::save(image,sealed,n,state,budget_,receipt,delta.local.file)) return {};
      return receipt;
    }
    return {};
  } catch (...) { return {}; }
};
}
