#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::strategy_sim {

struct RecoveredQuoteWriterIdentityV1 {
  std::atomic<bool> active{true};
};

namespace {
using Fields=std::array<std::uint64_t,32>;
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kFrameSize=4+4+2+2+32*8+4+4;
#ifndef GTRADER_GQD_MAX_BYTES
#define GTRADER_GQD_MAX_BYTES (16*1024*1024)
#endif
constexpr std::size_t kMaxBytes=GTRADER_GQD_MAX_BYTES;
static_assert(kMaxBytes>=kFrameSize);
constexpr std::uint32_t kCommit=0x434f4d54;
constexpr std::uint16_t kHeader=1,kDecision=2,kRolloutHeader=3;

void put(Bytes& out,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& bytes,std::size_t at,int width) {
  std::uint64_t result{};
  for (int i=0;i<width;++i)
    result=(result<<8)|bytes[at+static_cast<std::size_t>(i)];
  return result;
}
std::uint32_t crc(const std::uint8_t* data,std::size_t size) {
  std::uint32_t result=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    result^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(result&1U);
      result=(result>>1U)^(0xedb88320U&mask);
    }
  }
  return ~result;
}
Bytes encode(std::uint16_t type,const Fields& fields) {
  Bytes bytes{'G','Q','D','1'};
  put(bytes,kFrameSize,4); put(bytes,1,2); put(bytes,type,2);
  for (const auto value:fields) put(bytes,value,8);
  put(bytes,crc(bytes.data(),bytes.size()),4);
  put(bytes,kCommit,4);
  return bytes;
}
bool decode(const Bytes& bytes,std::size_t offset,std::uint16_t& type,
            Fields& fields) {
  if (offset>bytes.size() || bytes.size()-offset<kFrameSize) return false;
  const auto begin=bytes.begin()+static_cast<std::ptrdiff_t>(offset);
  const Bytes frame(begin,begin+static_cast<std::ptrdiff_t>(kFrameSize));
  if (frame[0]!='G' || frame[1]!='Q' || frame[2]!='D' || frame[3]!='1' ||
      get(frame,4,4)!=kFrameSize || get(frame,8,2)!=1 ||
      get(frame,kFrameSize-4,4)!=kCommit ||
      get(frame,kFrameSize-8,4)!=crc(frame.data(),kFrameSize-8))
    return false;
  type=static_cast<std::uint16_t>(get(frame,10,2));
  if (type!=kHeader && type!=kDecision && type!=kRolloutHeader) return false;
  for (std::size_t i=0;i<fields.size();++i)
    fields[i]=get(frame,12+i*8,8);
  return true;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool same_revision(const struct stat& before,const struct stat& after) noexcept {
  if (before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_size!=after.st_size) return false;
#ifdef __APPLE__
  return before.st_mtimespec.tv_sec==after.st_mtimespec.tv_sec &&
         before.st_mtimespec.tv_nsec==after.st_mtimespec.tv_nsec &&
         before.st_ctimespec.tv_sec==after.st_ctimespec.tv_sec &&
         before.st_ctimespec.tv_nsec==after.st_ctimespec.tv_nsec;
#else
  return before.st_mtim.tv_sec==after.st_mtim.tv_sec &&
         before.st_mtim.tv_nsec==after.st_mtim.tv_nsec &&
         before.st_ctim.tv_sec==after.st_ctim.tv_sec &&
         before.st_ctim.tv_nsec==after.st_ctim.tv_nsec;
#endif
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
bool read_all(int fd,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto count=::pread(fd,bytes.data()+at,bytes.size()-at,
                             static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
struct ReadOnlyDescriptor {
  int fd;
  ~ReadOnlyDescriptor() { if (fd>=0) ::close(fd); }
};
bool matches_prefix_file(int fd,const std::filesystem::path& path,
                         std::uint64_t device,std::uint64_t inode,
                         std::size_t prefix_size) noexcept {
  struct stat info{};
  return same_file(fd,path) && ::fstat(fd,&info)==0 &&
      static_cast<std::uint64_t>(info.st_dev)==device &&
      static_cast<std::uint64_t>(info.st_ino)==inode &&
      info.st_size>=static_cast<off_t>(prefix_size);
}
std::uint64_t path_hash(const std::filesystem::path& path) {
  std::uint64_t hash=14695981039346656037ULL;
  for (const unsigned char byte:path.string()) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  return hash;
}
Fields header_fields(const StrategyIntentConfigV1& c,
                     const market_reference::MarketReferenceCutV1& cut,
                     std::uint64_t device,std::uint64_t inode) {
  Fields f{};
  f[0]=c.source.tenant; f[1]=c.source.feed;
  f[2]=c.source.partition; f[3]=c.source.epoch;
  f[4]=c.account; f[5]=c.book; f[6]=c.venue; f[7]=c.instrument;
  f[8]=static_cast<std::uint64_t>(c.side);
  f[9]=std::bit_cast<std::uint64_t>(c.threshold_ticks);
  f[10]=c.lots; f[11]=c.intent_id_base;
  f[12]=c.max_sequence; f[13]=c.max_age_ns;
  f[14]=cut.publication_sequence; f[15]=cut.device; f[16]=cut.inode;
  f[17]=cut.byte_length; f[18]=cut.prefix_crc;
  f[19]=path_hash(cut.path);
  f[20]=device; f[21]=inode;
  return f;
}
Fields record_fields(std::uint64_t index,
                     const DurableQuoteDecisionRecordV1& r) {
  Fields f{};
  const auto& q=r.quote;
  f[0]=index;
  f[1]=q.source.tenant; f[2]=q.source.feed;
  f[3]=q.source.partition; f[4]=q.source.epoch;
  f[5]=q.sequence; f[6]=q.venue; f[7]=q.instrument;
  f[8]=q.exchange_time_ns; f[9]=q.receive_time_ns;
  f[10]=q.trading_day.calendar_id;
  f[11]=q.trading_day.calendar_revision;
  f[12]=q.trading_day.yyyymmdd;
  f[13]=std::bit_cast<std::uint64_t>(q.bid_ticks);
  f[14]=std::bit_cast<std::uint64_t>(q.ask_ticks);
  f[15]=q.bid_lots; f[16]=q.ask_lots;
  f[17]=r.evaluation_time_ns;
  f[18]=static_cast<std::uint64_t>(r.decision.status);
  f[19]=static_cast<std::uint64_t>(r.decision.reason);
  if (r.decision.intent) {
    f[20]=1;
    const auto& x=*r.decision.intent;
    f[21]=x.intent_id; f[22]=x.tenant_id;
    f[23]=x.account_id; f[24]=x.book_id;
    f[25]=x.venue_id; f[26]=x.instrument_id;
    f[27]=static_cast<std::uint64_t>(x.side);
    f[28]=std::bit_cast<std::uint64_t>(x.limit_price_ticks);
    f[29]=x.open_quantity_lots; f[30]=x.risk_admission_token;
  }
  return f;
}
std::optional<DurableQuoteDecisionRecordV1> decode_record(const Fields& f) {
  if (!f[0] || f[12]>std::numeric_limits<std::uint32_t>::max() ||
      f[31] || f[20]>1 ||
      f[18]>static_cast<std::uint64_t>(QuoteDecisionStatusV1::Unavailable) ||
      f[19]>=static_cast<std::uint64_t>(QuoteDecisionReasonV1::JournalUnavailable))
    return std::nullopt;
  DurableQuoteDecisionRecordV1 r{};
  r.quote={{f[1],f[2],f[3],f[4]},f[5],f[6],f[7],f[8],f[9],
      {f[10],f[11],static_cast<std::uint32_t>(f[12])},
      std::bit_cast<std::int64_t>(f[13]),
      std::bit_cast<std::int64_t>(f[14]),f[15],f[16]};
  r.evaluation_time_ns=f[17];
  r.decision.status=static_cast<QuoteDecisionStatusV1>(f[18]);
  r.decision.reason=static_cast<QuoteDecisionReasonV1>(f[19]);
  if (f[20]) {
    if (f[27]!=1 && f[27]!=2) return std::nullopt;
    r.decision.intent=contracts::ExecutionIntentV1{
        f[21],f[22],f[23],f[24],f[25],f[26],
        static_cast<contracts::Side>(f[27]),
        std::bit_cast<std::int64_t>(f[28]),f[29],f[30]};
  } else {
    for (std::size_t i=21;i<=30;++i) if (f[i]) return std::nullopt;
  }
  return r;
}
std::optional<DurableQuoteDecisionRecordV1> replay_record(
    const Bytes& bytes,std::size_t offset,std::uint64_t record_index,
    QuoteIntentEvaluatorV1& evaluator) {
  std::uint16_t type{};
  Fields fields{};
  if (!decode(bytes,offset,type,fields) || type!=kDecision || fields[0]!=record_index)
    return std::nullopt;
  auto saved=decode_record(fields);
  if (!saved) return std::nullopt;
  const auto calculated=evaluator.evaluate(saved->quote,saved->evaluation_time_ns);
  const DurableQuoteDecisionRecordV1 replay{
      saved->quote,saved->evaluation_time_ns,calculated};
  if (record_fields(record_index,replay)!=fields ||
      calculated.status==QuoteDecisionStatusV1::ReplayCandidate ||
      calculated.status==QuoteDecisionStatusV1::ReplayNoSignal ||
      calculated.reason==QuoteDecisionReasonV1::Locked)
    return std::nullopt;
  return saved;
}
QuoteDecisionV1 journal_unavailable() {
  return {QuoteDecisionStatusV1::Unavailable,
          QuoteDecisionReasonV1::JournalUnavailable,{}};
}
QuoteDecisionV1 stale_reference() {
  return {QuoteDecisionStatusV1::Unavailable,
          QuoteDecisionReasonV1::StaleReference,{}};
}
bool same_intent(const contracts::ExecutionIntentV1& a,
                 const contracts::ExecutionIntentV1& b) {
  return a.intent_id==b.intent_id && a.tenant_id==b.tenant_id &&
      a.account_id==b.account_id && a.book_id==b.book_id &&
      a.venue_id==b.venue_id && a.instrument_id==b.instrument_id &&
      a.side==b.side && a.limit_price_ticks==b.limit_price_ticks &&
      a.open_quantity_lots==b.open_quantity_lots &&
      a.risk_admission_token==b.risk_admission_token;
}
bool same_reference(const contracts::MarketReferenceV1& a,
                    const contracts::MarketReferenceV1& b) {
  return a.currency.id==b.currency.id &&
      a.currency.revision==b.currency.revision &&
      a.currency.code==b.currency.code &&
      a.currency.minor_units==b.currency.minor_units &&
      a.calendar.id==b.calendar.id &&
      a.calendar.revision==b.calendar.revision &&
      a.calendar.zone_label==b.calendar.zone_label &&
      a.book.tenant_id==b.book.tenant_id &&
      a.book.account_id==b.book.account_id &&
      a.book.book_id==b.book.book_id &&
      a.book.revision==b.book.revision &&
      a.instrument.venue_id==b.instrument.venue_id &&
      a.instrument.instrument_id==b.instrument.instrument_id &&
      a.instrument.revision==b.instrument.revision &&
      a.instrument.quote_currency_id==b.instrument.quote_currency_id &&
      a.instrument.calendar_id==b.instrument.calendar_id &&
      a.instrument.price_tick.coefficient==
          b.instrument.price_tick.coefficient &&
      a.instrument.price_tick.scale==b.instrument.price_tick.scale &&
      a.instrument.lot_size.coefficient==
          b.instrument.lot_size.coefficient &&
      a.instrument.lot_size.scale==b.instrument.lot_size.scale &&
      a.instrument.contract_multiplier.coefficient==
          b.instrument.contract_multiplier.coefficient &&
      a.instrument.contract_multiplier.scale==
          b.instrument.contract_multiplier.scale;
}
bool same_reference_cut(const market_reference::MarketReferenceCutV1& a,
                        const market_reference::MarketReferenceCutV1& b) {
  return a.path==b.path && a.device==b.device && a.inode==b.inode &&
      a.byte_length==b.byte_length && a.prefix_crc==b.prefix_crc &&
      a.publication_sequence==b.publication_sequence &&
      same_reference(a.reference,b.reference);
}
} // namespace

bool TrustedDurableCandidateReceiptV1::matches_candidate(std::size_t index,
    const contracts::ExecutionIntentV1& intent) const noexcept {
  return proof_ && proof_->receipt.record_index &&
      proof_->receipt.record_index-1==index &&
      same_intent(proof_->receipt.intent,intent);
}

bool TrustedDurableCandidateReceiptV1::matches_source(
    const std::filesystem::path& path,const StrategyIntentConfigV1& config,
    const market_reference::MarketReferenceCutV1& reference) const noexcept {
  return proof_ && proof_->writer_pid==::getpid() &&
      proof_->receipt.path==path && proof_->config==config &&
      same_reference_cut(proof_->receipt.reference_cut,reference);
}

bool TrustedDurableCandidateReceiptV1::matches_rollout(
    const RolloutConfirmationCutV1* approved) const noexcept {
  if (!proof_) return false;
  const auto& recorded=proof_->approved_rollout;
  return approved ? recorded && *recorded==*approved : !recorded;
}

bool RecoveredQuoteHistoryProofV1::writer_active() const noexcept {
  return proof_ && proof_->writer_pid==::getpid() &&
      proof_->writer->active.load(std::memory_order_acquire);
}

bool RecoveredQuoteHistoryProofV1::matches_active_rollout(
    const RolloutConfirmationCutV1* approved) const noexcept {
  if (!writer_active() || proof_->rollout_required!=(approved!=nullptr))
    return false;
  const auto& active=proof_->active_rollout;
  return approved ? active && *active==*approved : !active;
}

bool TrustedDurableCandidateReceiptV1::matches_recovered_writer(
    const RecoveredQuoteHistoryProofV1& history) const noexcept {
  return proof_ && history.writer_active() && proof_->writer_pid==::getpid() &&
      proof_->recovery_writer==history.proof_->writer &&
      proof_->prefix.size()>history.prefix_size();
}

std::optional<RecoveredQuoteCandidateV1> RecoveredQuoteHistoryViewV1::candidate(
    std::size_t index) const {
  if (index>=record_count_) return std::nullopt;
  const auto it=std::lower_bound(candidates_.begin(),candidates_.end(),index+1,
      [](const auto& candidate,std::size_t record_index) {
        return candidate.record_index<record_index;
      });
  if (it==candidates_.end() || it->record_index!=index+1) return std::nullopt;
  return *it;
}

std::optional<RecoveredQuoteDecisionV1> RecoveredQuoteHistoryViewV1::decision(
    std::size_t index) const {
  if (index>=decisions_.size()) return std::nullopt;
  return decisions_[index];
}

std::uint64_t candidate_receipt_fingerprint(
    const DurableCandidateReceiptV1& receipt) {
  std::uint64_t hash=14695981039346656037ULL;
  const auto add_byte=[&](std::uint8_t byte) {
    hash^=byte;
    hash*=1099511628211ULL;
  };
  const auto add_u64=[&](std::uint64_t value) {
    for (int i=7;i>=0;--i)
      add_byte(static_cast<std::uint8_t>(value>>(i*8)));
  };
  const auto path=receipt.path.string();
  add_u64(path.size());
  for (const unsigned char byte:path) add_byte(byte);
  add_u64(receipt.device); add_u64(receipt.inode);
  add_u64(receipt.record_index); add_u64(receipt.frame_crc);
  const auto& x=receipt.intent;
  add_u64(x.intent_id); add_u64(x.tenant_id); add_u64(x.account_id);
  add_u64(x.book_id); add_u64(x.venue_id); add_u64(x.instrument_id);
  add_u64(static_cast<std::uint64_t>(x.side));
  add_u64(std::bit_cast<std::uint64_t>(x.limit_price_ticks));
  add_u64(x.open_quantity_lots); add_u64(x.risk_admission_token);
  return hash;
}

DurableQuoteDecisionV1::DurableQuoteDecisionV1(
    std::filesystem::path path,StrategyIntentConfigV1 config,
    std::filesystem::path reference_path,DecisionJournalOpenModeV1 mode,
    std::optional<market_reference::TrustedMarketReferenceCutV1> cut,
    std::function<int(int)> sync,
    std::function<bool(const std::filesystem::path&)> parent_sync,
    std::function<ssize_t(int,const void*,std::size_t)> write,bool require_rollout)
    :path_(std::move(path)),reference_path_(std::move(reference_path)),
     config_(std::move(config)),owner_pid_(::getpid()),
     uses_native_io_(!sync && !parent_sync && !write),
     rollout_required_(require_rollout),
     sync_(sync ? std::move(sync) : std::function<int(int)>(::fsync)),
     parent_sync_(parent_sync ? std::move(parent_sync) : sync_parent),
     write_(write ? std::move(write) :
            std::function<ssize_t(int,const void*,std::size_t)>(::write)) {
  if (mode==DecisionJournalOpenModeV1::CreateNew) {
    if (!cut || cut->evidence().path!=reference_path_ ||
        !market_reference::DurableMarketReferenceV1::verify_current(*cut))
      return;
    historical_cut_=cut->evidence();
    evaluator_=std::make_unique<QuoteIntentEvaluatorV1>(config_,
                                                         historical_cut_.reference);
    if (!evaluator_->healthy()) return;
    descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,
                       0600);
  } else {
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  }
  if (descriptor_<0) {
    status_=errno==ENOENT ? DecisionJournalStatusV1::Missing
                          : DecisionJournalStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=errno==EWOULDBLOCK ? DecisionJournalStatusV1::WriterBusy
                              : DecisionJournalStatusV1::IoError;
    return;
  }
  if (!path_identity_matches()) return;
  if (mode==DecisionJournalOpenModeV1::RecoverExisting) {
    recover();
    if (healthy() && cut) (void)attach_current_cut(*cut);
    return;
  }
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0) return;
  const auto frame=encode(rollout_required_ ? kRolloutHeader : kHeader,
      header_fields(config_,historical_cut_,
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino)));
  const auto count=write_(descriptor_,frame.data(),frame.size());
  if (count!=static_cast<ssize_t>(frame.size()) ||
      sync_(descriptor_)!=0 || !parent_sync_(path_) ||
      !path_identity_matches()) return;
  bytes_=frame;
  current_cut_=std::move(cut);
  status_=DecisionJournalStatusV1::Ready;
}
DurableQuoteDecisionV1::~DurableQuoteDecisionV1() {
  if (recovery_writer_)
    recovery_writer_->active.store(false,std::memory_order_release);
  if (descriptor_>=0) ::close(descriptor_);
}
void DurableQuoteDecisionV1::fail(DecisionJournalStatusV1 status) noexcept {
  if (recovery_writer_)
    recovery_writer_->active.store(false,std::memory_order_release);
  status_=status;
  current_cut_.reset();
}
bool DurableQuoteDecisionV1::path_identity_matches() const noexcept {
  return owner_pid_==::getpid() && same_file(descriptor_,path_);
}
bool DurableQuoteDecisionV1::healthy() const noexcept {
  return status_==DecisionJournalStatusV1::Ready && path_identity_matches();
}
bool DurableQuoteDecisionV1::bytes_match() const {
  struct stat before{},after{};
  if (!path_identity_matches() || ::fstat(descriptor_,&before)!=0 ||
      before.st_size!=static_cast<off_t>(bytes_.size())) return false;
  // Verify all bytes on every call, with scratch independent of the number
  // of decisions. Detect a concurrent rewrite of an already-read block.
  std::array<std::uint8_t,64*1024> block;
  for (std::size_t at=0;at<bytes_.size();) {
    const auto n=std::min(block.size(),bytes_.size()-at);
    if (!runtime::journal_read_exact_v1(descriptor_,at,block.data(),n) ||
        !std::equal(block.data(),block.data()+n,bytes_.data()+at)) return false;
    at+=n;
  }
  return ::fstat(descriptor_,&after)==0 && same_revision(before,after) &&
         path_identity_matches();
}
void DurableQuoteDecisionV1::recover() {
  struct stat info{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<static_cast<off_t>(kFrameSize) ||
      info.st_size>static_cast<off_t>(kMaxBytes) ||
      info.st_size%static_cast<off_t>(kFrameSize)!=0) {
    fail(DecisionJournalStatusV1::Corrupt); return;
  }
  Bytes before(static_cast<std::size_t>(info.st_size));
  if (!read_all(descriptor_,before) || sync_(descriptor_)!=0 ||
      !parent_sync_(path_) || !path_identity_matches()) {
    fail(DecisionJournalStatusV1::IoError); return;
  }
  struct stat after_info{};
  Bytes after(before.size());
  if (::fstat(descriptor_,&after_info)!=0 ||
      after_info.st_size!=info.st_size || !read_all(descriptor_,after) ||
      after!=before || !path_identity_matches()) {
    fail(DecisionJournalStatusV1::Corrupt); return;
  }
  std::uint16_t type{};
  Fields header{};
  if (!decode(before,0,type,header) ||
      (type!=kHeader && type!=kRolloutHeader) || !header[14]) {
    fail(DecisionJournalStatusV1::Corrupt); return;
  }
  const auto cut=market_reference::DurableMarketReferenceV1::recover_historical(
      reference_path_,header[14]);
  if (!cut || header!=header_fields(config_,*cut,
          static_cast<std::uint64_t>(info.st_dev),
          static_cast<std::uint64_t>(info.st_ino))) {
    fail(DecisionJournalStatusV1::Corrupt); return;
  }
  rollout_required_=type==kRolloutHeader;
  historical_cut_=*cut;
  evaluator_=std::make_unique<QuoteIntentEvaluatorV1>(config_,cut->reference);
  if (!evaluator_->healthy()) {
    fail(DecisionJournalStatusV1::Corrupt); return;
  }
  for (std::size_t at=kFrameSize;at<before.size();at+=kFrameSize) {
    const auto saved=replay_record(before,at,records_.size()+1,*evaluator_);
    if (!saved) { fail(DecisionJournalStatusV1::Corrupt); return; }
    records_.push_back(*saved);
  }
  bytes_=std::move(before);
  recovered_records_=records_.size();
  recovered_=true;
  status_=DecisionJournalStatusV1::Ready;
}
bool DurableQuoteDecisionV1::attach_current_cut(
    market_reference::TrustedMarketReferenceCutV1 cut) {
  if (!healthy() ||
      header_fields(config_,cut.evidence(),0,0)!=
          header_fields(config_,historical_cut_,0,0) ||
      !market_reference::DurableMarketReferenceV1::verify_current(cut))
    return false;
  current_cut_=std::move(cut);
  return true;
}
std::optional<std::vector<DurableQuoteDecisionRecordV1>>
DurableQuoteDecisionV1::verified_prefix() const {
  if (!healthy() || !bytes_match() ||
      !market_reference::DurableMarketReferenceV1::verify_historical(
          historical_cut_)) return std::nullopt;
  return records_;
}
std::optional<DurableQuoteDecisionRecordV1> DurableQuoteDecisionV1::record(
    std::size_t index) const {
  if (!healthy() || index>=records_.size() ||
      !bytes_match() ||
      !market_reference::DurableMarketReferenceV1::verify_historical(
          historical_cut_)) return std::nullopt;
  return records_[index];
}
std::optional<std::uint32_t> DurableQuoteDecisionV1::record_frame_crc(
    std::size_t index) const {
  if (!record(index) || index>=records_.size()) return {};
  return static_cast<std::uint32_t>(
      get(bytes_,(index+2)*kFrameSize-8,4));
}
std::optional<DurableCandidateReceiptV1>
DurableQuoteDecisionV1::candidate_receipt(std::size_t index) const {
  // Bracket reference lookup and receipt construction with identity checks.
  // Finish with a complete byte comparison, even on coarse-grained clocks.
  struct stat info{},after{};
  if (!healthy() || index>=records_.size() ||
      index>std::numeric_limits<std::uint64_t>::max()-1 ||
      ::fstat(descriptor_,&info)!=0) return std::nullopt;
  const auto& saved=records_[index].decision;
  if (saved.status!=QuoteDecisionStatusV1::Candidate || !saved.intent ||
      !market_reference::DurableMarketReferenceV1::verify_historical(historical_cut_))
    return std::nullopt;
  const auto crc_at=(index+2)*kFrameSize-8;
  DurableCandidateReceiptV1 receipt{
      path_,static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),index+1,
      static_cast<std::uint32_t>(get(bytes_,crc_at,4)),
      historical_cut_,*saved.intent};
  if (!bytes_match() || ::fstat(descriptor_,&after)!=0 || !same_revision(info,after) ||
      !path_identity_matches()) return std::nullopt;
  return receipt;
}
bool DurableQuoteDecisionV1::verifies_candidate(
    const DurableCandidateReceiptV1& receipt) const {
  if (!receipt.record_index) return false;
  const auto actual=candidate_receipt(
      static_cast<std::size_t>(receipt.record_index-1));
  if (!actual) return false;
  return actual->path==receipt.path &&
      actual->device==receipt.device && actual->inode==receipt.inode &&
      actual->record_index==receipt.record_index &&
      actual->frame_crc==receipt.frame_crc &&
      same_reference_cut(actual->reference_cut,receipt.reference_cut) &&
      same_intent(actual->intent,receipt.intent);
}
std::optional<TrustedDurableCandidateReceiptV1>
DurableQuoteDecisionV1::trusted_candidate_receipt(
    std::size_t index,std::size_t max_prefix_bytes) const {
  return mint_candidate_receipt(index,max_prefix_bytes,{});
}

