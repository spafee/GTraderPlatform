#include "memory_business_internal.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <unistd.h>

namespace gtrader::execution_projection {
using namespace business;
using Group=MemoryBusinessGroupV1;
using Step=BusinessStepV1;

// Exact configuration image, including inactive partitions and the complete
// promotion tip. Prefix compatibility must not depend on a caller-chosen ID.
std::vector<Row> business::header(const BusinessGroupConfigV1& c) {
  std::vector<U> words;
  const auto put=[&](auto... fields) { (words.push_back(U(fields)),...); };
  const auto bytes=[&](const auto& value) {
    put(value.size());
    for (auto b:value) put(static_cast<unsigned char>(b));
  };
  put(c.group.tenant,c.group.partition,c.group.generation,c.group.revision,c.internal_producer,
      c.internal_epoch,c.internal_session,c.policy.version,c.price.venue_id,c.price.instrument_id,
      c.price.price_ticks,c.price.snapshot_id,c.price.approved_policy_version,c.policy.permitted_pairs.size());
  for (const auto& p:c.policy.permitted_pairs)
    put(p.tenant_id,p.account_a,p.account_b,p.venue_id,p.instrument_id);
  put(c.partitions.size());
  for (const auto& p:c.partitions) {
    const auto& s=p.scope;
    const auto& q=p.strategy;
    const auto& r=p.reference;
    const auto& i=r.instrument;
    put(s.tenant_id,s.account_id,s.venue_id,s.instrument_id,s.venue_session_id,s.producer_id,
        s.partition_key,s.epoch,s.trading_day,s.book_id,s.feed_id,s.feed_partition,s.feed_epoch,
        p.order,p.revision,p.reservation,p.plan,p.limit,p.correction_producer,p.correction_epoch,
        p.correction_capacity,q.source.tenant,q.source.feed,q.source.partition,q.source.epoch,
        q.account,q.book,q.venue,q.instrument,q.side,q.threshold_ticks,q.lots,q.intent_id_base,
        q.max_sequence,q.max_age_ns,r.currency.id,r.currency.revision,r.currency.minor_units,
        r.calendar.id,r.calendar.revision,r.book.tenant_id,r.book.account_id,r.book.book_id,
        r.book.revision,i.venue_id,i.instrument_id,i.revision,i.quote_currency_id,i.calendar_id,
        i.price_tick.coefficient,i.price_tick.scale,i.lot_size.coefficient,i.lot_size.scale,
        i.contract_multiplier.coefficient,i.contract_multiplier.scale);
    bytes(r.currency.code);
    bytes(r.calendar.zone_label);
    put(p.promotion.has_value());
    if (p.promotion) {
      const auto& m=p.promotion->manifest;
      put(m.generation,m.effective_sequence,m.stage,m.capability.high,m.capability.low,m.abi_version,
          m.input_schema_version,m.output_schema_version,m.input_bytes,m.output_bytes,
          m.first_sequence,m.last_sequence,m.every_nth);
      bytes(m.scope_digest);
      bytes(m.module_digest);
      bytes(m.helper_digest);
      bytes(m.configuration_digest);
      bytes(p.promotion->approval_digest);
    }
  }
  // Keep the legacy image only for explicit single-parent configurations.
  if (std::ranges::any_of(c.partitions,[](const auto& p){return p.order_capacity!=1;})) {
    put(0x4d424732,c.partitions.size());
    for (const auto& p:c.partitions) put(p.order_capacity);
  }
  if (c.active_slots!=default_daily_order_slots_v1 || c.generation_orders)
    put(0x4d424733,c.active_slots,c.generation_orders);
  if (c.amendment_capacity) put(0x4d424734,c.amendment_capacity);
  std::vector<Row> rows;
  for (std::size_t offset=0;offset<words.size();offset+=Codec::width-2) {
    std::array<U,Codec::width> block{words.size(),offset};
    std::copy_n(words.begin()+offset,std::min<std::size_t>(Codec::width-2,words.size()-offset),
                block.begin()+2);
    auto& row=rows.emplace_back();
    (void)Codec{}.decode(block,row.input,row.result);
  }
  return rows;
}

// Fixed-width canonical words. Every decoded command must re-encode exactly.
void Group::Event::encode(Input& w) const noexcept {
  auto at=w.begin();
  const auto put=[&](auto... fields) { ((*at++=U(fields)),...); };
  put(op,lane,now,peer,id);
  if (op==Op::Quote) {
    const auto& q=book;
    put(q.source.tenant,q.source.feed,q.source.partition,q.source.epoch,q.sequence,q.venue,q.instrument,
        q.exchange_time_ns,q.receive_time_ns,q.trading_day.calendar_id,q.trading_day.calendar_revision,
        q.trading_day.yyyymmdd,q.bid_ticks,q.ask_ticks,q.bid_lots,q.ask_lots,evaluated,generation,signal);
  } else if (op==Op::Amend || op==Op::AmendAccepted || op==Op::AmendRejected) {
    put(amendment.request,amendment.revision,amendment.lots,amendment.limit_ticks);
  } else if (op==Op::Cancel) {
    // Peer is the receiver's open quantity. Ordinary cancels keep both
    // words at zero, preserving their original canonical layout.
    put(generation);
  } else if (op==Op::Pair) {
    put(pair.producer,pair.epoch,pair.sequence,pair.policy,pair.snapshot,pair.lots,pair.price);
    for (const auto& f:{pair.buy,pair.sell}) put(f.order,f.reservation,f.execution,f.event,f.intent,f.token);
  } else if (op==Op::Report) {
    const auto words=memory_route_words_v1(fact);
    std::copy(words.begin(),words.end(),at);
  } else if (op==Op::Correction) {
    const auto& c=correction;
    put(c.source_event_id,c.tenant_id,c.venue_id,c.producer_id,c.source_epoch,c.producer_sequence,
        c.correction_id,c.target_source_event_id,c.target.tenant_id,c.target.venue_id,
        c.target.venue_session_id,c.target.execution_id,c.predecessor_revision,c.revision,c.kind);
    for (const auto& k:{c.source_key,c.target_source_key})
      put(k.tenant_id,k.producer_id,k.partition_key,k.epoch,k.event_id);
    put(c.replacement.has_value());
    if (c.replacement) {
      const auto& r=*c.replacement;
      put(r.account_id,r.instrument_id,r.side,r.order_id,r.order_revision,r.quantity_lots,r.price_ticks);
    }
  }
}

Group::Event Group::Event::decode(const Input& w) noexcept {
  Event e{Op(w[0]),w[1],w[2],w[3],w[4]};
  auto at=w.begin()+5;
  const auto get=[&] {return *at++;};
  const auto price=[&] {return std::bit_cast<std::int64_t>(get());};
  if (e.op==Op::Quote) {
    e.book={{get(),get(),get(),get()},get(),get(),get(),get(),get(),
            {get(),get(),std::uint32_t(get())},price(),price(),get(),get()};
    e.evaluated=get();
    e.generation=get();
    e.signal=bool(get());
  } else if (e.op==Op::Amend || e.op==Op::AmendAccepted || e.op==Op::AmendRejected) {
    e.amendment={get(),get(),get(),price()};
  } else if (e.op==Op::Cancel) {
    e.generation=get();
  } else if (e.op==Op::Pair) {
    const auto fill=[&] { return InternalFillV1{get(),get(),get(),get(),get(),get()}; };
    e.pair={get(),get(),get(),get(),get(),get(),price(),fill(),fill()};
  } else if (e.op==Op::Report) {
    e.fact=memory_route_from_words_v1(std::span<const U,23>(at,23));
  } else if (e.op==Op::Correction) {
    const auto key=[&] { return execution::SourceEventKeyV2{get(),get(),get(),get(),get()}; };
    e.correction={get(),get(),get(),get(),get(),get(),get(),get(),{get(),get(),get(),get()},
        get(),get(),execution::CorrectionKindV2(get()),key(),key(),{}};
    if (get()) e.correction.replacement=contracts::ReplacementTradeV2{
        get(),get(),contracts::Side(get()),get(),get(),get(),price()};
  }
  return e;
}

bool Group::start_writer(const std::filesystem::path& path,runtime::JournalCommitIoV1 io,bool replica) {
  if (path.empty()) return false;
  auto& w=*writer_;
  const auto prior=w.snapshot(replica);
  if (prior && prior->number==UINT64_MAX) return false;
  auto attempt=std::make_shared<Writer::Attempt>(prior ? prior->number+1 : 1);
  if (!replica) attempt->primary_path=path;
  w.launch(*attempt,*history_,path,io,replica);
  {
    std::lock_guard lock(w.monitoring);
    (replica ? w.replica : w.active)=std::move(attempt);
  }
  return true;
}

namespace {
void render_row(runtime::detail::ArchiveRowV1& out,const runtime::ReplayScopeV1& scope,
                const Row& src,U i,bool pin) {
  const auto& input=src.input;
  out.ordinal=i+1;
  out.event={i+1,scope.tenant,scope.partition,scope.generation,i+1,
             pin ? 0 : input[1]+1,pin ? 0 : input[0],1};
  out.source_ns=out.owner_ns=pin ? 0 : input[2];
  auto words=Codec{}.encode(input,src.result);
  out.payload.assign(words.begin(),words.end());
}
}

std::optional<U> ContinuousTradingV1::Source::mirror(std::span<Image> buffer,U prior) const noexcept {
  static_assert(Codec::width==std::tuple_size_v<Image>);
  if (!group_ || !group_->on_owner() || group_->isolated_) return {};
  const auto end=group_->writer_->published.load(std::memory_order_acquire);
  if (end<prior || end>buffer.size()) return {};
  for (auto i=prior;i<end;++i) {
    const auto row=group_->history_->rows[i];
    buffer[i]=Codec{}.encode(row.input,row.result);
  }
  return end;
}

std::optional<runtime::ReplaySealV1> ContinuousTradingV1::Source::archive_image(
    const BusinessGroupConfigV1& config,std::span<const Image> rows,
    const std::filesystem::path& path) try {
  if (runtime::HotPathIoScopeV1::active() || rows.empty()) return {};
  const auto pins=header(config);
  U i=0;
  using Poll=runtime::detail::ArchivePollV1;
  runtime::ArchiveDiagnosticV1 diagnostic;
  return runtime::detail::write_archive_v1(path,manifest(config.group),Codec::width,
      [&](runtime::detail::ArchiveRowV1& out,runtime::ReplayCutV1& cut) {
        if (i==pins.size()+rows.size()) {
          cut={config.group,i,0};
          return Poll::Finished;
        }
        const bool pin=i<pins.size();
        Row row;
        if (pin) row=pins[i];
        else if (!Codec{}.decode(rows[i-pins.size()],row.input,row.result)) return Poll::Invalid;
        render_row(out,config.group,row,i,pin);
        ++i;
        return Poll::Row;
      },{},diagnostic,nullptr,runtime::ArchiveBatchV1::Snapshot,pins.size()+rows.size()).seal;
} catch (...) { return {}; }

namespace {
using CopyTiming=ContinuousTradingV1::Source::CopyTiming;
using CopyClock=std::chrono::steady_clock;
U copy_ns(CopyClock::time_point start) noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(CopyClock::now()-start).count();
}
using PrimaryJoin=ContinuousTradingV1::Retirement::PrimaryJoin;
using Phase=PrimaryJoin::Phase;
struct TimedIo {
  runtime::JournalCommitIoV1 base;
  CopyTiming& totals;
  std::atomic<Phase>* phase;
  PrimaryJoin& primary;
};
// Keep short-write and EINTR handling in journal_commit_bytes_v1.
ssize_t timed_write(void* context,int fd,const std::uint8_t* data,std::size_t size) noexcept {
  auto& [base,t,phase,primary]=*static_cast<TimedIo*>(context);
  if (phase) phase->store(Phase::Write,std::memory_order_relaxed);
  const auto start=CopyClock::now();
  const auto n=base.write ? base.write(base.context,fd,data,size) : ::write(fd,data,size);
  const auto error=errno;
  const auto elapsed=copy_ns(start);
  if (phase) {
    phase->store(Phase::Other,std::memory_order_relaxed);
    primary.longest_write_ns=std::max(primary.longest_write_ns,elapsed);
  }
  t.write+=elapsed;
  if (n>0) t.bytes+=n;
  errno=error;
  return n;
}
int timed_sync(void* context,int fd) noexcept {
  auto& [base,t,phase,primary]=*static_cast<TimedIo*>(context);
  if (phase) phase->store(Phase::Sync,std::memory_order_relaxed);
  const auto start=CopyClock::now();
  const auto rc=base.sync ? base.sync(base.context,fd) : ::fsync(fd);
  const auto error=errno;
  const auto elapsed=copy_ns(start);
  if (phase) {
    phase->store(Phase::Other,std::memory_order_relaxed);
    primary.longest_sync_ns=std::max(primary.longest_sync_ns,elapsed);
  }
  t.sync+=elapsed;
  ++t.commits;
  errno=error;
  return rc;
}
}

