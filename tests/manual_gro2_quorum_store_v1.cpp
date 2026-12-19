#include <gtrader/ems/gro2_process_store_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/random.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs=std::filesystem;
namespace ems=gtrader::ems;
namespace runtime=gtrader::runtime;
using Store=ems::Gro2ProcessStoreV1;
using Ready=ems::Gro2ReadyStatusV1;
using Unknown=ems::Gro2UnknownStatusV1;
using Digest=std::array<std::uint8_t,32>;
constexpr auto frame_size=ems::Gro2FrameV1{}.size();

bool number(std::string_view text,std::uint64_t& value) {
  const auto end=text.data()+text.size();
  const auto result=std::from_chars(text.data(),end,value,10);
  return result.ec==std::errc{} && result.ptr==end && value!=0;
}

// Use the same canonical Ready records as gro2_process_store_v1_test.
ems::Gro2RecordV1 plan(std::uint64_t id) {
  ems::Gro2RecordV1 record;
  for (std::size_t i=0;i<46;++i) record.fields[i]=i+1;
  record.fields[0]=id;
  record.fields[10]=100+id;
  record.fields[11]=1;
  record.fields[26]=0;
  if (id>1) {
    record.version=2;
    record.fields[46]=37;
  }
  return record;
}

struct Fixture {
  ems::Gro2WriterRetirementV1 retirement;
  ems::Gro2ContinuationManifestReceiptV1 receipt;
  fs::path active(std::size_t generation) const {
    return ems::gro2_continuation_path_v1(retirement.snapshot.source_path,generation);
  }
  fs::path cut(std::size_t generation) const {
    return ems::gro2_manifest_cut_path_v1(receipt.path,generation);
  }
};

Fixture publish(const fs::path& root,std::uint64_t cluster,std::uint64_t port) {
  assert(fs::create_directory(root));
  const auto source=root/"packed"/"routes.gro2";
  const auto manifest=source.parent_path()/"manifest.g2m";
  const auto witness=root/"independent.g2h";
  Digest nonce{},digest{};
  assert(::getentropy(nonce.data(),nonce.size())==0 && nonce!=Digest{});
  const ems::Gro2QuorumConfigV1 config{cluster,port,nonce};
  const auto frame=ems::encode_gro2(plan(1));
  assert(frame && runtime::plugin_sha256_bytes_v1(*frame,digest));
  const auto retirement=ems::publish_gro2_packed_genesis_v1(
      source,*frame,digest,2,witness,config);
  assert(retirement && retirement->snapshot.quorum==config);
  const auto initial=[&] {
    ems::Gro2WalV1 active(*retirement,ems::Gro2WalOpenModeV1::CreateNew);
    return ems::publish_gro2_continuation_cut_store_v1(
        ems::gro2_manifest_cut_path_v1(manifest,0),active);
  }();
  assert(initial);
  const auto receipt=ems::publish_gro2_continuation_manifest_v1(
      manifest,*retirement,*initial,witness);
  assert(receipt && receipt->witness && receipt->quorum_genesis);
  return {*retirement,*receipt};
}

// Compare both file identities and bytes. A rollback rewrites the exact
// same three inodes so that only the independently held head distinguishes it.
struct Image {
  fs::path path;
  dev_t device;
  ino_t inode;
  std::vector<std::uint8_t> bytes;
  bool operator==(const Image&) const=default;