std::optional<TrustedDurableQuoteRecordReceiptV1>
DurableQuoteDecisionV1::trusted_quote_record_receipt(
    std::size_t index,std::size_t max_prefix_bytes) const {
  const auto max_frames=max_prefix_bytes/kFrameSize;
  if (!uses_native_io_ || !healthy() || index<recovered_records_ ||
      max_frames<2 || index>max_frames-2 || index>=records_.size() ||
      !bytes_match() || !market_reference::DurableMarketReferenceV1::
          verify_historical(historical_cut_))
    return std::nullopt;
  const auto& decision=records_[index].decision;
  if (decision.status!=QuoteDecisionStatusV1::Candidate &&
      decision.status!=QuoteDecisionStatusV1::NoSignal)
    return std::nullopt;
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || !path_identity_matches())
    return std::nullopt;
  const auto prefix_size=(index+2)*kFrameSize;
  const auto device=static_cast<std::uint64_t>(info.st_dev);
  const auto inode=static_cast<std::uint64_t>(info.st_ino);
  if (!recovery_writer_)
    recovery_writer_=std::make_shared<RecoveredQuoteWriterIdentityV1>();
  using Proof=TrustedDurableQuoteRecordReceiptV1::Proof;
  return TrustedDurableQuoteRecordReceiptV1(std::make_shared<const Proof>(Proof{
      path_,config_,historical_cut_,device,inode,index+1,
      static_cast<std::uint32_t>(get(bytes_,prefix_size-8,4)),
      Bytes(bytes_.begin(),bytes_.begin()+static_cast<std::ptrdiff_t>(prefix_size)),
      owner_pid_,recovery_writer_}));
}