void Group::Writer::launch(Attempt& sink,History& history,const std::filesystem::path& path,
                           runtime::JournalCommitIoV1 io,bool mirror,std::optional<Word> through,CopyTiming* timing) {
  sink.worker.start([&w=*this,&sink,&rows=history.rows,path,scope=history.config.group,io,mirror,
                     through,timing,coalesce=history.config.coalesce_archive](auto& worker) {
    if (timing && (!through || !mirror || io.write || io.sync)) return false;
    const bool primary=coalesce && !mirror && !through;
    auto* stats=primary ? &sink.timing.io : timing;
    const auto start=stats ? CopyClock::now() : CopyClock::time_point{};
    if (through) worker.request_stop();
    using Poll=runtime::detail::ArchivePollV1;
    using Record=runtime::detail::ArchiveRowV1;
    U cursor=0;
    const auto row=[&](U i)->Row {
      return i<w.pins.size() ? w.pins[i] : rows[i-w.pins.size()];
    };
    const auto render=[&](Record& out,U i) {
      const auto& src=row(i);
      render_row(out,scope,src,i,i<w.pins.size());
    };
    try {
      // Never retire a partial or unsynced block. Reading the worker's
      // confirmed prefix here excludes the currently staged batch.
      const auto compact=[&] {
        const auto synced=worker.progress().confirmed;
        if (!mirror && synced>w.pins.size()) rows.retire(synced-w.pins.size());
      };
      using Clock=std::chrono::steady_clock;
      std::optional<Clock::time_point> idle_since;
      const auto offer=[&](Record& out) {
        render(out,cursor++);
        // Keep readback and immutable snapshot copies out of the live cursor.
        if (!through) sink.offered.store(cursor,std::memory_order_release);
        return Poll::Row;
      };
      U count=w.pins.size();
      // A local immutable cut is already published in full. Amortize its
      // syncs without changing the live confirmation window or relay frames.
      const auto limit=!through || io.write ? runtime::ArchiveBatchV1::Standard :
          (coalesce && !io.sync ? runtime::ArchiveBatchV1::Snapshot : runtime::ArchiveBatchV1::Burst);
      // Select the original batch size before wrapping either I/O path.
      TimedIo timed{io,stats ? *stats : sink.timing.io,primary ? &sink.phase : nullptr,sink.timing};
      const auto commit_io=stats ? runtime::JournalCommitIoV1{&timed,timed_write,timed_sync} : io;
      // Classify the original destination, before counting our timer as a
      // transport callback. A custom writer always retains its framing.
      using Drain=runtime::detail::ArchiveDrainV1;
      const auto drain=!coalesce || through || io.write ? Drain::Fixed :
          mirror ? Drain::LocalReplica : Drain::TimedLocalPrimary;
      auto result=runtime::detail::write_archive_v1(path,manifest(scope),Codec::width,
          [&](Record& out,runtime::ReplayCutV1& cut) {
            if (cursor%64==0 || cursor==count) compact();
            // Drain the acquired immutable prefix before reading the owner cursor again.
            if (cursor<count) return offer(out);
            // Empty flushes staged rows before this callback runs again.
            // Observe publication again after any wait and after the stop
            // check below. This first load only decides whether to sleep.
            if (idle_since) {
              const auto pending=w.published.load(std::memory_order_acquire)-(cursor-w.pins.size());
              const auto delay=runtime::detail::archive_wait_v1(
                  Clock::now()-*idle_since,pending,worker.closing());
              if (delay>Clock::duration::zero()) std::this_thread::sleep_for(delay);
              idle_since.reset();
            }
            const bool done=through.has_value() || worker.closing();
            count=w.pins.size()+(through ? *through : w.published.load(std::memory_order_acquire));
            if (cursor==count) {
              if (!done) {
                if (coalesce) idle_since=Clock::now();
                return Poll::Empty;
              }
              cut={scope,count,0};
              return Poll::Finished;
            }
            return offer(out);
          },commit_io,sink.diagnostic,&worker,limit,through ? w.pins.size()+*through : 0,
          drain);
      if (!result.seal) { sink.result=result; return false; }
      compact();
      Record expected;
      U verified=0;
      if (primary) sink.phase.store(Phase::Readback,std::memory_order_relaxed);
      const auto read_start=stats ? CopyClock::now() : CopyClock::time_point{};
      if (runtime::detail::read_archive_v1(path,*result.seal,Codec::width,[&](const Record& got){
        if (verified==cursor) return false;
        render(expected,verified++);
        const auto& e=got.event;
        return got.ordinal==expected.ordinal && got.source_ns==expected.source_ns &&
            got.owner_ns==expected.owner_ns && e.valid() && e.tenant_id==scope.tenant &&
            e.partition_key==scope.partition && e.event_id==verified &&
            e.producer_sequence==verified && e.producer_id==scope.generation &&
            e.correlation_id==expected.event.correlation_id &&
            e.causation_id==expected.event.causation_id && got.payload==expected.payload;
      }) && verified==cursor) sink.result=result;
      if (stats) {
        stats->readback=copy_ns(read_start);
        stats->elapsed=copy_ns(start);
      }
      if (primary) sink.phase.store(Phase::Done,std::memory_order_relaxed);
    } catch (...) { sink.result.status=runtime::ArchiveStatusV1::Unknown; }
    return sink.result.seal.has_value();
  });
}

