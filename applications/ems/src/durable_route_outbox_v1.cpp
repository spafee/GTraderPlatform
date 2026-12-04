#include <gtrader/ems/durable_route_outbox_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace gtrader::ems {
namespace {
using Fields=std::array<std::uint64_t,32>;
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kFrameSize=4+4+2+2+32*8+4+4;
constexpr std::uint32_t kCommit=0x434f4d54;

void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    bytes.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& bytes,std::size_t at,int width) {
  std::uint64_t result{};
  for (int i=0;i<width;++i)
    result=(result<<8)|bytes[at+static_cast<std::size_t>(i)];
  return result;
}
std::uint32_t crc_update(std::uint32_t result,const std::uint8_t* data,
                         std::size_t size) {
  for (std::size_t i=0;i<size;++i) {
    result^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(result&1U);
      result=(result>>1U)^(0xedb88320U&mask);
    }
  }
  return result;
}
std::uint32_t crc(const std::uint8_t* data,std::size_t size) {
  return ~crc_update(0xffffffffU,data,size);
}
std::optional<std::pair<std::uint64_t,std::uint32_t>> file_cut(
    int fd) noexcept {
  struct stat info{};
  if (::fstat(fd,&info)!=0 || info.st_size<0) return std::nullopt;
  std::array<std::uint8_t,4096> block{};
  std::uint32_t value=0xffffffffU;
  std::uint64_t at{};
  const auto length=static_cast<std::uint64_t>(info.st_size);
  while (at<length) {
    const auto wanted=static_cast<std::size_t>(
        std::min<std::uint64_t>(block.size(),length-at));
    const auto count=::pread(fd,block.data(),wanted,static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return std::nullopt;
    value=crc_update(value,block.data(),static_cast<std::size_t>(count));
    at+=static_cast<std::uint64_t>(count);
  }
  if (::fstat(fd,&info)!=0 || info.st_size<0 ||
      static_cast<std::uint64_t>(info.st_size)!=length)
    return std::nullopt;
  return std::pair{length,~value};
}
Bytes encode(std::uint16_t type,const Fields& fields) {
  Bytes bytes{'G','R','O','1'};
  put(bytes,kFrameSize,4); put(bytes,1,2); put(bytes,type,2);
  for (const auto value:fields) put(bytes,value,8);
  put(bytes,crc(bytes.data(),bytes.size()),4);
  put(bytes,kCommit,4);
  return bytes;
}
bool decode(const Bytes& bytes,std::uint16_t& type,Fields& fields) {
  if (bytes.size()!=kFrameSize || bytes[0]!='G' || bytes[1]!='R' ||
      bytes[2]!='O' || bytes[3]!='1' ||
      get(bytes,4,4)!=kFrameSize || get(bytes,8,2)!=1 ||
      get(bytes,kFrameSize-4,4)!=kCommit ||
      get(bytes,kFrameSize-8,4)!=crc(bytes.data(),kFrameSize-8))
    return false;
  type=static_cast<std::uint16_t>(get(bytes,10,2));
  if (type<1 || type>9)
    return false;
  for (std::size_t i=0;i<fields.size();++i)
    fields[i]=get(bytes,12+i*8,8);
  return true;
}
bool prefix_is_torn_frame(const Bytes& bytes) {
  const auto ready=encode(1,Fields{});
  const auto unknown=encode(2,Fields{});
  const auto bound=encode(3,Fields{});
  const auto decision=encode(4,Fields{});
  const auto session=encode(5,Fields{});
  const auto crossing=encode(6,Fields{});
  const auto attachment=encode(7,Fields{});
  const auto source_attachment=encode(8,Fields{});
  const auto handoff_attachment=encode(9,Fields{});
  const auto prefix=std::min(bytes.size(),std::size_t{12});
  for (std::size_t i=0;i<prefix;++i)
    if (bytes[i]!=ready[i] && bytes[i]!=unknown[i] &&
        bytes[i]!=bound[i] && bytes[i]!=decision[i] &&
        bytes[i]!=session[i] && bytes[i]!=crossing[i] &&
        bytes[i]!=attachment[i] && bytes[i]!=source_attachment[i] &&
        bytes[i]!=handoff_attachment[i])
      return false;
  return true;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
         ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0;
  ::close(fd);
  return ok;
}
bool write_all(int fd,const Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto count=::write(fd,bytes.data()+at,bytes.size()-at);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
bool read_at(int fd,off_t offset,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto count=::pread(fd,bytes.data()+at,bytes.size()-at,
                             offset+static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
void encode_intent(Fields& f,std::size_t at,
                   const contracts::ExecutionIntentV1& intent) {
  f[at]=intent.intent_id;
  f[at+1]=intent.tenant_id;
  f[at+2]=intent.account_id;
  f[at+3]=intent.book_id;
  f[at+4]=intent.venue_id;
  f[at+5]=intent.instrument_id;
  f[at+6]=static_cast<std::uint64_t>(intent.side);
  f[at+7]=std::bit_cast<std::uint64_t>(intent.limit_price_ticks);
  f[at+8]=intent.open_quantity_lots;
  f[at+9]=intent.risk_admission_token;
}
contracts::ExecutionIntentV1 decode_intent(const Fields& f,std::size_t at) {
  return {f[at],f[at+1],f[at+2],f[at+3],f[at+4],f[at+5],
          static_cast<contracts::Side>(f[at+6]),
          std::bit_cast<std::int64_t>(f[at+7]),f[at+8],f[at+9]};
}
std::array<std::uint64_t,6> reference_fields(
    const market_reference::MarketReferenceCutV1& cut) {
  std::uint64_t hash=14695981039346656037ULL;
  for (const unsigned char byte:cut.path.string()) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  return {cut.publication_sequence,cut.device,cut.inode,cut.byte_length,
          cut.prefix_crc,hash};
}
std::array<std::uint64_t,6> decision_fields(
    const market_reference::MarketReferenceCutV1& cut,
    const strategy_sim::DurableCandidateReceiptV1& receipt) {
  return {cut.publication_sequence,cut.device,cut.inode,cut.byte_length,
          cut.prefix_crc,
          strategy_sim::candidate_receipt_fingerprint(receipt)};
}
std::uint64_t path_hash(const std::filesystem::path& path) {
  std::uint64_t value=14695981039346656037ULL;
  for (const unsigned char byte:path.string()) {
    value^=byte;
    value*=1099511628211ULL;
  }
  return value;
}
std::optional<std::array<std::uint64_t,5>> capture_path_cut(
    const std::filesystem::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat info{};
  const bool identity=same_file(fd,path) && ::fstat(fd,&info)==0;
  const auto cut=identity ? file_cut(fd) : std::nullopt;
  const bool retained=same_file(fd,path);
  ::close(fd);
  if (!cut || !retained) return std::nullopt;
  return std::array<std::uint64_t,5>{path_hash(path),
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),cut->first,cut->second};
}
bool matches_path_prefix(const std::filesystem::path& path,
    const std::array<std::uint64_t,5>& saved) {
  if (path_hash(path)!=saved[0]) return false;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat info{};
  bool good=same_file(fd,path) && ::fstat(fd,&info)==0 &&
      static_cast<std::uint64_t>(info.st_dev)==saved[1] &&
      static_cast<std::uint64_t>(info.st_ino)==saved[2] &&
      info.st_size>=0 && static_cast<std::uint64_t>(info.st_size)>=saved[3];
  std::array<std::uint8_t,4096> block{};
  std::uint32_t value=0xffffffffU;
  std::uint64_t at{};
  while (good && at<saved[3]) {
    const auto wanted=static_cast<std::size_t>(
        std::min<std::uint64_t>(block.size(),saved[3]-at));
    const auto count=::pread(fd,block.data(),wanted,static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) { good=false; break; }
    value=crc_update(value,block.data(),static_cast<std::size_t>(count));
    at+=static_cast<std::uint64_t>(count);
  }
  good=good && ~value==saved[4] && same_file(fd,path);
  ::close(fd);
  return good;
}
bool matches_registered_source_prefix(
    const execution_flow::DurableIngressSourceRegistry& registry,
    const std::array<std::uint64_t,5>& cut) {
  const execution_flow::RegisteredIngressSourceV1* match=nullptr;
  for (const auto& registered:registry.sources()) {
    if (path_hash(registered.path)!=cut[0]) continue;
    if (match) return false;
    match=&registered;
  }
  return match && match->device==cut[1] && match->inode==cut[2] &&
      matches_path_prefix(match->path,cut);
}
std::array<std::uint64_t,6> crossing_fields(
    const CrossingRouteOwnerV1& owner,
    const CrossingRouteWitnessV1& witness) {
  return {witness.device,witness.inode,witness.byte_size,
          witness.prefix_crc32,
          static_cast<std::uint64_t>(witness.kind),path_hash(owner.path())};
}
bool receipt_matches_intent(
    const strategy_sim::DurableCandidateReceiptV1& receipt,
    const contracts::ExecutionIntentV1& intent,
    const market_reference::MarketReferenceCutV1& cut) {
  const auto& candidate=receipt.intent;
  const auto& r=receipt.reference_cut;
  return candidate.risk_admission_token==0 &&
      candidate.intent_id==intent.intent_id &&
      candidate.tenant_id==intent.tenant_id &&
      candidate.account_id==intent.account_id &&
      candidate.book_id==intent.book_id &&
      candidate.venue_id==intent.venue_id &&
      candidate.instrument_id==intent.instrument_id &&
      candidate.side==intent.side &&
      candidate.limit_price_ticks==intent.limit_price_ticks &&
      candidate.open_quantity_lots==intent.open_quantity_lots &&
      r.path==cut.path && r.device==cut.device && r.inode==cut.inode &&
      r.byte_length==cut.byte_length && r.prefix_crc==cut.prefix_crc &&
      r.publication_sequence==cut.publication_sequence;
}
bool reference_scope_matches(const contracts::ExecutionIntentV1& intent,
    const market_reference::MarketReferenceCutV1& cut) {
  const auto& r=cut.reference;
  return r.valid() && r.book.tenant_id==intent.tenant_id &&
      r.book.account_id==intent.account_id && r.book.book_id==intent.book_id &&
      r.instrument.venue_id==intent.venue_id &&
      r.instrument.instrument_id==intent.instrument_id;
}
Fields ready_fields(const RoutePlanV1& plan,
                    const contracts::ExecutionIntentV1& intent,
                    const risk::AdmissionV1& admission,
                    const std::optional<std::array<std::uint64_t,6>>& binding
                        =std::nullopt) {
  Fields f{};
  encode_intent(f,0,intent);
  encode_intent(f,10,admission.intent);
  f[20]=admission.token; f[21]=admission.command_id;
  f[22]=plan.plan_id; f[23]=plan.order_id;
  f[24]=plan.order_revision; f[25]=plan.reservation_id;
  if (binding) for (std::size_t i=0;i<binding->size();++i)
    f[26+i]=(*binding)[i];
  return f;
}
bool valid_ready_fields(const Fields& f,bool bound) {
  if (bound) {
    for (std::size_t i=26;i<30;++i) if (!f[i]) return false;
    if (f[30]>std::numeric_limits<std::uint32_t>::max()) return false;
  } else {
    for (std::size_t i=26;i<f.size();++i) if (f[i]) return false;
  }
  if (!f[0] || !f[1] || !f[2] || !f[4] || !f[5] || !f[8] ||
      !f[10] || !f[11] || !f[12] || !f[14] || !f[15] || !f[18] ||
      !f[20] || !f[21] || !f[22] || !f[23] || !f[24] || !f[25] ||
      (f[6]!=1 && f[6]!=2) || (f[16]!=1 && f[16]!=2))
    return false;
  for (std::size_t i=0;i<9;++i)
    if (f[i]!=f[10+i]) return false;
  if (f[9]!=f[20] || f[19]!=0) return false;
  return true;
}
bool valid_crossing_fields(const Fields& f) {
  auto base=f;
  for (std::size_t i=26;i<base.size();++i) base[i]=0;
  return valid_ready_fields(base,false) && f[26] && f[27] && f[28] &&
      f[29]<=std::numeric_limits<std::uint32_t>::max() && f[30]==1 &&
      f[31];
}
} // namespace

DurableRouteOutboxV1::DurableRouteOutboxV1(
    std::filesystem::path path,OutboxOpenModeV1 mode,
    std::function<int(int)> sync)
    :path_(std::move(path)),owner_pid_(::getpid()),
     sync_(sync ? std::move(sync) : std::function<int(int)>(::fsync)) {
  bool created=false;
  if (mode==OutboxOpenModeV1::CreateIfMissing) {
    descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (descriptor_>=0) created=true;
    else if (errno!=EEXIST) { status_=OutboxStatusV1::IoError; return; }
  }
  if (descriptor_<0)
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0) {
    status_=errno==ENOENT ? OutboxStatusV1::Missing : OutboxStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=errno==EWOULDBLOCK ? OutboxStatusV1::WriterBusy
                              : OutboxStatusV1::IoError;
    return;
  }
  if (!same_file(descriptor_,path_) ||
      (created && !sync_parent(path_))) {
    status_=OutboxStatusV1::IoError; return;
  }
  recover();
}
DurableRouteOutboxV1::~DurableRouteOutboxV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurableRouteOutboxV1::fail(OutboxStatusV1 status) noexcept {
  status_=status;
}
bool DurableRouteOutboxV1::path_identity_matches() const noexcept {
  return owner_pid_==::getpid() && same_file(descriptor_,path_);
}
bool DurableRouteOutboxV1::writable() const noexcept {
  return status_==OutboxStatusV1::Ready && cut_matches();
}
bool DurableRouteOutboxV1::capture_cut() noexcept {
  if (!path_identity_matches()) return false;
  const auto cut=file_cut(descriptor_);
  if (!cut) return false;
  journal_bytes_=cut->first;
  journal_crc_=cut->second;
  return path_identity_matches();
}
bool DurableRouteOutboxV1::cut_matches() const noexcept {
  if (!path_identity_matches()) return false;
  const auto cut=file_cut(descriptor_);
  return cut && cut->first==journal_bytes_ && cut->second==journal_crc_ &&
      path_identity_matches();
}
void DurableRouteOutboxV1::recover() {
  struct stat info{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<0) { fail(OutboxStatusV1::IoError); return; }
  off_t at{};
  while (at<info.st_size) {
    const auto remaining=info.st_size-at;
    if (remaining<static_cast<off_t>(kFrameSize)) {
      Bytes tail(static_cast<std::size_t>(remaining));
      if (at==0 || !read_at(descriptor_,at,tail) ||
          !prefix_is_torn_frame(tail) ||
          ::ftruncate(descriptor_,at)!=0 || ::fsync(descriptor_)!=0 ||
          !path_identity_matches()) {
        fail(OutboxStatusV1::Corrupt); return;
      }
      break;
    }
    Bytes bytes(kFrameSize);
    std::uint16_t type{};
    Fields f{};
    if (!read_at(descriptor_,at,bytes) || !decode(bytes,type,f)) {
      fail(OutboxStatusV1::Corrupt); return;
    }
    if (type==1 || type==3 || type==4 || type==6) {
      if (!(type==6 ? valid_crossing_fields(f) :
            valid_ready_fields(f,type!=1))) {
        fail(OutboxStatusV1::Corrupt); return;
      }
      const auto intent=decode_intent(f,0);
      const risk::AdmissionV1 admission{f[20],f[21],decode_intent(f,10)};
      const RoutePlanV1 plan{f[22],intent.intent_id,intent.tenant_id,
          intent.account_id,f[23],f[24],f[25],intent.venue_id,
          intent.instrument_id,intent.open_quantity_lots,admission.token,
          intent.side,intent.limit_price_ticks};
      for (const auto& [other_id,other]:entries_) {
        (void)other_id;
        if (other.admission.token==admission.token) {
          fail(OutboxStatusV1::Corrupt); return;
        }
      }
      std::optional<std::array<std::uint64_t,6>> binding;
      if (type==3 || type==4 || type==6) {
        binding.emplace();
        for (std::size_t i=0;i<binding->size();++i)
          (*binding)[i]=f[26+i];
      }
      if (!entries_.emplace(plan.plan_id,
                            Entry{plan,intent,admission,
                                  RouteHandoffStateV1::Ready,binding,
                                  static_cast<ReadyKind>(type),{},
                                  {},{},{},{},{},{},{},{},{}}).second) {
        fail(OutboxStatusV1::Corrupt); return;
      }
    } else if (type==7) {
      for (std::size_t i=0;i<f.size();++i)
        if (i==31) if (f[i]) {
          fail(OutboxStatusV1::Corrupt); return;
        }
      const auto found=entries_.find(f[22]);
      if (found==entries_.end() ||
          found->second.kind!=ReadyKind::Crossing ||
          found->second.state!=RouteHandoffStateV1::Ready ||
          found->second.crossing_oms_cut ||
          found->second.crossing_risk_cut || !f[0] || !f[1] ||
          !f[2] || !f[3] ||
          f[4]>std::numeric_limits<std::uint32_t>::max() ||
          found->second.crossing_registry_cut || !f[5] || !f[6] ||
          !f[7] || !f[8] ||
          f[9]>std::numeric_limits<std::uint32_t>::max() ||
          found->second.crossing_manifest_cut || !f[10] || !f[11] ||
          !f[12] || !f[13] ||
          f[14]>std::numeric_limits<std::uint32_t>::max() ||
          found->second.crossing_pair_cut || !f[15] || !f[16] ||
          !f[17] || !f[18] ||
          f[19]>std::numeric_limits<std::uint32_t>::max() ||
          found->second.crossing_internal_route_cut || !f[20] || !f[21] ||
          !f[28] || !f[29] ||
          f[30]>std::numeric_limits<std::uint32_t>::max() ||
          !f[23] || !f[24] || !f[25] || !f[26] ||
          f[27]>std::numeric_limits<std::uint32_t>::max()) {
        fail(OutboxStatusV1::Corrupt); return;
      }
      found->second.crossing_oms_cut=
          std::array<std::uint64_t,5>{f[23],f[24],f[25],f[26],f[27]};
      found->second.crossing_risk_cut=
          std::array<std::uint64_t,5>{f[0],f[1],f[2],f[3],f[4]};
      found->second.crossing_registry_cut=
          std::array<std::uint64_t,5>{f[5],f[6],f[7],f[8],f[9]};
      found->second.crossing_manifest_cut=
          std::array<std::uint64_t,5>{f[10],f[11],f[12],f[13],f[14]};
      found->second.crossing_pair_cut=
          std::array<std::uint64_t,5>{f[15],f[16],f[17],f[18],f[19]};
      found->second.crossing_internal_route_cut=
          std::array<std::uint64_t,5>{f[20],f[21],f[28],f[29],f[30]};
    } else if (type==8) {
      for (std::size_t i=0;i<f.size();++i)
        if (i>9 && (i<22 || i>26)) if (f[i]) {
          fail(OutboxStatusV1::Corrupt); return;
        }
      const auto found=entries_.find(f[22]);
      if (!f[22] || !f[0] || !f[1] || !f[2] || !f[3] ||
          f[4]>std::numeric_limits<std::uint32_t>::max() ||
          !f[5] || !f[6] || !f[7] || !f[8] ||
          f[9]>std::numeric_limits<std::uint32_t>::max() ||
          !f[23] || !f[24] || !f[25] || !f[26] ||
          found==entries_.end() ||
          found->second.kind!=ReadyKind::Crossing ||
          found->second.state!=RouteHandoffStateV1::Ready ||
          !found->second.crossing_oms_cut ||
          found->second.crossing_buy_source_cut ||
          found->second.crossing_sell_source_cut ||
          !found->second.expected_stream ||
          found->second.expected_stream->tenant_id!=f[23] ||
          found->second.expected_stream->producer_id!=f[24] ||
          found->second.expected_stream->partition_key!=f[25] ||
          found->second.expected_stream->epoch!=f[26]) {
        fail(OutboxStatusV1::Corrupt); return;
      }
      found->second.crossing_buy_source_cut=
          std::array<std::uint64_t,5>{f[0],f[1],f[2],f[3],f[4]};
      found->second.crossing_sell_source_cut=
          std::array<std::uint64_t,5>{f[5],f[6],f[7],f[8],f[9]};
    } else if (type==9) {
      for (std::size_t i=0;i<f.size();++i)
        if (i<22 || i>27) if (f[i]) {
          fail(OutboxStatusV1::Corrupt); return;
        }
      const auto found=entries_.find(f[22]);
      if (!f[22] || !f[23] || !f[24] || !f[25] || !f[26] ||
          f[27]>std::numeric_limits<std::uint32_t>::max() ||
          found==entries_.end() ||
          found->second.kind!=ReadyKind::Crossing ||
          found->second.state!=RouteHandoffStateV1::Ready ||
          !found->second.crossing_buy_source_cut ||
          !found->second.crossing_sell_source_cut ||
          found->second.crossing_handoff) {
        fail(OutboxStatusV1::Corrupt); return;
      }
      found->second.crossing_handoff=
          CrossingHoldHandoffWitnessV1{f[23],f[24],f[25],f[26],f[27]};
    } else if (type==5) {
      for (std::size_t i=0;i<f.size();++i)
        if (i<22 || i>27) if (f[i]) {
          fail(OutboxStatusV1::Corrupt); return;
        }
      const auto found=entries_.find(f[22]);
      if (!f[22] || !f[23] || !f[24] || !f[25] || !f[26] || !f[27] ||
          found==entries_.end() ||
          found->second.state!=RouteHandoffStateV1::Ready ||
          found->second.plan.expected_venue_session_id ||
          found->second.intent.tenant_id!=f[24]) {
        fail(OutboxStatusV1::Corrupt); return;
      }
      found->second.plan.expected_venue_session_id=f[23];
      found->second.expected_stream=execution::IngressStreamV1{
          f[24],f[25],f[26],f[27]};
    } else {
      for (std::size_t i=0;i<f.size();++i)
        if (i!=22 && f[i]) { fail(OutboxStatusV1::Corrupt); return; }
      const auto found=entries_.find(f[22]);
      if (found==entries_.end() ||
          found->second.state!=RouteHandoffStateV1::Ready) {
        fail(OutboxStatusV1::Corrupt); return;
      }
      if (found->second.kind==ReadyKind::Crossing &&
          (!found->second.crossing_oms_cut ||
           !found->second.crossing_risk_cut ||
           !found->second.crossing_registry_cut ||
           !found->second.crossing_manifest_cut ||
           !found->second.crossing_pair_cut ||
           !found->second.crossing_internal_route_cut ||
           !found->second.crossing_buy_source_cut ||
           !found->second.crossing_sell_source_cut ||
           !found->second.crossing_handoff)) {
        fail(OutboxStatusV1::Corrupt); return;
      }
      found->second.state=RouteHandoffStateV1::HandoffUnknown;
    }
    at+=static_cast<off_t>(kFrameSize);
  }
  if (!path_identity_matches() || ::lseek(descriptor_,0,SEEK_END)<0 ||
      !capture_cut())
    fail(OutboxStatusV1::IoError);
  else status_=OutboxStatusV1::Ready;
}
bool DurableRouteOutboxV1::append_ready(const Entry& entry) {
  if (!writable()) return false;
  const auto bytes=encode(static_cast<std::uint16_t>(entry.kind),
      ready_fields(entry.plan,entry.intent,entry.admission,
                   entry.reference_binding));
  if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
      sync_(descriptor_)!=0 || !capture_cut()) {
    fail(OutboxStatusV1::IoError); return false;
  }
  return true;
}
bool DurableRouteOutboxV1::append_unknown(std::uint64_t plan_id) {
  if (!writable()) return false;
  Fields f{}; f[22]=plan_id;
  const auto bytes=encode(2,f);
  if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
      sync_(descriptor_)!=0 || !capture_cut()) {
    fail(OutboxStatusV1::IoError); return false;
  }
  return true;
}
std::optional<RouteHandoffStateV1> DurableRouteOutboxV1::state(
    std::uint64_t plan_id) const noexcept {
  if (!healthy()) return std::nullopt;
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return std::nullopt;
  return found->second.state;
}
std::optional<CrossingHoldHandoffPayloadV1>
DurableRouteOutboxV1::crossing_payload(const Entry& entry) {
  if (entry.kind!=ReadyKind::Crossing || !entry.reference_binding ||
      !entry.expected_stream || !entry.crossing_oms_cut ||
      !entry.crossing_risk_cut || !entry.crossing_registry_cut ||
      !entry.crossing_manifest_cut || !entry.crossing_pair_cut ||
      !entry.crossing_internal_route_cut ||
      !entry.crossing_buy_source_cut || !entry.crossing_sell_source_cut)
    return std::nullopt;
  const auto& stream=*entry.expected_stream;
  return CrossingHoldHandoffPayloadV1{
      entry.plan.plan_id,entry.plan.tenant_id,entry.plan.reservation_id,
      static_cast<std::uint64_t>(CrossingRouteKindV1::Gro1),
      entry.plan.risk_token,
      entry.plan.order_id,entry.plan.order_revision,entry.plan.lots,
      static_cast<std::uint64_t>(entry.plan.side),
      std::bit_cast<std::uint64_t>(entry.plan.limit_price_ticks),
      entry.plan.expected_venue_session_id,entry.plan.account_id,
      entry.plan.venue_id,entry.plan.instrument_id,
      {stream.tenant_id,stream.producer_id,stream.partition_key,stream.epoch},
      {*entry.crossing_oms_cut,*entry.crossing_risk_cut,
       *entry.crossing_registry_cut,*entry.crossing_manifest_cut,
       *entry.crossing_pair_cut,*entry.crossing_internal_route_cut,
       *entry.crossing_buy_source_cut,*entry.crossing_sell_source_cut},
      *entry.reference_binding};
}
OutboxEnqueueStatusV1 DurableRouteOutboxV1::bind_expected_session(
    std::uint64_t plan_id,std::uint64_t venue_session_id,
    const execution::IngressStreamV1& source,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry) {
  if (runtime::HotPathIoScopeV1::active())
    return OutboxEnqueueStatusV1::HotPathForbidden;
  if (!writable()) return OutboxEnqueueStatusV1::IoError;
  const auto found=entries_.find(plan_id);
  if (!plan_id || !venue_session_id || !source.tenant_id ||
      !source.producer_id || !source.partition_key || !source.epoch ||
      found==entries_.end() || source.tenant_id!=found->second.intent.tenant_id ||
      found->second.state!=RouteHandoffStateV1::Ready)
    return OutboxEnqueueStatusV1::Unavailable;
  auto& plan=found->second.plan;
  if (plan.expected_venue_session_id)
    return plan.expected_venue_session_id==venue_session_id &&
           found->second.expected_stream &&
           found->second.expected_stream->tenant_id==source.tenant_id &&
           found->second.expected_stream->producer_id==source.producer_id &&
           found->second.expected_stream->partition_key==source.partition_key &&
           found->second.expected_stream->epoch==source.epoch
        ? OutboxEnqueueStatusV1::Replay : OutboxEnqueueStatusV1::Conflict;
  if (!manifest.matches(registry) || !registry.path_identity_matches() ||
      std::none_of(registry.sources().begin(),registry.sources().end(),
          [&](const auto& registered) {
            const auto& s=registered.stream;
            return s.tenant_id==source.tenant_id &&
                s.producer_id==source.producer_id &&
                s.partition_key==source.partition_key &&
                s.epoch==source.epoch;
          })) return OutboxEnqueueStatusV1::Unavailable;
  Fields f{}; f[22]=plan_id; f[23]=venue_session_id;
  f[24]=source.tenant_id; f[25]=source.producer_id;
  f[26]=source.partition_key; f[27]=source.epoch;
  const auto bytes=encode(5,f);
  if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
      sync_(descriptor_)!=0 || !capture_cut()) {
    fail(OutboxStatusV1::IoError); return OutboxEnqueueStatusV1::IoError;
  }
  plan.expected_venue_session_id=venue_session_id;
  found->second.expected_stream=source;
  return OutboxEnqueueStatusV1::Ready;
}
bool DurableRouteOutboxV1::verifies_report(std::uint64_t plan_id,
    const execution::TradeReportV1& report,
    const execution::IngressStreamV1& source) const noexcept {
  return report_matches(plan_id,report,source,false);
}
bool DurableRouteOutboxV1::verifies_crossing_report(
    std::uint64_t plan_id,const execution::TradeReportV1& report,
    const execution::IngressStreamV1& source,
    const oms::DurableReservationLedger& oms,
    const CrossingRouteOwnerV1& owner,
    const std::filesystem::path& risk_path,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,
    const std::filesystem::path& pair_path,
    const std::filesystem::path& internal_route_path)
    const noexcept {
  return report_matches(plan_id,report,source,true) &&
      verifies_crossing_route(plan_id,oms,owner,risk_path,registry,manifest,
          pair_path,internal_route_path);
}
bool DurableRouteOutboxV1::verifies_crossing_route(
    std::uint64_t plan_id,const oms::DurableReservationLedger& oms,
    const CrossingRouteOwnerV1& owner,
    const std::filesystem::path& risk_path,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,
    const std::filesystem::path& pair_path,
    const std::filesystem::path& internal_route_path) const noexcept {
  if (!healthy() || !cut_matches() || !oms.path_identity_matches() ||
      !registry.path_identity_matches()) return false;
  const auto found=entries_.find(plan_id);
  if (found==entries_.end() ||
      found->second.kind!=ReadyKind::Crossing ||
      found->second.state!=RouteHandoffStateV1::HandoffUnknown ||
      !found->second.expected_stream ||
      !found->second.plan.expected_venue_session_id ||
      !found->second.reference_binding ||
      !found->second.crossing_handoff ||
      !found->second.crossing_oms_cut ||
      !found->second.crossing_risk_cut ||
      !found->second.crossing_registry_cut ||
      !found->second.crossing_manifest_cut ||
      !found->second.crossing_pair_cut ||
      !found->second.crossing_internal_route_cut ||
      !found->second.crossing_buy_source_cut ||
      !found->second.crossing_sell_source_cut ||
      !matches_path_prefix(oms.path(),*found->second.crossing_oms_cut) ||
      !matches_path_prefix(risk_path,*found->second.crossing_risk_cut) ||
      !matches_path_prefix(registry.path(),
          *found->second.crossing_registry_cut) ||
      !matches_path_prefix(manifest.path(),
          *found->second.crossing_manifest_cut) ||
      !matches_path_prefix(pair_path,*found->second.crossing_pair_cut) ||
      !matches_path_prefix(internal_route_path,
          *found->second.crossing_internal_route_cut) ||
      !matches_registered_source_prefix(registry,
          *found->second.crossing_buy_source_cut) ||
      !matches_registered_source_prefix(registry,
          *found->second.crossing_sell_source_cut) ||
      !manifest.matches(registry))
    return false;
  const auto payload=crossing_payload(found->second);
  const auto retained=CrossingHoldHandoffV1::read(
      crossing_hold_handoff_path_v1(path_,plan_id),
      *found->second.crossing_handoff);
  if (!payload || !retained || *retained!=*payload) return false;
  const auto& plan=found->second.plan;
  const auto choice=oms.external_route_choice(plan.tenant_id,
      plan.reservation_id);
  if (!choice || choice->kind!=oms::ExternalRouteKindV1::Gro1 ||
      choice->plan_id!=plan_id ||
      !oms.crossing_route_progress_matches(plan.tenant_id,
          plan.reservation_id,plan.order_id,plan.order_revision,
          plan.account_id,plan.venue_id,plan.instrument_id,plan.side,
          plan.lots)) return false;
  const auto& binding=*found->second.reference_binding;
  if (binding[4]!=static_cast<std::uint64_t>(CrossingRouteKindV1::Gro1) ||
      binding[5]!=path_hash(owner.path()) ||
      binding[3]>std::numeric_limits<std::uint32_t>::max()) return false;
  const CrossingRouteWitnessV1 witness{plan.tenant_id,plan.reservation_id,
      plan_id,CrossingRouteKindV1::Gro1,binding[0],binding[1],binding[2],
      static_cast<std::uint32_t>(binding[3])};
  return owner.matches_prefix(witness);
}
bool DurableRouteOutboxV1::verifies_crossing_route(
    std::uint64_t plan_id,const oms::DurableReservationLedger& oms,
    const CrossingRouteOwnerV1& owner,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest,
    const std::filesystem::path& pair_path,
    const std::filesystem::path& internal_route_path) const noexcept {
  if (!verifies_crossing_route(plan_id,oms,owner,risk.path(),registry,
          manifest,pair_path,internal_route_path)) return false;
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return false;
  const auto& plan=found->second.plan;
  return risk.route_matches(plan.risk_token,plan.order_id,
      plan.order_revision,plan.reservation_id);
}
bool DurableRouteOutboxV1::report_matches(std::uint64_t plan_id,
    const execution::TradeReportV1& report,
    const execution::IngressStreamV1& source,bool crossing) const noexcept {
  if (!healthy() || !cut_matches() || !report.envelope.valid() ||
      !report.execution_id)
    return false;
  const auto found=entries_.find(plan_id);
  if (found==entries_.end() ||
      found->second.state!=RouteHandoffStateV1::HandoffUnknown ||
      !found->second.expected_stream ||
      (crossing ? found->second.kind!=ReadyKind::Crossing :
                  found->second.kind==ReadyKind::Crossing)) return false;
  const auto& p=found->second.plan;
  const auto& s=*found->second.expected_stream;
  const auto& e=report.envelope;
  return p.expected_venue_session_id &&
      source.tenant_id==s.tenant_id &&
      source.producer_id==s.producer_id &&
      source.partition_key==s.partition_key && source.epoch==s.epoch &&
      e.tenant_id==s.tenant_id && e.producer_id==s.producer_id &&
      e.partition_key==s.partition_key &&
      e.correlation_id==plan_id && e.causation_id==plan_id &&
      report.venue_session_id==p.expected_venue_session_id &&
      report.order_id==p.order_id &&
      report.order_revision==p.order_revision &&
      report.account_id==p.account_id && report.venue_id==p.venue_id &&
      report.instrument_id==p.instrument_id && report.side==p.side &&
      report.quantity_lots>0 && report.quantity_lots<=p.lots &&
      report.price_ticks>0 &&
      (p.side==contracts::Side::Buy
           ? report.price_ticks<=p.limit_price_ticks
           : report.price_ticks>=p.limit_price_ticks);
}
OutboxEnqueueStatusV1 DurableRouteOutboxV1::enqueue(
    std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
    const risk::AdmissionV1& admission,
    risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    std::uint64_t order_id,std::uint64_t order_revision,
    std::uint64_t reservation_id) {
  if (runtime::HotPathIoScopeV1::active())
    return OutboxEnqueueStatusV1::HotPathForbidden;
  if (!writable()) return OutboxEnqueueStatusV1::IoError;
  const RoutePlanV1 expected{plan_id,intent.intent_id,intent.tenant_id,
      intent.account_id,order_id,order_revision,reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      admission.token,intent.side,intent.limit_price_ticks};
  const auto existing=entries_.find(plan_id);
  if (existing!=entries_.end())
    return existing->second.kind==ReadyKind::Legacy &&
           ready_fields(existing->second.plan,existing->second.intent,
                        existing->second.admission)==
                   ready_fields(expected,intent,admission)
        ? OutboxEnqueueStatusV1::Replay : OutboxEnqueueStatusV1::Conflict;
  for (const auto& [other_id,other]:entries_) {
    (void)other_id;
    if (other.admission.token==admission.token)
      return OutboxEnqueueStatusV1::Conflict;
  }
  const auto planned=RoutePlannerV1::plan(plan_id,intent,admission,risk,oms,
      manifest,registry,sources,order_id,order_revision,reservation_id);
  if (!planned) return OutboxEnqueueStatusV1::Unavailable;
  Entry entry{*planned,intent,admission,RouteHandoffStateV1::Ready,{},
      ReadyKind::Legacy,{},{},{},{},{},{},{},{},{},{}};
  if (!append_ready(entry)) return OutboxEnqueueStatusV1::IoError;
  entries_.emplace(plan_id,std::move(entry));
  return OutboxEnqueueStatusV1::Ready;
}
OutboxEnqueueStatusV1 DurableRouteOutboxV1::enqueue_crossing(
    std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
    const risk::AdmissionV1& admission,
    risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    std::uint64_t order_id,std::uint64_t order_revision,
    std::uint64_t reservation_id,
    const CrossingRouteOwnerV1& owner,
    const CrossingRouteWitnessV1& witness) {
  if (runtime::HotPathIoScopeV1::active())
    return OutboxEnqueueStatusV1::HotPathForbidden;
  if (!writable()) return OutboxEnqueueStatusV1::IoError;
  if (witness.kind!=CrossingRouteKindV1::Gro1 ||
      witness.tenant!=intent.tenant_id ||
      witness.reservation!=reservation_id || witness.plan_id!=plan_id ||
      !owner.matches_prefix(witness))
    return OutboxEnqueueStatusV1::Unavailable;
  const auto binding=crossing_fields(owner,witness);
  const RoutePlanV1 expected{plan_id,intent.intent_id,intent.tenant_id,
      intent.account_id,order_id,order_revision,reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      admission.token,intent.side,intent.limit_price_ticks};
  if (const auto found=entries_.find(plan_id);found!=entries_.end())
    return found->second.kind==ReadyKind::Crossing &&
           ready_fields(found->second.plan,found->second.intent,
                        found->second.admission,
                        found->second.reference_binding)==
               ready_fields(expected,intent,admission,binding)
        ? OutboxEnqueueStatusV1::Replay : OutboxEnqueueStatusV1::Conflict;
  for (const auto& [other_id,other]:entries_) {
    (void)other_id;
    if (other.admission.token==admission.token)
      return OutboxEnqueueStatusV1::Conflict;
  }
  const auto planned=RoutePlannerV1::plan(plan_id,intent,admission,risk,oms,
      manifest,registry,sources,order_id,order_revision,reservation_id,
      oms::ExternalRouteKindV1::Gro1);
  if (!planned || !owner.matches_prefix(witness))
    return OutboxEnqueueStatusV1::Unavailable;
  Entry entry{*planned,intent,admission,RouteHandoffStateV1::Ready,binding,
      ReadyKind::Crossing,{},{},{},{},{},{},{},{},{},{}};
  if (!append_ready(entry)) return OutboxEnqueueStatusV1::IoError;
  entries_.emplace(plan_id,std::move(entry));
  return owner.matches_prefix(witness) ? OutboxEnqueueStatusV1::Ready :
                                         OutboxEnqueueStatusV1::Unavailable;
}
OutboxEnqueueStatusV1 DurableRouteOutboxV1::enqueue_bound(
    std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
    const risk::AdmissionV1& admission,
    risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    std::uint64_t order_id,std::uint64_t order_revision,
    std::uint64_t reservation_id,
    const market_reference::TrustedMarketReferenceCutV1& cut) {
  if (runtime::HotPathIoScopeV1::active())
    return OutboxEnqueueStatusV1::HotPathForbidden;
  if (!writable()) return OutboxEnqueueStatusV1::IoError;
  const auto binding=reference_fields(cut.evidence());
  const RoutePlanV1 expected{plan_id,intent.intent_id,intent.tenant_id,
      intent.account_id,order_id,order_revision,reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      admission.token,intent.side,intent.limit_price_ticks};
  const auto existing=entries_.find(plan_id);
  if (existing!=entries_.end())
    return existing->second.kind==ReadyKind::Reference &&
           ready_fields(existing->second.plan,existing->second.intent,
                        existing->second.admission,
                        existing->second.reference_binding)==
                   ready_fields(expected,intent,admission,binding)
        ? OutboxEnqueueStatusV1::Replay : OutboxEnqueueStatusV1::Conflict;
  if (!reference_scope_matches(intent,cut.evidence()) ||
      !market_reference::DurableMarketReferenceV1::verify_current(cut))
    return OutboxEnqueueStatusV1::Unavailable;
  for (const auto& [other_id,other]:entries_) {
    (void)other_id;
    if (other.admission.token==admission.token)
      return OutboxEnqueueStatusV1::Conflict;
  }
  const auto planned=RoutePlannerV1::plan(plan_id,intent,admission,risk,oms,
      manifest,registry,sources,order_id,order_revision,reservation_id);
  if (!planned ||
      !market_reference::DurableMarketReferenceV1::verify_current(cut))
    return OutboxEnqueueStatusV1::Unavailable;
  Entry entry{*planned,intent,admission,RouteHandoffStateV1::Ready,binding,
      ReadyKind::Reference,{},{},{},{},{},{},{},{},{},{}};
  if (!append_ready(entry)) return OutboxEnqueueStatusV1::IoError;
  entries_.emplace(plan_id,std::move(entry));
  return OutboxEnqueueStatusV1::Ready;
}
OutboxEnqueueStatusV1 DurableRouteOutboxV1::enqueue_decision_bound(
    std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
    const risk::AdmissionV1& admission,
    risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    std::uint64_t order_id,std::uint64_t order_revision,
    std::uint64_t reservation_id,
    const market_reference::TrustedMarketReferenceCutV1& cut,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const strategy_sim::DurableCandidateReceiptV1& receipt) {
  if (runtime::HotPathIoScopeV1::active())
    return OutboxEnqueueStatusV1::HotPathForbidden;
  if (!writable()) return OutboxEnqueueStatusV1::IoError;
  const auto binding=decision_fields(cut.evidence(),receipt);
  const RoutePlanV1 expected{plan_id,intent.intent_id,intent.tenant_id,
      intent.account_id,order_id,order_revision,reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      admission.token,intent.side,intent.limit_price_ticks};
  const auto existing=entries_.find(plan_id);
  if (existing!=entries_.end())
    return existing->second.kind==ReadyKind::Decision &&
           ready_fields(existing->second.plan,existing->second.intent,
                        existing->second.admission,
                        existing->second.reference_binding)==
                   ready_fields(expected,intent,admission,binding)
        ? OutboxEnqueueStatusV1::Replay : OutboxEnqueueStatusV1::Conflict;
  if (!receipt_matches_intent(receipt,intent,cut.evidence()) ||
      !decisions.verifies_candidate(receipt) ||
      !reference_scope_matches(intent,cut.evidence()) ||
      !market_reference::DurableMarketReferenceV1::verify_current(cut))
    return OutboxEnqueueStatusV1::Unavailable;
  for (const auto& [other_id,other]:entries_) {
    (void)other_id;
    if (other.admission.token==admission.token)
      return OutboxEnqueueStatusV1::Conflict;
  }
  const auto planned=RoutePlannerV1::plan(plan_id,intent,admission,risk,oms,
      manifest,registry,sources,order_id,order_revision,reservation_id);
  if (!planned || !decisions.verifies_candidate(receipt) ||
      !market_reference::DurableMarketReferenceV1::verify_current(cut))
    return OutboxEnqueueStatusV1::Unavailable;
  Entry entry{*planned,intent,admission,RouteHandoffStateV1::Ready,binding,
      ReadyKind::Decision,{},{},{},{},{},{},{},{},{},{}};
  if (!append_ready(entry)) return OutboxEnqueueStatusV1::IoError;
  entries_.emplace(plan_id,std::move(entry));
  return OutboxEnqueueStatusV1::Ready;
}
OutboxClaimV1 DurableRouteOutboxV1::claim(
    std::uint64_t plan_id,const risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources) {
  if (runtime::HotPathIoScopeV1::active())
    return {OutboxClaimStatusV1::HotPathForbidden,{}};
  if (!writable()) return {OutboxClaimStatusV1::IoError,{}};
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return {OutboxClaimStatusV1::Missing,{}};
  auto& entry=found->second;
  if (entry.state==RouteHandoffStateV1::HandoffUnknown)
    return {OutboxClaimStatusV1::Unknown,{}};
  if (entry.kind!=ReadyKind::Legacy)
    return {OutboxClaimStatusV1::Unavailable,{}};
  if (!RoutePlannerV1::verifies_bound(entry.plan,entry.intent,
      entry.admission,risk,oms,manifest,registry,sources))
    return {OutboxClaimStatusV1::Unavailable,{}};
  if (!append_unknown(plan_id)) return {OutboxClaimStatusV1::IoError,{}};
  entry.state=RouteHandoffStateV1::HandoffUnknown;
  return {OutboxClaimStatusV1::Claimed,entry.plan};
}
OutboxClaimV1 DurableRouteOutboxV1::claim_crossing(
    std::uint64_t plan_id,const risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const CrossingRouteOwnerV1& owner,
    const CrossingRouteWitnessV1& witness,
    const std::filesystem::path& pair_path,
    const std::filesystem::path& internal_route_path) {
  if (runtime::HotPathIoScopeV1::active())
    return {OutboxClaimStatusV1::HotPathForbidden,{}};
  if (!writable()) return {OutboxClaimStatusV1::IoError,{}};
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return {OutboxClaimStatusV1::Missing,{}};
  auto& entry=found->second;
  if (entry.state==RouteHandoffStateV1::HandoffUnknown)
    return {OutboxClaimStatusV1::Unknown,{}};
  if (entry.kind!=ReadyKind::Crossing || !entry.reference_binding ||
      witness.kind!=CrossingRouteKindV1::Gro1 ||
      witness.tenant!=entry.plan.tenant_id ||
      witness.reservation!=entry.plan.reservation_id ||
      witness.plan_id!=plan_id ||
      *entry.reference_binding!=crossing_fields(owner,witness) ||
      !owner.matches_prefix(witness) ||
      !RoutePlannerV1::verifies_bound(entry.plan,entry.intent,
          entry.admission,risk,oms,manifest,registry,sources,
          oms::ExternalRouteKindV1::Gro1))
    return {OutboxClaimStatusV1::Unavailable,{}};
  {
  execution_flow::DurablePairRecovery pair(pair_path,std::nullopt,
      execution_flow::PairOpenMode::InspectExistingReadOnly);
  execution_flow::DurableInternalPairRouteV1 internal_route(
      internal_route_path,
      execution_flow::InternalPairRouteOpenModeV1::RecoverExisting);
  if (!pair.healthy() || !internal_route.healthy())
    return {OutboxClaimStatusV1::Unavailable,{}};
  const auto& pair_binding=pair.binding();
  const auto& admitted=pair_binding.admitted;
  const bool original_order=
      (admitted.buy_order_id==entry.plan.order_id &&
       admitted.buy_revision==entry.plan.order_revision) ||
      (admitted.sell_order_id==entry.plan.order_id &&
       admitted.sell_revision==entry.plan.order_revision);
  if (!original_order ||
      admitted.proposal.tenant_id!=entry.plan.tenant_id ||
      !pair.route_binding() || !pair.scoped_binding() ||
      !pair.checkpointed() ||
      !internal_route.healthy() || sources.size()!=3)
    return {OutboxClaimStatusV1::Unavailable,{}};
  const auto find_source=[&](const runtime::EventIdentityV1& event,
                             std::uint64_t epoch)
      -> const execution::ExecutionIngressJournal* {
    for (const auto& source:sources) {
      if (!source) continue;
      const auto stream=source->stream();
      if (stream.tenant_id==event.tenant_id &&
          stream.producer_id==event.producer_id &&
          stream.partition_key==event.partition_key &&
          stream.epoch==epoch) return source.get();
    }
    return nullptr;
  };
  const auto& scoped=*pair.scoped_binding();
  const auto* buy_source=find_source(pair_binding.buy_event,scoped.buy_epoch);
  const auto* sell_source=find_source(pair_binding.sell_event,scoped.sell_epoch);
  if (!buy_source || !sell_source || buy_source==sell_source ||
      !pair.verifies_checkpoint(oms,*buy_source,*sell_source,registry,
          internal_route)) return {OutboxClaimStatusV1::Unavailable,{}};
  if (!entry.crossing_oms_cut) {
    const auto cut=capture_path_cut(oms.path());
    const auto risk_cut=capture_path_cut(risk.path());
    const auto registry_cut=capture_path_cut(registry.path());
    const auto manifest_cut=capture_path_cut(manifest.path());
    const auto pair_cut=capture_path_cut(pair.path());
    const auto internal_route_cut=capture_path_cut(internal_route.path());
    if (!cut || !risk_cut || !registry_cut || !manifest_cut ||
        !pair_cut || !internal_route_cut)
      return {OutboxClaimStatusV1::Unavailable,{}};
    Fields f{}; f[22]=plan_id;
    for (std::size_t i=0;i<cut->size();++i) f[23+i]=(*cut)[i];
    for (std::size_t i=0;i<risk_cut->size();++i) f[i]=(*risk_cut)[i];
    for (std::size_t i=0;i<registry_cut->size();++i)
      f[5+i]=(*registry_cut)[i];
    for (std::size_t i=0;i<manifest_cut->size();++i)
      f[10+i]=(*manifest_cut)[i];
    for (std::size_t i=0;i<pair_cut->size();++i) f[15+i]=(*pair_cut)[i];
    f[20]=(*internal_route_cut)[0]; f[21]=(*internal_route_cut)[1];
    f[28]=(*internal_route_cut)[2]; f[29]=(*internal_route_cut)[3];
    f[30]=(*internal_route_cut)[4];
    const auto bytes=encode(7,f);
    if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
        sync_(descriptor_)!=0 || !capture_cut()) {
      fail(OutboxStatusV1::IoError);
      return {OutboxClaimStatusV1::IoError,{}};
    }
    entry.crossing_oms_cut=*cut;
    entry.crossing_risk_cut=*risk_cut;
    entry.crossing_registry_cut=*registry_cut;
    entry.crossing_manifest_cut=*manifest_cut;
    entry.crossing_pair_cut=*pair_cut;
    entry.crossing_internal_route_cut=*internal_route_cut;
  }
  if (!entry.crossing_risk_cut || !entry.crossing_registry_cut ||
      !entry.crossing_manifest_cut || !entry.crossing_pair_cut ||
      !entry.crossing_internal_route_cut ||
      !matches_path_prefix(oms.path(),*entry.crossing_oms_cut) ||
      !matches_path_prefix(risk.path(),*entry.crossing_risk_cut) ||
      !matches_path_prefix(registry.path(),*entry.crossing_registry_cut) ||
      !matches_path_prefix(manifest.path(),*entry.crossing_manifest_cut))
    return {OutboxClaimStatusV1::Unavailable,{}};
  if (!matches_path_prefix(pair.path(),*entry.crossing_pair_cut) ||
      !matches_path_prefix(internal_route.path(),
          *entry.crossing_internal_route_cut))
    return {OutboxClaimStatusV1::Unavailable,{}};
  if (!entry.expected_stream ||
      !entry.expected_stream->tenant_id ||
      !entry.expected_stream->producer_id ||
      !entry.expected_stream->partition_key ||
      !entry.expected_stream->epoch)
    return {OutboxClaimStatusV1::Unavailable,{}};
  std::size_t external_count{};
  for (const auto& source:sources) {
    if (!source) continue;
    const auto stream=source->stream();
    if (stream.tenant_id==entry.expected_stream->tenant_id &&
        stream.producer_id==entry.expected_stream->producer_id &&
        stream.partition_key==entry.expected_stream->partition_key &&
        stream.epoch==entry.expected_stream->epoch &&
        source.get()!=buy_source && source.get()!=sell_source)
      ++external_count;
  }
  if (external_count!=1) return {OutboxClaimStatusV1::Unavailable,{}};
  if (!entry.crossing_buy_source_cut) {
    const auto buy_cut=capture_path_cut(buy_source->path());
    const auto sell_cut=capture_path_cut(sell_source->path());
    if (!buy_cut || !sell_cut || *buy_cut==*sell_cut)
      return {OutboxClaimStatusV1::Unavailable,{}};
    Fields f{}; f[22]=plan_id;
    for (std::size_t i=0;i<buy_cut->size();++i) f[i]=(*buy_cut)[i];
    for (std::size_t i=0;i<sell_cut->size();++i) f[5+i]=(*sell_cut)[i];
    f[23]=entry.expected_stream->tenant_id;
    f[24]=entry.expected_stream->producer_id;
    f[25]=entry.expected_stream->partition_key;
    f[26]=entry.expected_stream->epoch;
    const auto bytes=encode(8,f);
    if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
        sync_(descriptor_)!=0 || !capture_cut()) {
      fail(OutboxStatusV1::IoError);
      return {OutboxClaimStatusV1::IoError,{}};
    }
    entry.crossing_buy_source_cut=*buy_cut;
    entry.crossing_sell_source_cut=*sell_cut;
  }
  if (!entry.crossing_sell_source_cut ||
      !matches_registered_source_prefix(registry,
          *entry.crossing_buy_source_cut) ||
      !matches_registered_source_prefix(registry,
          *entry.crossing_sell_source_cut))
    return {OutboxClaimStatusV1::Unavailable,{}};
  }
  const auto payload=crossing_payload(entry);
  if (!payload || !entry.crossing_oms_cut || !entry.crossing_risk_cut ||
      capture_path_cut(oms.path())!=entry.crossing_oms_cut ||
      capture_path_cut(risk.path())!=entry.crossing_risk_cut)
    return {OutboxClaimStatusV1::Unavailable,{}};
  const auto handoff_path=crossing_hold_handoff_path_v1(path_,plan_id);
  if (!entry.crossing_handoff) {
    const auto witness=CrossingHoldHandoffV1::publish(handoff_path,*payload);
    if (!witness) return {OutboxClaimStatusV1::Unavailable,{}};
    Fields f{}; f[22]=plan_id;
    for (std::size_t i=0;i<witness->size();++i) f[23+i]=(*witness)[i];
    const auto bytes=encode(9,f);
    if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
        sync_(descriptor_)!=0 || !capture_cut()) {
      fail(OutboxStatusV1::IoError);
      return {OutboxClaimStatusV1::IoError,{}};
    }
    entry.crossing_handoff=*witness;
  }
  if (!CrossingHoldHandoffV1::read(handoff_path,*entry.crossing_handoff))
    return {OutboxClaimStatusV1::Unavailable,{}};
  if (!append_unknown(plan_id)) return {OutboxClaimStatusV1::IoError,{}};
  entry.state=RouteHandoffStateV1::HandoffUnknown;
  if (!owner.matches_prefix(witness) ||
      !entry.crossing_oms_cut || !entry.crossing_risk_cut ||
      !entry.crossing_registry_cut || !entry.crossing_manifest_cut ||
      !entry.crossing_pair_cut || !entry.crossing_internal_route_cut ||
      !entry.crossing_buy_source_cut || !entry.crossing_sell_source_cut ||
      !entry.crossing_handoff ||
      CrossingHoldHandoffV1::read(handoff_path,*entry.crossing_handoff)!=
          payload ||
      !matches_path_prefix(oms.path(),*entry.crossing_oms_cut) ||
      !matches_path_prefix(risk.path(),*entry.crossing_risk_cut) ||
      !matches_path_prefix(registry.path(),*entry.crossing_registry_cut) ||
      !matches_path_prefix(manifest.path(),*entry.crossing_manifest_cut) ||
      !matches_path_prefix(pair_path,*entry.crossing_pair_cut) ||
      !matches_path_prefix(internal_route_path,
          *entry.crossing_internal_route_cut) ||
      !matches_registered_source_prefix(registry,
          *entry.crossing_buy_source_cut) ||
      !matches_registered_source_prefix(registry,
          *entry.crossing_sell_source_cut) ||
      !RoutePlannerV1::verifies_bound(entry.plan,entry.intent,
          entry.admission,risk,oms,manifest,registry,sources,
          oms::ExternalRouteKindV1::Gro1))
    return {OutboxClaimStatusV1::Unavailable,{}};
  return {OutboxClaimStatusV1::Claimed,entry.plan};
}
OutboxClaimV1 DurableRouteOutboxV1::claim_bound(
    std::uint64_t plan_id,const risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const market_reference::TrustedMarketReferenceCutV1& cut) {
  if (runtime::HotPathIoScopeV1::active())
    return {OutboxClaimStatusV1::HotPathForbidden,{}};
  if (!writable()) return {OutboxClaimStatusV1::IoError,{}};
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return {OutboxClaimStatusV1::Missing,{}};
  auto& entry=found->second;
  if (entry.state==RouteHandoffStateV1::HandoffUnknown)
    return {OutboxClaimStatusV1::Unknown,{}};
  if (entry.kind!=ReadyKind::Reference || !entry.reference_binding ||
      *entry.reference_binding!=reference_fields(cut.evidence()) ||
      !reference_scope_matches(entry.intent,cut.evidence()) ||
      !market_reference::DurableMarketReferenceV1::verify_current(cut) ||
      !RoutePlannerV1::verifies_bound(entry.plan,entry.intent,
          entry.admission,risk,oms,manifest,registry,sources))
    return {OutboxClaimStatusV1::Unavailable,{}};
  if (!append_unknown(plan_id)) return {OutboxClaimStatusV1::IoError,{}};
  entry.state=RouteHandoffStateV1::HandoffUnknown;
  return {OutboxClaimStatusV1::Claimed,entry.plan};
}
OutboxClaimV1 DurableRouteOutboxV1::claim_decision_bound(
    std::uint64_t plan_id,const risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const market_reference::TrustedMarketReferenceCutV1& cut,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const strategy_sim::DurableCandidateReceiptV1& receipt) {
  if (runtime::HotPathIoScopeV1::active())
    return {OutboxClaimStatusV1::HotPathForbidden,{}};
  if (!writable()) return {OutboxClaimStatusV1::IoError,{}};
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return {OutboxClaimStatusV1::Missing,{}};
  auto& entry=found->second;
  if (entry.state==RouteHandoffStateV1::HandoffUnknown)
    return {OutboxClaimStatusV1::Unknown,{}};
  if (entry.kind!=ReadyKind::Decision || !entry.reference_binding ||
      *entry.reference_binding!=decision_fields(cut.evidence(),receipt) ||
      !receipt_matches_intent(receipt,entry.intent,cut.evidence()) ||
      !decisions.verifies_candidate(receipt) ||
      !reference_scope_matches(entry.intent,cut.evidence()) ||
      !market_reference::DurableMarketReferenceV1::verify_current(cut) ||
      !RoutePlannerV1::verifies_bound(entry.plan,entry.intent,
          entry.admission,risk,oms,manifest,registry,sources))
    return {OutboxClaimStatusV1::Unavailable,{}};
  if (!append_unknown(plan_id)) return {OutboxClaimStatusV1::IoError,{}};
  entry.state=RouteHandoffStateV1::HandoffUnknown;
  return {OutboxClaimStatusV1::Claimed,entry.plan};
}

} // namespace gtrader::ems