std::optional<VerifiedDurableQuoteRecordV1>
DurableQuoteDecisionV1::read_quote_record_prefix(
    const std::filesystem::path& path,const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    const TrustedDurableQuoteRecordReceiptV1& trusted) {
  if (!trusted.proof_ || trusted.proof_->writer_pid!=::getpid() ||
      !trusted.proof_->writer->active.load(std::memory_order_acquire))
    return std::nullopt;
  const auto& proof=*trusted.proof_;
  const auto prefix_size=proof.prefix.size();
  if (proof.path!=path || proof.config!=config ||
      proof.reference.path!=reference_path || !proof.record_index ||
      prefix_size!=(proof.record_index+1)*kFrameSize || prefix_size>kMaxBytes)
    return std::nullopt;
  const ReadOnlyDescriptor descriptor{
      ::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK)};
  if (!matches_prefix_file(descriptor.fd,path,proof.device,proof.inode,prefix_size))
    return std::nullopt;
  Bytes observed(prefix_size);
  std::uint16_t type{};
  Fields header{};
  if (!read_all(descriptor.fd,observed) || observed!=proof.prefix ||
      !decode(observed,0,type,header) ||
      (type!=kHeader && type!=kRolloutHeader) ||
      header!=header_fields(config,proof.reference,proof.device,proof.inode))
    return std::nullopt;
  QuoteIntentEvaluatorV1 evaluator(config,proof.reference.reference);
  if (!evaluator.healthy()) return std::nullopt;
  std::optional<DurableQuoteDecisionRecordV1> selected;
  for (std::size_t at=kFrameSize;at<prefix_size;at+=kFrameSize) {
    selected=replay_record(observed,at,at/kFrameSize,evaluator);
    if (!selected) return std::nullopt;
  }
  if (!selected || (selected->decision.status!=QuoteDecisionStatusV1::Candidate &&
                    selected->decision.status!=QuoteDecisionStatusV1::NoSignal) ||
      get(observed,prefix_size-8,4)!=proof.frame_crc ||
      !market_reference::DurableMarketReferenceV1::verify_historical(
          proof.reference) ||
      !read_all(descriptor.fd,observed) || observed!=proof.prefix ||
      !matches_prefix_file(descriptor.fd,path,proof.device,proof.inode,prefix_size) ||
      !proof.writer->active.load(std::memory_order_acquire))
    return std::nullopt;
  return VerifiedDurableQuoteRecordV1{
      proof.device,proof.inode,proof.record_index,proof.frame_crc,
      *selected,proof.reference};
}