std::optional<std::array<runtime::ReplaySealV1,3>> ContinuousTradingV1::Source::copy_set(
    const std::array<std::filesystem::path,3>& paths,U tip) const {
  return copy_files(paths,tip,nullptr);
}

std::optional<std::array<runtime::ReplaySealV1,3>> ContinuousTradingV1::Source::copy_set_timed(
    const std::array<std::filesystem::path,3>& paths,U tip,CopyTimings& times) const {
  CopyTimings staged{};
  auto seals=copy_files(paths,tip,&staged);
  times=seals ? staged : CopyTimings{};
  return seals;
}

std::optional<std::array<runtime::ReplaySealV1,3>> ContinuousTradingV1::Source::copy_files(
    const std::array<std::filesystem::path,3>& paths,U tip,CopyTimings* times) const try {
  if (runtime::HotPathIoScopeV1::active() || !group_ || !group_->in_process() ||
      group_->on_owner() || group_->isolated_) return {};
  auto& writer=*group_->writer_;
  if (writer.copying.test_and_set()) return {};
  struct Release {
    std::atomic_flag& flag;
    ~Release() { flag.clear(); }
  } release{writer.copying};
  const auto rows=writer.published.load(std::memory_order_acquire);
  if (!rows || tip!=writer.pins.size()+rows) return {};
  // One copy lease across all three readers. Each writes from the same
  // immutable owner rows and independently reads its own complete file back.
  // Destruction joins every launched worker before releasing the lease.
  Group::Writer::Attempt local(1),origin(1),control(1);
  const std::array attempts{&local,&origin,&control};
  for (U i=0;i<paths.size();++i)
    writer.launch(*attempts[i],*group_->history_,paths[i],{},true,rows,times ? &(*times)[i] : nullptr);
  std::array<runtime::ReplaySealV1,3> seals;
  for (U i=0;i<attempts.size();++i) {
    auto& copy=*attempts[i];
    copy.worker.join();
    if (copy.worker.state()!=runtime::AsyncArchiveWorkerV1::State::Drained ||
        !copy.result.seal || copy.result.seal->cut.attempted!=tip) return {};
    seals[i]=*copy.result.seal;
    const auto& file=seals[i].file;
    if (seals[i].manifest!=seals.front().manifest || file.length!=seals.front().file.length ||
        file.crc32!=seals.front().file.crc32) return {};
    for (U j=0;j<i;++j)
      if (file.device==seals[j].file.device && file.inode==seals[j].file.inode) return {};
  }
  if (group_->isolated_ || writer.published.load(std::memory_order_acquire)!=rows) return {};
  return seals;
} catch (...) { return {}; }

