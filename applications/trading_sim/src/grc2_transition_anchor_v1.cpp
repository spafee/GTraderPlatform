#include <gtrader/trading_sim/grc2_transition_anchor_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <new>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::trading_sim {
namespace {
using Header=std::array<std::uint8_t,236>;
using Witness=std::array<std::uint8_t,52>;
constexpr std::uint32_t kMarker=0x434f4d54U;

template<std::size_t N>
void put(std::array<std::uint8_t,N>& bytes,std::size_t& at,
         std::uint64_t value,unsigned width) noexcept {
  for (unsigned i=0;i<width;++i)
    bytes[at++]=static_cast<std::uint8_t>(value>>((width-i-1)*8));
}
template<std::size_t N>
std::uint64_t get(const std::array<std::uint8_t,N>& bytes,
                  std::size_t offset,unsigned width) noexcept {
  std::uint64_t value{};
  for (unsigned i=0;i<width;++i) value=(value<<8)|bytes[offset+i];
  return value;
}
// The protocol caps a chain at 65536 entries (380 + 52 bytes each).
// If an allocation fails, the verified prefix stops growing and the suffix
// continues through the original per-record decoder.
void remember(std::vector<std::uint8_t>& image,std::uint64_t offset,
              std::span<const std::uint8_t> bytes) noexcept {
  if (image.size()!=offset) return;
  try {
    image.insert(image.end(),bytes.begin(),bytes.end());
  } catch (const std::bad_alloc&) {}
}

bool matches_image(int fd,std::uint64_t offset,std::span<const std::uint8_t> image,
                   runtime::JournalCrc32V1* crc=nullptr) noexcept {
  std::array<std::uint8_t,32768> block;
  while (!image.empty()) {
    const auto chunk=image.first(std::min(image.size(),block.size()));
    if (!runtime::journal_read_exact_v1(fd,offset,block.data(),chunk.size()) ||
        !std::equal(chunk.begin(),chunk.end(),block.begin())) return false;
    if (crc) crc->update(std::span(block).first(chunk.size()));
    offset+=chunk.size();
    image=image.subspan(chunk.size());
  }
  return true;
}

bool same_file(int fd,const std::filesystem::path& path,
               struct stat& opened) noexcept {
  struct stat named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool same_times(const struct stat& a,const struct stat& b) noexcept {
#ifdef __APPLE__
  return a.st_mtimespec.tv_sec==b.st_mtimespec.tv_sec &&
      a.st_mtimespec.tv_nsec==b.st_mtimespec.tv_nsec &&
      a.st_ctimespec.tv_sec==b.st_ctimespec.tv_sec &&
      a.st_ctimespec.tv_nsec==b.st_ctimespec.tv_nsec;
#else
  return a.st_mtim.tv_sec==b.st_mtim.tv_sec &&
      a.st_mtim.tv_nsec==b.st_mtim.tv_nsec &&
      a.st_ctim.tv_sec==b.st_ctim.tv_sec &&
      a.st_ctim.tv_nsec==b.st_ctim.tv_nsec;
#endif
}
bool sync_parent(const std::filesystem::path& path) noexcept {
  std::error_code error;
  const auto parent=std::filesystem::canonical(path.parent_path(),error);
  if (error) return false;
  const int fd=::open(parent.c_str(),
                      O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0;
  ::close(fd);
  return ok;
}
template<std::size_t N>
bool read_all(int fd,std::array<std::uint8_t,N>& bytes,
              std::uint64_t offset) noexcept {
  return runtime::journal_read_exact_v1(fd,offset,bytes.data(),N);
}
template<std::size_t N>
bool write_all(int fd,const std::array<std::uint8_t,N>& bytes,
               std::uint64_t offset,std::size_t fail_after) noexcept {
  for (std::size_t at=0;at<N;) {
    if (fail_after && at>=fail_after) {
      errno=ENOSPC;
      return false;
    }
    const auto available=fail_after ? std::min(N-at,fail_after-at):N-at;
    const auto count=::pwrite(fd,bytes.data()+at,available,
                              static_cast<off_t>(offset+at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
Header header(const Grc2JournalBindingV1& b,Grc2FileIdentityV1 file,
              std::uint64_t path_hash) noexcept {
  Header bytes{};
  std::size_t at{};
  bytes[at++]='G'; bytes[at++]='R'; bytes[at++]='A'; bytes[at++]='2';
  put(bytes,at,bytes.size(),4);
  put(bytes,at,1,2);
  put(bytes,at,1,2);
  put(bytes,at,b.identity.partition,8);
  put(bytes,at,b.identity.epoch,8);
  put(bytes,at,b.identity.preload_fingerprint,8);
  put(bytes,at,b.predecessor.file.device,8);
  put(bytes,at,b.predecessor.file.inode,8);
  put(bytes,at,b.predecessor.sequence,8);
  put(bytes,at,b.predecessor.byte_size,8);
  put(bytes,at,b.predecessor.prefix_crc32,8);
  const auto& g=b.ingress_genesis;
  put(bytes,at,g.stream.tenant_id,8);
  put(bytes,at,g.stream.producer_id,8);
  put(bytes,at,g.stream.partition_key,8);
  put(bytes,at,g.stream.epoch,8);
  put(bytes,at,g.file.device,8);
  put(bytes,at,g.file.inode,8);
  const auto& s=b.source_authority;
  put(bytes,at,s.manifest_generation,8);
  put(bytes,at,s.manifest_device,8);
  put(bytes,at,s.manifest_inode,8);
  put(bytes,at,s.manifest_checksum,8);
  put(bytes,at,s.registry_device,8);
  put(bytes,at,s.registry_inode,8);
  put(bytes,at,s.registry_byte_size,8);
  put(bytes,at,s.registry_prefix_crc32,8);
  put(bytes,at,s.manifest_path_hash,8);
  put(bytes,at,s.registry_path_hash,8);
  put(bytes,at,file.device,8);
  put(bytes,at,file.inode,8);
  put(bytes,at,path_hash,8);
  put(bytes,at,runtime::journal_crc32_v1(std::span(bytes.data(),228)),4);
  put(bytes,at,kMarker,4);
  return bytes;
}
Witness witness_frame(const Grc2JournalAckV1& write) noexcept {
  Witness bytes{};
  std::size_t at{};
  bytes[at++]='G'; bytes[at++]='R'; bytes[at++]='W'; bytes[at++]='2';
  put(bytes,at,bytes.size(),4);
  put(bytes,at,1,2);
  put(bytes,at,2,2);
  put(bytes,at,write.record.sequence,8);
  put(bytes,at,write.byte_cut,8);
  put(bytes,at,write.prefix_crc,8);
  put(bytes,at,write.frame_crc,8);
  put(bytes,at,runtime::journal_crc32_v1(std::span(bytes.data(),44)),4);
  put(bytes,at,kMarker,4);
  return bytes;
}
bool valid_witness(const Witness& bytes,
                   std::uint64_t sequence) noexcept {
  return bytes[0]=='G' && bytes[1]=='R' && bytes[2]=='W' &&
      bytes[3]=='2' && get(bytes,4,4)==bytes.size() &&
      get(bytes,8,2)==1 && get(bytes,10,2)==2 &&
      get(bytes,12,8)==sequence &&
      sequence<=std::numeric_limits<std::uint64_t>::max()/
          Grc2FrameV1{}.size() &&
      get(bytes,20,8)==sequence*Grc2FrameV1{}.size() &&
      get(bytes,28,8)<=std::numeric_limits<std::uint32_t>::max() &&
      get(bytes,36,8)<=std::numeric_limits<std::uint32_t>::max() &&
      get(bytes,44,4)==runtime::journal_crc32_v1(std::span(bytes.data(),44)) &&
      get(bytes,48,4)==kMarker;
}
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.lexically_normal()==path &&
      !path.filename().empty();
}
}

Grc2TransitionAnchorV1::Grc2TransitionAnchorV1(
    std::filesystem::path path,std::filesystem::path journal_path,
    Grc2JournalBindingV1 binding,Grc2AnchorOpenModeV1 mode,
    Grc2FileIdentityV1 new_journal_file,Grc2AnchorHooksV1 hooks)
    :path_(std::move(path)),journal_path_(std::move(journal_path)),
     binding_(binding),hooks_(hooks) {
  if (!valid_path(path_) || !valid_path(journal_path_) ||
      path_==journal_path_ || !valid_grc2_journal_binding(binding_) ||
      (mode==Grc2AnchorOpenModeV1::PublishNew ?
          (!new_journal_file.device || !new_journal_file.inode) :
          (new_journal_file.device || new_journal_file.inode))) return;
  if (mode==Grc2AnchorOpenModeV1::PublishNew) {
    witness_.file=new_journal_file;
    if (!journal_matches(0,true)) {
      fail(Grc2AnchorStatusV1::BindingMismatch);
      return;
    }
    descriptor_=::open(path_.c_str(),
        O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
  } else {
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  }
  if (descriptor_<0) {
    status_=(mode==Grc2AnchorOpenModeV1::RecoverExisting &&
             errno==ENOENT) ? Grc2AnchorStatusV1::Missing :
            (mode==Grc2AnchorOpenModeV1::PublishNew &&
             errno==EEXIST) ? Grc2AnchorStatusV1::AlreadyExists :
                             Grc2AnchorStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK || errno==EAGAIN ?
        Grc2AnchorStatusV1::WriterBusy:Grc2AnchorStatusV1::IoError);
    return;
  }
  struct stat before{},after{};
  if (!same_file(descriptor_,path_,before) || before.st_size<0) {
    fail(Grc2AnchorStatusV1::IoError);
    return;
  }
  if (mode==Grc2AnchorOpenModeV1::PublishNew) {
    const auto bytes=header(binding_,witness_.file,
                            grc2_path_hash_v1(journal_path_));
    if (before.st_size!=0 ||
        !write_all(descriptor_,bytes,0,hooks_.fail_write_after_bytes) ||
        hooks_.fail_data_sync || ::fsync(descriptor_)!=0 ||
        hooks_.fail_parent_sync || !sync_parent(path_) ||
        !same_file(descriptor_,path_,after) ||
        after.st_size!=static_cast<off_t>(bytes.size()) ||
        !journal_matches(0,true)) {
      fail(Grc2AnchorStatusV1::IoError);
      return;
    }
    byte_cut_=bytes.size();
  } else {
    const auto size=static_cast<std::uint64_t>(before.st_size);
    if (size<Header{}.size() ||
        (size-Header{}.size())%Witness{}.size()) {
      fail(Grc2AnchorStatusV1::Corrupt);
      return;
    }
    Header bytes{};
    if (!read_all(descriptor_,bytes,0)) {
      fail(Grc2AnchorStatusV1::IoError);
      return;
    }
    if (bytes[0]!='G' || bytes[1]!='R' || bytes[2]!='A' ||
        bytes[3]!='2' || get(bytes,4,4)!=bytes.size() ||
        get(bytes,8,2)!=1 || get(bytes,10,2)!=1 ||
        get(bytes,228,4)!=runtime::journal_crc32_v1(std::span(bytes.data(),228)) ||
        get(bytes,232,4)!=kMarker) {
      fail(Grc2AnchorStatusV1::Corrupt);
      return;
    }
    witness_.file={get(bytes,204,8),get(bytes,212,8)};
    if (!witness_.file.device || !witness_.file.inode ||
        bytes!=header(binding_,witness_.file,
                      grc2_path_hash_v1(journal_path_))) {
      fail(Grc2AnchorStatusV1::BindingMismatch);
      return;
    }
    const auto count=(size-Header{}.size())/Witness{}.size();
    if (count>65536) {
      fail(Grc2AnchorStatusV1::Corrupt);
      return;
    }
    for (std::uint64_t index=0;index<count;++index) {
      Witness current{};
      if (!read_all(descriptor_,current,
                    Header{}.size()+index*Witness{}.size())) {
        fail(Grc2AnchorStatusV1::IoError);
        return;
      }
      if (!valid_witness(current,index+1)) {
        fail(Grc2AnchorStatusV1::Corrupt);
        return;
      }
      remember(verified_witnesses_,index*Witness{}.size(),current);
      witness_.sequence=index+1;
      witness_.byte_cut=get(current,20,8);
      witness_.prefix_crc=static_cast<std::uint32_t>(get(current,28,8));
      witness_.frame_crc=static_cast<std::uint32_t>(get(current,36,8));
    }
    if (!same_file(descriptor_,path_,after) ||
        before.st_size!=after.st_size || !same_times(before,after) ||
        hooks_.fail_parent_sync || !sync_parent(path_)) {
      fail(Grc2AnchorStatusV1::IoError);
      return;
    }
    byte_cut_=size;
    if (!journal_matches(witness_.byte_cut,false)) {
      fail(Grc2AnchorStatusV1::BindingMismatch);
      return;
    }
  }
  status_=Grc2AnchorStatusV1::Ready;
}

Grc2TransitionAnchorV1::~Grc2TransitionAnchorV1() {
  if (descriptor_>=0) ::close(descriptor_);
}

bool Grc2TransitionAnchorV1::file_matches() const noexcept {
  struct stat opened{};
  return descriptor_>=0 && same_file(descriptor_,path_,opened) &&
      opened.st_size>=0 &&
      static_cast<std::uint64_t>(opened.st_size)==byte_cut_;
}

bool Grc2TransitionAnchorV1::journal_matches(
    std::uint64_t minimum_size,bool exact) const noexcept {
  const int fd=::open(journal_path_.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat found{};
  const bool ok=same_file(fd,journal_path_,found) && found.st_size>=0 &&
      static_cast<std::uint64_t>(found.st_dev)==witness_.file.device &&
      static_cast<std::uint64_t>(found.st_ino)==witness_.file.inode &&
      (exact ? static_cast<std::uint64_t>(found.st_size)==minimum_size :
               static_cast<std::uint64_t>(found.st_size)>=minimum_size);
  ::close(fd);
  return ok;
}

bool Grc2TransitionAnchorV1::verify_write(
    const Grc2JournalAckV1& write,std::span<std::uint8_t> recovery_image) const noexcept {
  const auto expected=encode_grc2(write.record);
  if (!expected || !write.record.sequence ||
      write.record.sequence>std::numeric_limits<std::uint64_t>::max()/
          Grc2FrameV1{}.size() ||
      write.byte_cut!=write.record.sequence*Grc2FrameV1{}.size() ||
      (!recovery_image.empty() && recovery_image.size()!=write.byte_cut))
    return false;
  const int fd=::open(journal_path_.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat before{},after{};
  bool valid=same_file(fd,journal_path_,before) && before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_size)>=write.byte_cut &&
      static_cast<std::uint64_t>(before.st_dev)==witness_.file.device &&
      static_cast<std::uint64_t>(before.st_ino)==witness_.file.inode;
  runtime::JournalCrc32V1 running;
  // Always decode the target frame and match it to the caller's ACK.
  // During recovery every frame goes through the decoder before retention.
  const auto retained=recovery_image.empty() ?
      std::min<std::uint64_t>(verified_journal_.size(),write.byte_cut-expected->size()) : 0;
  if (valid && retained)
    valid=matches_image(fd,0,std::span(verified_journal_).first(retained),&running);
  for (std::uint64_t sequence=retained/expected->size()+1;valid &&
       sequence<=write.record.sequence;++sequence) {
    Grc2FrameV1 frame{};
    valid=read_all(fd,frame,(sequence-1)*frame.size()) &&
          decode_grc2(frame,binding_.identity,sequence).has_value();
    if (valid) {
      running.update(frame);
      if (!recovery_image.empty()) {
        std::copy(frame.begin(),frame.end(),
            recovery_image.begin()+(sequence-1)*frame.size());
      }
      if (sequence==write.record.sequence) {
        valid=frame==*expected &&
            get(frame,372,4)==write.frame_crc;
      }
    }
  }
  valid=valid && running.value()==write.prefix_crc &&
      same_file(fd,journal_path_,after) &&
      before.st_size==after.st_size && same_times(before,after) &&
      static_cast<std::uint64_t>(after.st_dev)==witness_.file.device &&
      static_cast<std::uint64_t>(after.st_ino)==witness_.file.inode;
  ::close(fd);
  return valid;
}

bool Grc2TransitionAnchorV1::verifies_witnessed_ack(
    const Grc2JournalAckV1& ack) const noexcept {
  if (!healthy() || !ack.record.sequence ||
      ack.record.sequence>witness_.sequence ||
      ack.device!=witness_.file.device ||
      ack.inode!=witness_.file.inode ||
      ack.record.identity!=binding_.identity ||
      !(ack.record.predecessor==binding_.predecessor) ||
      !(ack.record.source_authority==binding_.source_authority) ||
      !file_matches()) return false;
  struct stat before{},after{};
  if (!same_file(descriptor_,path_,before) || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=byte_cut_) return false;
  Header actual_header{};
  if (!read_all(descriptor_,actual_header,0) ||
      actual_header!=header(binding_,witness_.file,
                            grc2_path_hash_v1(journal_path_))) return false;
  if (!matches_image(descriptor_,Header{}.size(),verified_witnesses_)) return false;
  const auto retained=verified_witnesses_.size()/Witness{}.size();
  bool bound=false;
  if (ack.record.sequence<=retained) {
    const auto bytes=witness_frame(ack);
    bound=std::equal(bytes.begin(),bytes.end(),
        verified_witnesses_.begin()+(ack.record.sequence-1)*bytes.size());
  }
  for (std::uint64_t sequence=retained+1;sequence<=witness_.sequence;++sequence) {
    Witness bytes{};
    if (!read_all(descriptor_,bytes,
                  Header{}.size()+(sequence-1)*Witness{}.size()) ||
        !valid_witness(bytes,sequence)) return false;
    if (sequence==ack.record.sequence)
      bound=get(bytes,20,8)==ack.byte_cut &&
            get(bytes,28,8)==ack.prefix_crc &&
            get(bytes,36,8)==ack.frame_crc;
    if (sequence==witness_.sequence &&
        (get(bytes,20,8)!=witness_.byte_cut ||
         get(bytes,28,8)!=witness_.prefix_crc ||
         get(bytes,36,8)!=witness_.frame_crc)) return false;
  }
  return bound && verify_write(ack) &&
      same_file(descriptor_,path_,after) &&
      before.st_size==after.st_size && same_times(before,after);
}

bool Grc2TransitionAnchorV1::witness_write(
    const Grc2JournalAckV1& write) noexcept {
  if (!healthy() || write.device!=witness_.file.device ||
      write.inode!=witness_.file.inode ||
      write.record.sequence>65536 ||
      write.record.sequence>std::numeric_limits<std::uint64_t>::max()/
          Grc2FrameV1{}.size() ||
      write.record.sequence!=witness_.sequence+1 ||
      write.byte_cut!=write.record.sequence*Grc2FrameV1{}.size() ||
      !file_matches() || !verify_write(write))
    return false;
  const auto bytes=witness_frame(write);
  struct stat after{};
  if (byte_cut_>static_cast<std::uint64_t>(
          std::numeric_limits<off_t>::max())-bytes.size() ||
      !write_all(descriptor_,bytes,byte_cut_,
                 hooks_.fail_witness_write_after_bytes) ||
      hooks_.fail_witness_data_sync || ::fsync(descriptor_)!=0 ||
      !same_file(descriptor_,path_,after) || after.st_size<0 ||
      static_cast<std::uint64_t>(after.st_size)!=byte_cut_+bytes.size() ||
      !verify_write(write)) {
    fail(Grc2AnchorStatusV1::IoError);
    return false;
  }
  remember(verified_witnesses_,byte_cut_-Header{}.size(),bytes);
  const auto frame=encode_grc2(write.record);
  if (frame) remember(verified_journal_,write.byte_cut-frame->size(),*frame);
  byte_cut_+=bytes.size();
  witness_={{write.device,write.inode},write.record.sequence,
            write.byte_cut,write.prefix_crc,write.frame_crc};
  return true;
}

bool Grc2TransitionAnchorV1::catch_up(
    std::span<const Grc2JournalAckV1> recovered) noexcept {
  if (!healthy()) return false;
  if (!file_matches() || recovered.size()<witness_.sequence ||
      recovered.size()>std::numeric_limits<std::uint64_t>::max()/
          Grc2FrameV1{}.size() ||
      !journal_matches(recovered.size()*Grc2FrameV1{}.size(),true)) {
    fail(Grc2AnchorStatusV1::BindingMismatch);
    return false;
  }
  // The recovered GRC2 constructor syncs the journal first. Now make any
  // complete pre-crash witness durable before it can authorize activation.
  if (hooks_.fail_witness_data_sync || ::fsync(descriptor_)!=0 ||
      !file_matches() ||
      !journal_matches(recovered.size()*Grc2FrameV1{}.size(),true)) {
    fail(Grc2AnchorStatusV1::IoError);
    return false;
  }
  if (witness_.sequence) {
    const auto& bound=recovered[static_cast<std::size_t>(
        witness_.sequence-1)];
    if (bound.device!=witness_.file.device ||
        bound.inode!=witness_.file.inode ||
        bound.byte_cut!=witness_.byte_cut ||
        bound.prefix_crc!=witness_.prefix_crc ||
        bound.frame_crc!=witness_.frame_crc) {
      fail(Grc2AnchorStatusV1::BindingMismatch);
      return false;
    }
    if (verified_journal_.empty()) {
      std::vector<std::uint8_t> image;
      try {
        image.resize(witness_.byte_cut);
      } catch (const std::bad_alloc&) {}
      if (bound.record.sequence!=witness_.sequence || !verify_write(bound,image)) {
        fail(Grc2AnchorStatusV1::BindingMismatch);
        return false;
      }
      verified_journal_.swap(image);
    }
  }
  for (std::size_t i=static_cast<std::size_t>(witness_.sequence);
       i<recovered.size();++i)
    if (!witness_write(recovered[i])) return false;
  if (!file_matches() ||
      !journal_matches(recovered.size()*Grc2FrameV1{}.size(),true)) {
    fail(Grc2AnchorStatusV1::BindingMismatch);
    return false;
  }
  return true;
}

} // namespace gtrader::trading_sim