std::optional<TrustedDurableCandidateReceiptV1>
DurableQuoteDecisionV1::mint_candidate_receipt(
    std::size_t index,std::size_t max_prefix_bytes,
    const std::shared_ptr<const RolloutConfirmationCutV1>& approved_rollout) const {
  const auto max_frames=max_prefix_bytes/kFrameSize;
  if (!uses_native_io_ || rollout_required_!=static_cast<bool>(approved_rollout) ||
      index<recovered_records_ || max_frames<2 || index>max_frames-2)
    return std::nullopt;
  auto receipt=candidate_receipt(index);
  if (!receipt) return std::nullopt;
  const auto cut=bytes_.begin()+static_cast<std::ptrdiff_t>((index+2)*kFrameSize);
  using Proof=TrustedDurableCandidateReceiptV1::Proof;
  return TrustedDurableCandidateReceiptV1(std::make_shared<const Proof>(
      Proof{std::move(*receipt),config_,Bytes(bytes_.begin(),cut),owner_pid_,
            approved_rollout,recovery_writer_}));
}

std::optional<DurableCandidateReceiptV1>
DurableQuoteDecisionV1::read_candidate_prefix(const std::filesystem::path& path,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    const TrustedDurableCandidateReceiptV1& trusted) {
  if (!trusted.proof_ || trusted.proof_->writer_pid!=::getpid()) return std::nullopt;
  const auto& proof=*trusted.proof_;
  const auto& receipt=proof.receipt;
  if (receipt.path!=path || proof.config!=config ||
      receipt.reference_cut.path!=reference_path || !receipt.record_index ||
      receipt.record_index>=kMaxBytes/kFrameSize ||
      proof.prefix.size()!=(receipt.record_index+1)*kFrameSize)
    return std::nullopt;
  const ReadOnlyDescriptor descriptor{
      ::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK)};
  if (!matches_prefix_file(descriptor.fd,path,receipt.device,receipt.inode,
                           proof.prefix.size()))
    return std::nullopt;
  Bytes observed(proof.prefix.size());
  if (!read_all(descriptor.fd,observed) || observed!=proof.prefix)
    return std::nullopt;

  std::uint16_t type{};
  Fields header{},fields{};
  const auto record_at=observed.size()-kFrameSize;
  const auto expected_header=proof.approved_rollout ? kRolloutHeader : kHeader;
  if (!decode(observed,0,type,header) || type!=expected_header ||
      header!=header_fields(config,receipt.reference_cut,receipt.device,
                            receipt.inode) ||
      !decode(observed,record_at,type,fields) || type!=kDecision ||
      fields[0]!=receipt.record_index ||
      get(observed,observed.size()-8,4)!=receipt.frame_crc)
    return std::nullopt;
  const auto record=decode_record(fields);
  if (!record || record->decision.status!=QuoteDecisionStatusV1::Candidate ||
      !record->decision.intent ||
      !same_intent(*record->decision.intent,receipt.intent) ||
      !market_reference::DurableMarketReferenceV1::verify_historical(
          receipt.reference_cut) ||
      !read_all(descriptor.fd,observed) || observed!=proof.prefix ||
      !matches_prefix_file(descriptor.fd,path,receipt.device,receipt.inode,
                           proof.prefix.size()))
    return std::nullopt;
  return receipt;
}