std::optional<runtime::ReplaySealV1> Group::copy_prefix(
    const std::filesystem::path& path,runtime::JournalCommitIoV1 io) const {
  return copy_published(path,io,std::nullopt);
}

std::optional<runtime::ReplaySealV1> Group::copy_published(
    const std::filesystem::path& path,runtime::JournalCommitIoV1 io,
    std::optional<Word> requested) const try {
  if (runtime::HotPathIoScopeV1::active() || !in_process() || on_owner() ||
      path.empty() || isolated_ || writer_->copying.test_and_set()) return {};
  struct Release {
    std::atomic_flag& flag;
    ~Release() { flag.clear(); }
  } release{writer_->copying};
  const auto published=writer_->published.load(std::memory_order_acquire);
  const auto pins=writer_->pins.size();
  if (!published || (requested && (*requested<=pins || *requested-pins>published))) return {};
  const auto through=requested ? *requested-pins : published;
  Writer::Attempt copy(1);
  writer_->launch(copy,*history_,path,io,true,through);
  copy.worker.join();
  if (isolated_ || copy.worker.state()!=runtime::AsyncArchiveWorkerV1::State::Drained ||
      !copy.result.seal || copy.result.seal->cut.attempted!=writer_->pins.size()+through) return {};
  return copy.result.seal;
} catch (...) { return {}; }

