#include <gtrader/runtime/journal_image_compare_v1.hpp>
#include <gtrader/trading_sim/grc2_transition_anchor_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <new>
#include <optional>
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
  if (!crc) return runtime::ParallelJournalImagesV1::matches(fd,offset,image);
  std::array<std::uint8_t,64*1024> block;
  while (!image.empty()) {
    const auto chunk=image.first(std::min(image.size(),block.size()));
    if (!runtime::journal_read_exact_v1(fd,offset,block.data(),chunk.size()) ||
        !std::equal(chunk.begin(),chunk.end(),block.begin())) return false;
    crc->update(std::span(block).first(chunk.size()));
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
bool matches_binding(const Grc2RecordV1& record,
                     const Grc2JournalBindingV1& binding) noexcept {
  auto source=binding.ingress_genesis;
  source.sequence=record.ingress.sequence;
  source.byte_size=record.ingress.byte_size;
  source.prefix_crc32=record.ingress.prefix_crc32;
  return record.identity==binding.identity && record.predecessor==binding.predecessor &&
         record.source_authority==binding.source_authority && record.ingress==source;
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
  recovery_sequence_=witness_.sequence;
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
    const Grc2JournalAckV1& write) const noexcept {
  const auto expected=encode_grc2(write.record);
  if (!expected || !write.record.sequence || !matches_binding(write.record,binding_) ||
      write.record.sequence>std::numeric_limits<std::uint64_t>::max()/
          Grc2FrameV1{}.size() ||
      write.byte_cut!=write.record.sequence*Grc2FrameV1{}.size())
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
  const auto retained=std::min<std::uint64_t>(
      verified_journal_.size(),write.byte_cut-expected->size());
  // Historical ACKs reach here only after the full witness image and the
  // individual witness were reread. Its CRC was bound to these journal
  // bytes by witness_write or verify_chain. Still compare every requested
  // byte, including the decoded target, before accepting the saved CRC.
  std::optional<std::uint32_t> known_crc;
  if (verified_journal_.size()==write.byte_cut) {
    known_crc=verified_crc_.value();
  } else if (write.record.sequence<witness_.sequence &&
             verified_journal_.size()==witness_.byte_cut &&
             verified_witnesses_.size()==witness_.sequence*Witness{}.size()) {
    Witness saved{};
    std::copy_n(verified_witnesses_.data()+(write.record.sequence-1)*saved.size(),
                saved.size(),saved.begin());
    known_crc=static_cast<std::uint32_t>(get(saved,28,8));
  }
  const bool next_frame=verified_journal_.size()==retained;
  if (valid && retained)
    valid=matches_image(fd,0,std::span(verified_journal_).first(retained),
                        known_crc || next_frame ? nullptr : &running);
  if (valid && next_frame) running=verified_crc_;
  for (std::uint64_t sequence=retained/expected->size()+1;valid &&
       sequence<=write.record.sequence;++sequence) {
    Grc2FrameV1 frame{};
    valid=read_all(fd,frame,(sequence-1)*frame.size()) &&
          decode_grc2(frame,binding_.identity,sequence).has_value();
    if (valid) {
      if (known_crc) {
        const auto target=std::span(verified_journal_).subspan(retained,frame.size());
        if (!std::equal(frame.begin(),frame.end(),target.begin())) {
          valid=false;
          break;
        }
      } else {
        running.update(frame);
      }
      if (sequence==write.record.sequence) {
        valid=frame==*expected &&
            get(frame,372,4)==write.frame_crc;
      }
    }
  }
  valid=valid && known_crc.value_or(running.value())==write.prefix_crc &&
      same_file(fd,journal_path_,after) &&
      before.st_size==after.st_size && same_times(before,after) &&
      static_cast<std::uint64_t>(after.st_dev)==witness_.file.device &&
      static_cast<std::uint64_t>(after.st_ino)==witness_.file.inode;
  ::close(fd);
  return valid;
}

// On reopen, individually valid witness records are not enough. Bind
// each to its journal frame and running CRC, including older records.
// When catching up, check the whole recovered input before appending any
// unwitnessed suffix. A direct reader without catch_up uses the same scan.
bool Grc2TransitionAnchorV1::verify_chain(
    std::span<const Grc2JournalAckV1> recovered,
    std::vector<std::uint8_t>* image) const noexcept {
  const auto count=image ? recovered.size() : witness_.sequence;
  if (count<witness_.sequence || count>65536) return false;
  struct stat before{},after{},journal_before{},journal_after{};
  Header head{};
  if (!same_file(descriptor_,path_,before) || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=byte_cut_ ||
      !read_all(descriptor_,head,0) ||
      head!=header(binding_,witness_.file,grc2_path_hash_v1(journal_path_)) ||
      !matches_image(descriptor_,head.size(),verified_witnesses_)) return false;
  const int fd=::open(journal_path_.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  bool valid=same_file(fd,journal_path_,journal_before) && journal_before.st_size>=0 &&
      static_cast<std::uint64_t>(journal_before.st_dev)==witness_.file.device &&
      static_cast<std::uint64_t>(journal_before.st_ino)==witness_.file.inode &&
      static_cast<std::uint64_t>(journal_before.st_size)>=count*Grc2FrameV1{}.size() &&
      matches_image(fd,0,verified_journal_);
  runtime::JournalCrc32V1 running;
  auto previous=binding_.ingress_genesis;
  for (std::size_t i=0;valid && i<count;++i) {
    Grc2FrameV1 frame{};
    if (!read_all(fd,frame,i*frame.size())) { valid=false; break; }
    const auto record=decode_grc2(frame,binding_.identity,i+1);
    if (!record || !matches_binding(*record,binding_) ||
        (record->ingress!=previous &&
         (record->ingress.sequence<=previous.sequence ||
          record->ingress.byte_size<=previous.byte_size))) {
      valid=false;
      break;
    }
    previous=record->ingress;
    running.update(frame);
    const Grc2JournalAckV1 actual{*record,(i+1)*frame.size(),
        witness_.file.device,witness_.file.inode,
        static_cast<std::uint32_t>(get(frame,372,4)),running.value()};
    if (i<witness_.sequence) {
      Witness bytes{};
      valid=read_all(descriptor_,bytes,head.size()+i*bytes.size()) &&
            bytes==witness_frame(actual);
      // Bind the retained CRC to the same witness as this replayed frame,
      // even on a filesystem where a rewrite may not change timestamps.
      if (valid && image && (i+1)*bytes.size()<=verified_witnesses_.size())
        valid=std::equal(bytes.begin(),bytes.end(),verified_witnesses_.data()+i*bytes.size());
      if (i+1==witness_.sequence)
        valid=valid && actual.byte_cut==witness_.byte_cut &&
              actual.frame_crc==witness_.frame_crc && actual.prefix_crc==witness_.prefix_crc;
    }
    if (valid && image) {
      const auto& ack=recovered[i];
      const auto expected=encode_grc2(ack.record);
      valid=expected && *expected==frame && ack.device==actual.device &&
            ack.inode==actual.inode && ack.byte_cut==actual.byte_cut &&
            ack.frame_crc==actual.frame_crc && ack.prefix_crc==actual.prefix_crc;
      if (valid && i<witness_.sequence) remember(*image,i*frame.size(),frame);
    }
  }
  valid=valid && same_file(fd,journal_path_,journal_after) &&
        journal_before.st_size==journal_after.st_size && same_times(journal_before,journal_after) &&
        same_file(descriptor_,path_,after) && before.st_size==after.st_size &&
        same_times(before,after);
  ::close(fd);
  return valid;
}

bool Grc2TransitionAnchorV1::anchor_matches() const noexcept {
  if (verified_journal_.size()!=witness_.byte_cut ||
      Header{}.size()+verified_witnesses_.size()!=byte_cut_) return verify_chain();
  Header actual{};
  return file_matches() && read_all(descriptor_,actual,0) &&
         actual==header(binding_,witness_.file,grc2_path_hash_v1(journal_path_)) &&
         matches_image(descriptor_,actual.size(),verified_witnesses_);
}

bool Grc2TransitionAnchorV1::verifies_witnessed_ack(
    const Grc2JournalAckV1& ack) const noexcept {
  if (!healthy() || !ack.record.sequence ||
      ack.record.sequence>witness_.sequence ||
      ack.device!=witness_.file.device ||
      ack.inode!=witness_.file.inode ||
      !matches_binding(ack.record,binding_) ||
      !file_matches()) return false;
  struct stat before{},after{};
  if (!same_file(descriptor_,path_,before) || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=byte_cut_) return false;
  Witness actual{};
  return anchor_matches() &&
      read_all(descriptor_,actual,Header{}.size()+(ack.record.sequence-1)*actual.size()) &&
      actual==witness_frame(ack) && verify_write(ack) &&
      same_file(descriptor_,path_,after) &&
      before.st_size==after.st_size && same_times(before,after);
}

// The live caller supplies the causal journal's durable ACK after its
// monotone ingress check. Opening a journal independently checks each step.
bool Grc2TransitionAnchorV1::witness_write(
    const Grc2JournalAckV1& write) noexcept {
  if (!healthy() || write.device!=witness_.file.device ||
      write.inode!=witness_.file.inode ||
      write.record.sequence>65536 ||
      write.record.sequence>std::numeric_limits<std::uint64_t>::max()/
          Grc2FrameV1{}.size() ||
      write.record.sequence!=witness_.sequence+1 ||
      write.byte_cut!=write.record.sequence*Grc2FrameV1{}.size() ||
      !anchor_matches() || !verify_write(write))
    return false;
  const auto bytes=witness_frame(write);
  struct stat after{};
  if (byte_cut_>static_cast<std::uint64_t>(
          std::numeric_limits<off_t>::max())-bytes.size() ||
      !write_all(descriptor_,bytes,byte_cut_,
                 hooks_.fail_witness_write_after_bytes) ||
      hooks_.fail_witness_data_sync || ::fsync(descriptor_)!=0 ||
      !same_file(descriptor_,path_,after) || after.st_size<0 ||
      static_cast<std::uint64_t>(after.st_size)!=byte_cut_+bytes.size()) {
    fail(Grc2AnchorStatusV1::IoError);
    return false;
  }
  remember(verified_witnesses_,byte_cut_-Header{}.size(),bytes);
  const auto frame=encode_grc2(write.record);
  if (frame) {
    const auto before=verified_journal_.size();
    remember(verified_journal_,write.byte_cut-frame->size(),*frame);
    if (verified_journal_.size()!=before) verified_crc_.update(*frame);
  }
  byte_cut_+=bytes.size();
  witness_={{write.device,write.inode},write.record.sequence,
            write.byte_cut,write.prefix_crc,write.frame_crc};
  if (!verifies_witnessed_ack(write)) {
    fail(Grc2AnchorStatusV1::IoError);
    return false;
  }
  return true;
}

bool Grc2TransitionAnchorV1::catch_up(
    std::span<const Grc2JournalAckV1> recovered) noexcept {
  if (!healthy()) return false;
  if (!file_matches() || recovered.size()<witness_.sequence || recovered.size()>65536 ||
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
  std::vector<std::uint8_t> image;
  if (!verify_chain(recovered,&image)) {
    fail(Grc2AnchorStatusV1::BindingMismatch);
    return false;
  }
  verified_journal_.swap(image);
  verified_crc_={};
  verified_crc_.update(verified_journal_);
  for (std::size_t i=static_cast<std::size_t>(witness_.sequence);
       i<recovered.size();++i) {
    if (!witness_write(recovered[i])) {
      if (healthy()) fail(Grc2AnchorStatusV1::BindingMismatch);
      return false;
    }
  }
  if (!file_matches() ||
      !journal_matches(recovered.size()*Grc2FrameV1{}.size(),true)) {
    fail(Grc2AnchorStatusV1::BindingMismatch);
    return false;
  }
  recovery_sequence_=witness_.sequence;
  return true;
}

} // namespace gtrader::trading_sim