std::optional<RecoveredQuoteHistoryProofV1>
DurableQuoteDecisionV1::recovered_history_proof(
    std::size_t max_prefix_bytes) const {
  return mint_recovered_history_proof(max_prefix_bytes,{});
}

std::optional<RecoveredQuoteHistoryProofV1>
DurableQuoteDecisionV1::mint_recovered_history_proof(
    std::size_t max_prefix_bytes,
    const std::shared_ptr<const RolloutConfirmationCutV1>& active_rollout) const {
  const auto prefix_size=(recovered_records_+1)*kFrameSize;
  if (!recovered_ || !uses_native_io_ || prefix_size>max_prefix_bytes ||
      !healthy())
    return std::nullopt;
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0) return std::nullopt;
  const auto device=static_cast<std::uint64_t>(info.st_dev);
  const auto inode=static_cast<std::uint64_t>(info.st_ino);
  if (!matches_prefix_file(descriptor_,path_,device,inode,prefix_size))
    return std::nullopt;
  Bytes prefix(prefix_size);
  if (!read_all(descriptor_,prefix) ||
      !std::equal(prefix.begin(),prefix.end(),bytes_.begin()) ||
      !matches_prefix_file(descriptor_,path_,device,inode,prefix_size))
    return std::nullopt;
  if (!recovery_writer_)
    recovery_writer_=std::make_shared<RecoveredQuoteWriterIdentityV1>();
  using Proof=RecoveredQuoteHistoryProofV1::Proof;
  return RecoveredQuoteHistoryProofV1(std::make_shared<const Proof>(
      Proof{{path_,device,inode,historical_cut_},config_,std::move(prefix),
            owner_pid_,recovery_writer_,rollout_required_,active_rollout}));
}