bool Group::restart_archive(const std::filesystem::path& fresh,runtime::JournalCommitIoV1 io) try {
  if (!on_owner() || runtime::HotPathIoScopeV1::active() || isolated_ || stopped_ || fresh.empty())
    return false;
  const auto last=writer_->snapshot();
  if (last->worker.state()!=runtime::AsyncArchiveWorkerV1::State::Failed) return false;
  last->worker.join();
  return start_writer(fresh,io);
} catch (...) { return false; }

std::unique_ptr<Group> Group::start(BusinessGroupConfigV1 config,
    const std::filesystem::path& path,runtime::JournalCommitIoV1 io) try {
  if (runtime::HotPathIoScopeV1::active()) return {};
  auto g=std::unique_ptr<Group>(new Group(std::move(config)));
  if (!g->claim_accounts() || !g->initialize() || !g->start_writer(path,io)) return {};
  return g;
} catch (const std::bad_alloc&) { return {}; }
  catch (const std::length_error&) { return {}; }
  catch (const std::system_error&) { return {}; }

Group::Word Group::Cut::history_bytes() const noexcept {
  return rows_ ? rows_->rows.retained_bound() : 0;
}

std::optional<Group::Cut> Group::checkpoint() {
  if (!on_owner() || isolated_ || runtime::HotPathIoScopeV1::active() ||
      history_->rows.empty() || reports_only_ || cut_taken_) return {};
  Cut cut(history_,claims_);
  if (!reserve_handoff()) return {};
  stopped_=cut_taken_=true;
  history_->rows.freeze();
  cut.transfer_->reservation=std::move(reservation_);
  return cut;
}

