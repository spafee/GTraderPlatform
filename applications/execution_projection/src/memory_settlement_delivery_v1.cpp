#include <gtrader/execution_projection/memory_settlement_delivery_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <algorithm>
#include <array>
#include <stdexcept>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::execution_projection {
using Delivery=MemorySettlementDeliveryV1;

// Ordered logical words, never raw object memory. Device/inode and the
// process-local receiver handle are provenance, not economic identities.
namespace {
// Both passes visit exactly the same logical fields, including optional
// corrections. Count without allocating a growing payload on the first pass.
template<class Put>
void encode_receipt(const MemoryBusinessGroupV1::Replay::JointHandoff& h,
                    const MemoryBusinessGroupV1::Replay::Projection* projection,Put put) {
  const auto& s=h.origin.cut.scope;
  const auto& m=h.origin.manifest;
  put(projection ? 2 : 1,h.consumer,s.tenant,s.partition,s.generation,s.revision,h.origin.cut.attempted,
      m.domain,m.schema,m.code,m.configuration,m.initial,m.references,m.seed,m.experiment,
      h.origin.file.length,h.origin.file.crc32,h.projection_version,h.generation,
      h.trading_day,h.external_facts,h.accounts.size());
  for (const auto& a:h.accounts) {
    const auto& f=a.terms;
    const auto& c=f.currency;
    put(f.account,c.id,c.revision,c.minor_units,c.code.size());
    for (unsigned char ch:c.code) put(ch);
    const auto& b=a.cash;
    put(f.opening_balance,f.margin_per_lot,f.fee_per_lot,a.available_lots,b.archive_ordinal,
        b.filled_lots,b.working_lots,b.balance,b.available,b.used_margin,b.frozen_margin,
        b.commission,b.frozen_commission);
  }
  put(h.positions.size());
  for (const auto& p:h.positions) put(p.account,p.venue,p.instrument,p.lots);
  put(h.orders.size());
  for (const auto& o:h.orders) {
    const auto& b=o.balance;
    put(o.account,o.venue,o.instrument,o.order,o.reservation,o.intent,b.internal,b.external,
        b.reserved,b.notional_ticks,b.cancel_id,b.position,b.sent,b.accepted,b.cancelled,
        b.rejected,b.revoked,b.withdrawn);
  }
  put(h.receivers.size());
  for (const auto& r:h.receivers) {
    const auto& f=r.scope;
    put(f.tenant_id,f.account_id,f.venue_id,f.instrument_id,f.venue_session_id,
        f.producer_id,f.partition_key,f.epoch,f.trading_day,f.book_id,f.feed_id,
        f.feed_partition,f.feed_epoch,r.term,r.last_quote,r.quote_barrier,r.receiver_ns,
        r.orders,r.facts,r.position,r.reserved,r.isolated);
  }
  put(h.lines.size());
  for (const auto& line:h.lines) {
    const auto& t=line.original;
    const auto& e=t.envelope;
    put(e.event_id,e.tenant_id,e.partition_key,e.producer_id,e.producer_sequence,
        e.correlation_id,e.causation_id,e.schema_version,t.execution_id,t.order_id,
        t.order_revision,t.account_id,t.venue_session_id,t.venue_id,t.instrument_id,t.side,
        t.quantity_lots,t.price_ticks,line.source_epoch,line.effective_lots,
        line.effective_price_ticks.has_value(),line.effective_price_ticks.value_or(0),
        line.correction.has_value());
    if (line.correction) {
      const auto& c=*line.correction;
      const auto& a=c.source_key;
      const auto& b=c.target_source_key;
      put(c.source_event_id,c.tenant_id,c.venue_id,c.producer_id,c.source_epoch,
          c.producer_sequence,c.correction_id,c.target_source_event_id,c.target.tenant_id,
          c.target.venue_id,c.target.venue_session_id,c.target.execution_id,
          c.predecessor_revision,c.revision,c.kind,a.tenant_id,a.producer_id,a.partition_key,
          a.epoch,a.event_id,b.tenant_id,b.producer_id,b.partition_key,b.epoch,b.event_id,
          c.replacement.has_value());
      if (c.replacement) {
        const auto& r=*c.replacement;
        put(r.account_id,r.instrument_id,r.side,r.order_id,r.order_revision,r.quantity_lots,r.price_ticks);
      }
    }
  }
  if (projection) {
    put(projection->ingress.size());
    for (const auto& source:projection->ingress) {
      put(source.facts().size());
      for (const auto& fact:source.facts())
        for (auto word:memory_route_words_v1(fact)) put(word);
    }
    put(projection->amounts.size());
    for (const auto& a:projection->amounts)
      put(a.order,a.account,a.currency,a.notional_minor,a.commission_minor,a.used_margin_minor,
          a.frozen_margin_minor,a.frozen_commission_minor);
  }
}

}