std::optional<RecoveredQuoteHistoryViewV1>
DurableQuoteDecisionV1::read_recovered_history_prefix(
    const std::filesystem::path& path,const StrategyIntentConfigV1& config,
    const market_reference::MarketReferenceCutV1& reference,
    const RecoveredQuoteHistoryProofV1& trusted) {
  if (!trusted.proof_ || trusted.proof_->writer_pid!=::getpid()) return std::nullopt;
  const auto& proof=*trusted.proof_;
  const auto& source=proof.source;
  const auto prefix_size=proof.prefix.size();
  if (source.path!=path || proof.config!=config ||
      !same_reference_cut(source.reference_cut,reference) ||
      prefix_size<kFrameSize || prefix_size>kMaxBytes || prefix_size%kFrameSize)
    return std::nullopt;

  const ReadOnlyDescriptor descriptor{
      ::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK)};
  if (!matches_prefix_file(descriptor.fd,path,source.device,source.inode,prefix_size))
    return std::nullopt;
  Bytes observed(prefix_size);
  std::uint16_t type{};
  Fields header{};
  const auto expected_header=proof.rollout_required ? kRolloutHeader : kHeader;
  if (!read_all(descriptor.fd,observed) || observed!=proof.prefix ||
      !decode(observed,0,type,header) || type!=expected_header ||
      header!=header_fields(config,reference,source.device,source.inode))
    return std::nullopt;
  QuoteIntentEvaluatorV1 evaluator(config,reference.reference);
  if (!evaluator.healthy()) return std::nullopt;
  std::vector<RecoveredQuoteCandidateV1> candidates;
  std::vector<RecoveredQuoteDecisionV1> decisions;
  decisions.reserve(prefix_size/kFrameSize-1);
  DurableCandidateReceiptV1 receipt{
      path,source.device,source.inode,0,0,reference,{}};
  for (std::size_t at=kFrameSize;at<prefix_size;at+=kFrameSize) {
    const auto index=at/kFrameSize;
    const auto record=replay_record(observed,at,index,evaluator);
    if (!record) return std::nullopt;
    const auto frame_crc=static_cast<std::uint32_t>(
        get(observed,at+kFrameSize-8,4));
    decisions.push_back({index,frame_crc,*record});
    if (record->decision.status!=QuoteDecisionStatusV1::Candidate) continue;
    if (!record->decision.intent) return std::nullopt;
    receipt.record_index=index;
    receipt.frame_crc=frame_crc;
    receipt.intent=*record->decision.intent;
    candidates.push_back({receipt.record_index,receipt.frame_crc,
                          candidate_receipt_fingerprint(receipt),receipt.intent});
  }
  if (!market_reference::DurableMarketReferenceV1::verify_historical(reference) ||
      !read_all(descriptor.fd,observed) || observed!=proof.prefix ||
      !matches_prefix_file(descriptor.fd,path,source.device,source.inode,prefix_size))
    return std::nullopt;
  return RecoveredQuoteHistoryViewV1(
      source,prefix_size/kFrameSize-1,std::move(candidates),
      std::move(decisions));
}