Group::ArchiveProgress Group::Writer::Attempt::progress(const Writer& writer,
                                                      const History& history) const noexcept {
  // No retry or wait. A confirmation can overtake the first load. In that
  // case count only confirmed rows as offered and conservatively assign
  // any new work to queued. Read publication last to cover both cursors.
  const auto seen=offered.load(std::memory_order_acquire);
  const auto local=worker.progress();
  const auto sent=std::max(seen,local.confirmed);
  const auto published=writer.pins.size()+writer.published.load(std::memory_order_acquire);
  return {published,local,history.rows.reclaimed(),number,sent-local.confirmed,published-sent};
}

Group::ArchiveProgress Group::archive_progress() const noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  const auto attempt=writer_->snapshot();
  return attempt->progress(*writer_,*history_);
}

std::optional<runtime::ArchiveDiagnosticV1> Group::archive_diagnostic() const noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  const auto attempt=writer_->snapshot();
  const auto state=attempt->worker.state();
  using State=runtime::AsyncArchiveWorkerV1::State;
  if (state!=State::Failed && state!=State::Drained) return {};
  return attempt->diagnostic;
}

bool Group::start_replica(const std::filesystem::path& path,runtime::JournalCommitIoV1 io) try {
  if (!on_owner() || runtime::HotPathIoScopeV1::active() || stopped_ || isolated_ || path.empty())
    return false;
  if (auto mirror=writer_->snapshot(true)) {
    if (mirror->worker.state()!=runtime::AsyncArchiveWorkerV1::State::Failed) return false;
    mirror->worker.join();
  }
  return start_writer(path,io,true);
} catch (...) { return false; }