Delivery::MemorySettlementDeliveryV1(const Replay::JointHandoff& h,Word max_bytes,
                                                          const Replay::Projection* projection)
    : origin_(h.origin),max_bytes_(max_bytes),candidate_(std::make_shared<Receipt>()),version_(h.projection_version) {
  inspection_only_=std::ranges::any_of(h.receivers,&FencedCounterV1::Cut::inspection_only);
  candidate_->key={h.consumer,h.origin.cut.scope,h.origin.cut.attempted};
  auto& body=candidate_->committed;
  const auto limit=std::min<Word>(max_bytes/sizeof(Word),body.max_size());
  Word words=0;
  encode_receipt(h,projection,[&](auto... fields) {
    if (sizeof...(fields)>limit-words) throw std::length_error("settlement payload budget");
    words+=sizeof...(fields);
  });
  body.reserve(words);
  encode_receipt(h,projection,[&](auto... fields) {
    (body.push_back(static_cast<Word>(fields)),...);
  });
  funding_.reserve(h.accounts.size());
  for (const auto& a:h.accounts) funding_.push_back(a.terms);
}

std::unique_ptr<Delivery> Delivery::prepare(const Replay& replay,Word consumer,Word version,
    const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers,Word max_bytes,Latest latest) {
  auto item=prepare_ordered(replay,consumer,version,local,proof,receivers,max_bytes,
                         Replay::HandoffOrder::Identity);
  if (item) item->latest_=std::move(latest);
  return item;
}

std::unique_ptr<Delivery> Delivery::prepare_legacy_lookup(const Replay& replay,Word consumer,Word version,
    const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers,Word max_bytes) {
  return prepare_ordered(replay,consumer,version,local,proof,receivers,max_bytes,
                         Replay::HandoffOrder::Evidence);
}

std::unique_ptr<Delivery> Delivery::prepare_ordered(const Replay& replay,Word consumer,Word version,
    const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers,Word max_bytes,Replay::HandoffOrder order) try {
  if (!max_bytes) return {};
  auto h=replay.ordered_handoff(consumer,version,local,proof,receivers,order);
  if (!h) return {};
  auto delivery=std::unique_ptr<Delivery>(new Delivery(*h,max_bytes));
  if (delivery->inspection_only_ && order!=Replay::HandoffOrder::Evidence) return {};
  delivery->prefix_=replay.verified_prefix();
  if (order==Replay::HandoffOrder::Evidence) delivery->status_=Status::Unknown;
  return delivery;
} catch (const std::bad_alloc&) { return {}; }
  catch (const std::length_error&) { return {}; }

namespace {
bool at_tip(const Delivery::Latest& latest,const runtime::ReplaySealV1& origin) noexcept try {
  const auto tip=latest();
  return tip && !tip->cut.first_loss && tip->manifest==origin.manifest &&
      tip->cut.scope==origin.cut.scope && tip->cut.attempted==origin.cut.attempted &&
      tip->file.length==tip->file.file_size && tip->file.length==origin.file.length &&
      tip->file.crc32==origin.file.crc32;
} catch (...) { return false; }
}

bool Delivery::current() const noexcept {
  return latest_ && at_tip(latest_,origin_);
}

std::unique_ptr<Delivery> Delivery::prepare_current(const Replay& replay,Word consumer,
    const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers,Latest latest,const Replay::BudgetPool& pool,
    Word max_bytes,const Delivery* previous) {
  if (!latest) return {};
  return projected(replay,consumer,local,proof,receivers,std::move(latest),pool,max_bytes,previous);
}

std::unique_ptr<Delivery> Delivery::prepare_lookup(const Replay& replay,Word consumer,
    const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers,const Replay::BudgetPool& pool,Word max_bytes) {
  return projected(replay,consumer,local,proof,receivers,{},pool,max_bytes,nullptr);
}

std::unique_ptr<Delivery> Delivery::projected(const Replay& replay,Word consumer,
    const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers,Latest latest,const Replay::BudgetPool& pool,
    Word max_bytes,const Delivery* previous) try {
  if (runtime::HotPathIoScopeV1::active() || !max_bytes ||
      (latest && !at_tip(latest,proof.origin))) return {};
  if (previous && (previous->key().consumer!=consumer ||
      !previous->continues(replay,proof))) return {};
  // Reserve the encoding plus scratch and retained projections before building
  // indices. Each row can carry two fills. The caller budgets receiver storage
  // and the replay owner separately. This is admission accounting, not RSS.
  constexpr Word row_charge=2048;
  if (proof.origin.cut.attempted>(UINT64_MAX-max_bytes)/row_charge) return {};
  Word charge=max_bytes+proof.origin.cut.attempted*row_charge;
  const auto scratch=replay.projection_scratch();
  if (scratch>UINT64_MAX-charge) return {};
  charge+=scratch;
  if (previous && !previous->reservation_) {
    if (previous->payload_bytes()>UINT64_MAX-charge) return {};
    charge+=previous->payload_bytes();
  }
  auto lease=pool.reserve(charge);
  if (!lease) return {};
  auto projection=replay.project(consumer,local,proof,receivers);
  if (!projection) return {};
  auto item=std::unique_ptr<Delivery>(new Delivery(*projection->cut,max_bytes,projection.get()));
  if (latest && item->inspection_only_) return {};
  item->reservation_=std::move(lease);
  item->projection_=std::move(projection);
  item->latest_=std::move(latest);
  item->prefix_=replay.verified_prefix();
  if (previous) {
    item->prior_=previous->candidate_;
    item->prior_reservation_=previous->reservation_;
  }
  if (!item->latest_) item->status_=Status::Unknown;
  else if (!item->current()) return {};
  return item;
} catch (const std::bad_alloc&) { return {}; }
  catch (const std::length_error&) { return {}; }