QuoteDecisionV1 DurableQuoteDecisionV1::evaluate(
    const NormalizedTopOfBookV1& quote,std::uint64_t evaluation_time_ns) {
  if (!healthy() || !evaluator_) return journal_unavailable();
  if (!bytes_match() ||
      !market_reference::DurableMarketReferenceV1::verify_historical(
          historical_cut_)) {
    fail(DecisionJournalStatusV1::Corrupt); return journal_unavailable();
  }
  if (!records_.empty() &&
      records_.back().decision.status==QuoteDecisionStatusV1::Unavailable)
    return {QuoteDecisionStatusV1::Unavailable,QuoteDecisionReasonV1::Locked,{}};
  for (const auto& saved:records_) {
    if (saved.quote.sequence!=quote.sequence ||
        (saved.decision.status!=QuoteDecisionStatusV1::Candidate &&
         saved.decision.status!=QuoteDecisionStatusV1::NoSignal)) continue;
    if (saved.quote==quote) {
      auto result=saved.decision;
      result.status=result.intent ? QuoteDecisionStatusV1::ReplayCandidate
                                  : QuoteDecisionStatusV1::ReplayNoSignal;
      return result;
    }
    break;
  }
  if (!current_cut_ ||
      !market_reference::DurableMarketReferenceV1::verify_current(*current_cut_))
    return stale_reference();
  if (bytes_.size()>kMaxBytes-kFrameSize) {
    fail(DecisionJournalStatusV1::Capacity); return journal_unavailable();
  }
  const auto decision=evaluator_->evaluate(quote,evaluation_time_ns);
  if (decision.status==QuoteDecisionStatusV1::ReplayCandidate ||
      decision.status==QuoteDecisionStatusV1::ReplayNoSignal)
    return decision;
  const DurableQuoteDecisionRecordV1 record{quote,evaluation_time_ns,decision};
  const auto frame=encode(kDecision,record_fields(records_.size()+1,record));
  if (::lseek(descriptor_,0,SEEK_END)<0 ||
      write_(descriptor_,frame.data(),frame.size())!=
          static_cast<ssize_t>(frame.size()) ||
      sync_(descriptor_)!=0 || !parent_sync_(path_) ||
      !path_identity_matches()) {
    fail(DecisionJournalStatusV1::IoError); return journal_unavailable();
  }
  bytes_.insert(bytes_.end(),frame.begin(),frame.end());
  records_.push_back(record);
  return decision;
}

} // namespace gtrader::strategy_sim