std::optional<Group::ArchiveProgress> Group::replica_progress() const noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  const auto mirror=writer_->snapshot(true);
  if (!mirror) return {};
  return mirror->progress(*writer_,*history_);
}

bool Group::request_archive_stop() noexcept {
  if (!on_owner() || runtime::HotPathIoScopeV1::active()) return false;
  stopped_=true;
  release_accounts();
  writer_->snapshot()->worker.request_stop();
  if (auto mirror=writer_->snapshot(true)) mirror->worker.request_stop();
  return true;
}

std::optional<runtime::ReplaySealV1> Group::finish_replica() {
  if (!on_owner() || runtime::HotPathIoScopeV1::active() || !stopped_) return {};
  const auto mirror=writer_->snapshot(true);
  if (!mirror) return {};
  mirror->worker.join();
  if (isolated_ || mirror->worker.state()!=runtime::AsyncArchiveWorkerV1::State::Drained)
    return {};
  return mirror->result.seal;
}

std::optional<runtime::ReplaySealV1> Group::finish() {
  if (!request_archive_stop()) return {};
  const auto attempt=writer_->snapshot();
  attempt->worker.join();
  history_->rows.freeze();
  if (isolated_ || attempt->worker.state()!=runtime::AsyncArchiveWorkerV1::State::Drained)
    return {};
  return attempt->result.seal;
}