  explicit Image(const fs::path& name):path(name) {
    const int fd=::open(name.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    struct stat info{};
    assert(fd>=0 && ::fstat(fd,&info)==0 && S_ISREG(info.st_mode) &&
           info.st_nlink==1 && info.st_size>=0);
    device=info.st_dev;
    inode=info.st_ino;
    bytes.resize(static_cast<std::size_t>(info.st_size));
    assert(runtime::journal_read_exact_v1(fd,0,bytes.data(),bytes.size()));
    assert(::close(fd)==0);
  }

  void restore() const {
    const int fd=::open(path.c_str(),O_WRONLY|O_CLOEXEC|O_NOFOLLOW);
    struct stat info{};
    assert(fd>=0 && ::fstat(fd,&info)==0 && info.st_dev==device &&
           info.st_ino==inode && info.st_nlink==1);
    assert(::ftruncate(fd,0)==0 && runtime::journal_write_exact_v1(
        fd,bytes.data(),bytes.size()) && ::fsync(fd)==0 && ::close(fd)==0);
    assert(Image(path)==*this);
  }
};

auto head(const Fixture& f,std::size_t generation) {
  return std::array{Image(f.active(generation)),Image(f.cut(generation)),
                    Image(f.receipt.witness->path),Image(f.receipt.path)};
}

void denied(Unknown result) {
  assert(result==Unknown::Unavailable || result==Unknown::IoError);
}

void rejected(const Fixture& f) {
  Store replay(f.retirement,f.receipt);
  assert(!replay.healthy() && !replay.retained() && !replay.ready(1));
  denied(replay.append_unknown_if_ready(plan(1)));
}

void check_binding(const Fixture& f) {
  {
    // No competing writer exists. A local-only manifest must refuse this root.
    ems::Gro2ContinuationManifestV1 local(f.receipt,f.retirement);
    assert(!local.latest() && !local.quorum_current());
  }
  auto missing=f;
  missing.receipt.quorum_genesis=0;
  rejected(missing);
  {
    ems::Gro2ContinuationManifestV1 stripped(missing.receipt,f.retirement);
    assert(!stripped.latest() && !stripped.quorum_current());
  }
  missing=f;
  missing.retirement.snapshot.quorum={};
  rejected(missing);
  missing.receipt.quorum_genesis=0;
  rejected(missing);
}

void rotate(Store& writer,std::size_t generation) {
  assert(writer.healthy() && writer.retained() && writer.generation()==generation);
  const auto pending=plan(generation+1);
  const auto next=plan(generation+2);
  assert(writer.unknown(pending.fields[0])==false);
  assert(writer.append_unknown_if_ready(pending)==Unknown::Appended);
  assert(writer.append_ready(next)==Ready::Appended);
  assert(writer.append_ready(next)==Ready::Replay);
  assert(writer.append_unknown_if_ready(next)==Unknown::SegmentFull);
  assert(writer.rotate() && writer.generation()==generation+1);
  assert(writer.unknown(next.fields[0])==false && writer.retained());
}

void check_cold_head(Store& writer,const Fixture& f) {
  assert(writer.process_id()>0 && writer.process_id()!=::getpid() &&
         writer.healthy() && writer.retained() && writer.generation()==2);
  for (const std::uint64_t id:{1U,2U}) {
    const auto evidence=writer.capture_unknown(id);
    const auto& source=f.retirement.snapshot;
    assert(evidence && evidence->path==source.source_path &&
           evidence->device==source.archive.source.device &&
           evidence->inode==source.archive.source.inode &&
           evidence->ready_offset==(2*id-2)*frame_size &&
           evidence->unknown_offset==(2*id-1)*frame_size &&
           evidence->ready.fields==plan(id).fields && evidence->unknown.fields[0]==id);
    assert(writer.append_unknown_if_ready(plan(id))==Unknown::AlreadyUnknown);
  }
  assert(writer.unknown(3)==false && !fs::file_size(f.active(2)));
}

void check_rollback(const Fixture& f) {
  const auto before=[&] {
    Store writer(f.retirement,f.receipt);
    rotate(writer,0);
    const auto saved=head(f,1);
    assert(writer.append_unknown_if_ready(plan(2))==Unknown::Appended);
    return saved;
  }();
  const auto after=head(f,1);
  assert(before[0]!=after[0] && before[1]!=after[1] && before[2]!=after[2] &&
         before[3]==after[3]);
  {
    Store fresh(f.retirement,f.receipt);
    assert(fresh.healthy() && fresh.generation()==1 && fresh.unknown(2)==true);
  }
  for (std::size_t i=0;i<3;++i) before[i].restore();
  assert(head(f,1)==before);
  rejected(f);
  assert(head(f,1)==before);
}

void check_range_fault(const Fixture& f,bool append_first) {
  {
    Store writer(f.retirement,f.receipt);
    rotate(writer,0);
  }
  const auto selected=ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement);
  assert(selected);
  {
    Store writer(f.retirement,f.receipt);
    assert(writer.healthy() && writer.generation()==1);
    const auto saved=head(f,1);
    const Image old_segment(f.active(0));
    assert(old_segment.bytes.size()==2*frame_size && writer.capture_unknown(1));
    // The external alarm covers the whole retained range, including the
    // sealed first generation. No local corruption masks a missed alarm.
    assert(ems::report_gro2_range_fault_v1(f.retirement,f.receipt));
    if (!append_first) assert(!writer.healthy());
    denied(writer.append_unknown_if_ready(plan(2)));
    const auto next=writer.append_ready(plan(3));
    assert(next==Ready::Unavailable || next==Ready::IoError);
    assert(!writer.healthy() && !writer.retained() && !writer.capture_unknown(1) &&
           head(f,1)==saved && Image(f.active(0))==old_segment);
  }
  rejected(f);
  assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement));
  ems::Gro2ContinuationCutStoreV1 store(selected->store);
  const auto retained=store.latest();
  assert(retained);
  ems::Gro2WalV1 raw(selected->chain,*retained);
  ems::Gro2RecordV1 observed;
  assert(raw.healthy() && !raw.ready(2) && !raw.unknown(1) &&
      !raw.capture_unknown(1) && !raw.has_ready_version(1) &&
      raw.read_plan(2,observed)==ems::Gro2PlanStatusV1::Unavailable);
  denied(raw.append_unknown_if_ready(plan(2)));
}
} // namespace