bool Delivery::continues(const Replay& replay,const Replay::Reconciliation& proof) const {
  if (runtime::HotPathIoScopeV1::active() || inspection_only_ ||
      status_!=Status::Confirmed || !replay.extends(prefix_) ||
      proof.origin.cut.scope!=key().scope || proof.origin.cut.attempted<=key().ordinal ||
      proof.accounts.size()!=funding_.size()) return false;
  // Terms stay fixed across a cumulative projection. A new tariff needs
  // an explicit rebase, not a silent rewrite of the prior balances.
  for (std::size_t i=0;i<funding_.size();++i) {
    const auto& a=funding_[i];
    const auto& b=proof.accounts[i].terms;
    if (a.group!=b.group || a.account!=b.account || a.currency!=b.currency ||
        a.opening_balance!=b.opening_balance || a.margin_per_lot!=b.margin_per_lot ||
        a.fee_per_lot!=b.fee_per_lot) return false;
  }
  return true;
}

std::unique_ptr<Delivery> Delivery::prepare_next(
    const Replay& replay,const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers,Latest latest) const {
  if (projection_ || !continues(replay,proof)) return {};
  auto next=prepare(replay,key().consumer,version_,local,proof,receivers,max_bytes_-payload_bytes(),std::move(latest));
  if (next) {
    next->max_bytes_=max_bytes_;
    next->prior_=candidate_;
  }
  return next;
}

namespace {
// The marker records an attempted delivery, never a settlement ACK. One
// path per economic key, independent of payload and projection version.
bool reserve_delivery(const std::filesystem::path& root,const Delivery::Key& key,
                      runtime::JournalCommitIoV1 io) {
  if (root.empty() || root.native().find('\0')!=std::string::npos) return false;
  const auto& s=key.scope;
  const std::array words{key.consumer,s.tenant,s.partition,s.generation,s.revision,key.ordinal};
  std::string name="settlement-v1";
  for (auto word:words) {
    name.push_back('-');
    name+=std::to_string(word);
  }
  struct File { int fd; ~File() { if (fd>=0) ::close(fd); } };
  File dir{::open(root.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC)};
  if (dir.fd<0) return false;
  File mark{::openat(dir.fd,name.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600)};
  if (mark.fd<0) return false;
  const auto bytes=std::span{reinterpret_cast<const std::uint8_t*>(name.data()),name.size()};
  if (runtime::journal_commit_bytes_v1(mark.fd,bytes,io)!=runtime::JournalCommitStatusV1::Durable ||
      ::fsync(dir.fd)) return false;
  std::array<std::uint8_t,256> scratch{};
  if (runtime::journal_compare_range_v1(mark.fd,0,bytes,scratch).status!=
      runtime::JournalCompareStatusV1::Equal) return false;
  struct stat opened{},named{},parent{},current{};
  return !::fstat(mark.fd,&opened) && S_ISREG(opened.st_mode) && opened.st_nlink==1 &&
      opened.st_size==static_cast<off_t>(bytes.size()) &&
      !::fstatat(dir.fd,name.c_str(),&named,AT_SYMLINK_NOFOLLOW) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      !::fstat(dir.fd,&parent) && !::lstat(root.c_str(),&current) &&
      parent.st_dev==current.st_dev && parent.st_ino==current.st_ino;
}
}

Delivery::Status Delivery::submit_once(Consumer& sink,const std::filesystem::path& intent_root,
                                       runtime::JournalCommitIoV1 io) noexcept {
  if (runtime::HotPathIoScopeV1::active() || busy_) return Status::Forbidden;
  if (status_!=Status::Ready) return status_;
  busy_=true;
  if (!current()) {
    busy_=false;
    return Status::Forbidden;
  }
  status_=Status::Unknown;
  try {
    if (reserve_delivery(intent_root,key(),io) && current()) {
      const auto attempt=sink.submit(*candidate_,prior_.get());
      if (attempt==Attempt::Rejected) status_=Status::Rejected;
      if (attempt==Attempt::Conflict) status_=Status::Conflict;
    }
  } catch (...) { /* Ambiguous delivery. Only an independent lookup can resolve it. */ }
  busy_=false;
  return status_;
}

Delivery::Status Delivery::resolve(Consumer& sink) noexcept {
  if (runtime::HotPathIoScopeV1::active() || busy_) return Status::Forbidden;
  if (status_!=Status::Ready && status_!=Status::Unknown) return status_;
  status_=Status::Unknown;
  busy_=true;
  try {
    if (const auto receipt=sink.lookup(key()))
      status_=receipt->key==key() && receipt->committed==candidate_->committed ?
          Status::Confirmed : Status::Conflict;
  } catch (...) { /* Leave unresolved. */ }
  busy_=false;
  return status_;
}
}