bool Group::restore(const std::filesystem::path& path,const runtime::ReplaySealV1& seal,
                    const History* evidence) {
  const auto& config=history_->config;
  Budget budget;
  if (!budget.compute(config) || seal.manifest!=manifest(config.group) ||
      (evidence && evidence->rows.retained_bound()>budget.ceiling-budget.bytes)) return false;
  if (!writer_ && !initialize()) return false;
  // A complete private replay may already hold the initial state. Require
  // the same immutable pins and every prefix row, even across equal times.
  const auto snapshot=history_->rows.size();
  if (snapshot && (evidence || recovered_ || isolated_ || stopped_ ||
                   writer_->snapshot() || !on_owner())) return false;
  const auto& pins=writer_->pins;
  if (seal.cut.attempted<pins.size() || seal.cut.attempted-pins.size()<snapshot ||
      seal.cut.attempted-pins.size()>budget.events ||
      (evidence && seal.cut.attempted-pins.size()>evidence->rows.size())) return false;
  const auto replay=[&](const Row& row) {
    const auto old=history_->rows.size();
    // Replay is private. Never deliver a historical request to the counter.
    (void)turn(Event::decode(row.input));
    return history_->rows.size()==old+1 && history_->rows.back()==row;
  };
  U n=0;
  if (!runtime::detail::read_archive_v1(path,seal,Codec::width,[&](const auto& r) {
    Row row{};
    if (!Codec{}.decode(r.payload,row.input,row.result) ||
        r.ordinal!=n+1 || !r.event.valid() || r.event.tenant_id!=config.group.tenant ||
        r.event.partition_key!=config.group.partition ||
        r.event.event_id!=n+1 || r.event.producer_sequence!=n+1 ||
        r.event.producer_id!=config.group.generation || r.source_ns!=r.owner_ns) return false;
    if (n<pins.size()) {
      if (row!=pins[n] || r.event.correlation_id || r.event.causation_id || r.owner_ns) return false;
    } else {
      if (r.event.correlation_id!=row.input[1]+1 || r.event.causation_id!=row.input[0] ||
          r.owner_ns!=row.input[2] || (evidence && evidence->rows[n-pins.size()]!=row) ||
          (n-pins.size()<snapshot ? history_->rows[n-pins.size()]!=row : !replay(row)))
        return false;
    }
    ++n;
    return true;
  }) || n!=seal.cut.attempted) return false;
  if (evidence) {
    for (U k=n-pins.size();k<evidence->rows.size();++k)
      if (!replay(evidence->rows[k])) return false;
  }
  recovered_=true;
  return true;
}

std::unique_ptr<Group> Group::recover(const BusinessGroupConfigV1& config,
    const Cut& evidence,const std::filesystem::path& prefix,const runtime::ReplaySealV1& seal,
    const std::filesystem::path& next) try {
  if (runtime::HotPathIoScopeV1::active() || next.empty() || !evidence.rows_ ||
      config!=evidence.rows_->config || evidence.transfer_->consumed.load()) return {};
  auto group=std::unique_ptr<Group>(new Group(config));
  if (evidence.origin_!=group->claims_ || !group->on_owner() ||
      !group->restore(prefix,seal,evidence.rows_.get()) ||
      evidence.transfer_->consumed.exchange(true)) return {};
  // The winning attempt excludes all copies of this cut. Keep the
  // reservation on the cut until the last fallible startup step succeeds.
  // A failed attempt must neither release the accounts nor burn the cut.
  struct LaunchGuard {
    std::atomic<bool>& consumed;
    bool committed{};
    ~LaunchGuard() { if (!committed) consumed.store(false); }
  } launch{evidence.transfer_->consumed};
  if (!evidence.transfer_->reservation || !group->start_writer(next,{})) return {};
  group->reservation_=std::move(evidence.transfer_->reservation);
  launch.committed=true;
  return group;
} catch (const std::bad_alloc&) { return {}; }
  catch (const std::length_error&) { return {}; }
  catch (const std::system_error&) { return {}; }

std::unique_ptr<Group> Group::reopen(const BusinessGroupConfigV1& config,
    const std::filesystem::path& prefix,const runtime::ReplaySealV1& seal,
    const std::filesystem::path& next) try {
  if (runtime::HotPathIoScopeV1::active() || next.empty()) return {};
  auto group=std::unique_ptr<Group>(new Group(config));
  if (!group->restore(prefix,seal,nullptr) || !group->start_writer(next,{})) return {};
  group->reports_only_=true;
  return group;
} catch (const std::bad_alloc&) { return {}; }
  catch (const std::length_error&) { return {}; }
  catch (const std::system_error&) { return {}; }
} // namespace gtrader::execution_projection