// The controller removes quorum after READY and restores it after OUTAGE.
// A newline confirms each transition. Use a disposable loopback cluster.
int main(int argc,char** argv) {
  if (argc==2 && std::string_view(argv[1])=="--gro2-storage-child-v1")
    return ems::run_gro2_storage_child_v1();
  if (argc!=3) return 2;
  constexpr std::string_view prefix="http://127.0.0.1:";
  const std::string_view endpoint=argv[1];
  std::uint64_t port{},cluster{};
  if (!endpoint.starts_with(prefix) || !number(endpoint.substr(prefix.size()),port) ||
      port>65535 || !number(argv[2],cluster)) return 2;
  ems::enable_gro2_storage_host_v1();
  Digest digest{};
  if (!runtime::plugin_sha256_bytes_v1(ems::Gro2FrameV1{},digest)) return 77;
  char path[]="/tmp/gro2-quorum-store-XXXXXX";
  assert(::mkdtemp(path));
  const auto root=fs::canonical(path);
  const auto primary=publish(root/"primary",cluster,port);
  check_binding(primary);
  {
    Store writer(primary.retirement,primary.receipt);
    rotate(writer,0);
    rotate(writer,1);
    check_cold_head(writer,primary);
  }
  check_rollback(publish(root/"rollback",cluster,port));
  check_range_fault(publish(root/"old-block-fault",cluster,port),false);
  check_range_fault(publish(root/"write-after-fault",cluster,port),true);
  const auto second=publish(root/"outage-write",cluster,port);
  const auto saved=head(primary,2);
  const auto other=head(second,0);
  std::optional<Store> writer(std::in_place,primary.retirement,primary.receipt);
  std::optional<Store> append_first(std::in_place,second.retirement,second.receipt);
  check_cold_head(*writer,primary);
  assert(append_first->healthy() && append_first->unknown(1)==false);

  std::string line;
  std::cout<<"READY"<<std::endl;
  if (!std::getline(std::cin,line)) return 3;
  assert(!writer->healthy() && !writer->retained());
  denied(writer->append_unknown_if_ready(plan(3)));
  const auto ready=writer->append_ready(plan(4));
  assert(ready==Ready::Unavailable || ready==Ready::IoError);
  denied(append_first->append_unknown_if_ready(plan(1)));
  assert(!append_first->healthy() && !append_first->retained());
  // Drop this independent supervisor lock before trying a cold open so
  // contention cannot account for the outage rejection.
  append_first.reset();
  rejected(second);
  assert(head(primary,2)==saved && head(second,0)==other);

  std::cout<<"OUTAGE"<<std::endl;
  if (!std::getline(std::cin,line)) return 4;
  assert(!writer->healthy() && !writer->retained());
  denied(writer->append_unknown_if_ready(plan(3)));
  writer.reset();
  {
    Store restored(primary.retirement,primary.receipt);
    check_cold_head(restored,primary);
    Store restored_second(second.retirement,second.receipt);
    assert(restored_second.healthy() && restored_second.unknown(1)==false);
    assert(head(primary,2)==saved && head(second,0)==other);
  }
  fs::remove_all(root);
  std::cout<<"RESTORED"<<std::endl;
}
