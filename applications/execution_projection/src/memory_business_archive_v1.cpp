#include "memory_business_internal.hpp"

namespace gtrader::execution_projection {
using namespace business;
using Group=MemoryBusinessGroupV1;
using Step=BusinessStepV1;

// Fixed-width canonical words. Every decoded command must re-encode exactly.
Input Group::Event::encode() const noexcept {
  Input w{U(op),lane,now,peer,id};
  auto at=w.begin()+5;
  const auto put=[&](auto... fields) { ((*at++=U(fields)),...); };
  if (op==Op::Quote) {
    const auto& q=book;
    put(q.source.tenant,q.source.feed,q.source.partition,q.source.epoch,q.sequence,q.venue,q.instrument,
        q.exchange_time_ns,q.receive_time_ns,q.trading_day.calendar_id,q.trading_day.calendar_revision,
        q.trading_day.yyyymmdd,q.bid_ticks,q.ask_ticks,q.bid_lots,q.ask_lots,evaluated,generation,signal);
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
  return w;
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

bool Group::start_writer(const std::filesystem::path& path,runtime::JournalCommitIoV1 io) {
  if (path.empty() || writer_->recorder.cut().first_loss) return false;
  auto& w=*writer_;
  w.thread=std::thread([&w,path,scope=history_->config.group,io] {
    w.result=runtime::archive_owner_v1(path,manifest(scope),w.recorder,w.stop,Codec{},io);
  });
  return true;
}

std::unique_ptr<Group> Group::start(BusinessGroupConfigV1 config,
    const std::filesystem::path& path,runtime::JournalCommitIoV1 io) {
  if (runtime::HotPathIoScopeV1::active()) return {};
  auto g=std::unique_ptr<Group>(new Group(std::move(config)));
  if (!g->initialize() || !g->start_writer(path,io)) return {};
  return g;
}

std::optional<Group::Cut> Group::checkpoint() const {
  if (!on_owner() || isolated_ || runtime::HotPathIoScopeV1::active() ||
      history_->rows.empty()) return {};
  return Cut(std::make_shared<const History>(*history_));
}

std::optional<runtime::ReplaySealV1> Group::finish() {
  if (!on_owner() || runtime::HotPathIoScopeV1::active()) return {};
  stopped_=true;
  writer_->join();
  return isolated_ ? std::nullopt : writer_->result.seal;
}

std::unique_ptr<Group> Group::recover(const BusinessGroupConfigV1& config,
    const Cut& evidence,const std::filesystem::path& prefix,const runtime::ReplaySealV1& seal,
    const std::filesystem::path& next) {
  if (runtime::HotPathIoScopeV1::active() || !evidence.rows_ ||
      config!=evidence.rows_->config || seal.cut.attempted>evidence.rows_->rows.size()) return {};
  const auto stored=runtime::load_owner_archive_v1<Input,Result>(
      prefix,manifest(config.group),seal,Codec{});
  if (!stored) return {};
  auto group=std::unique_ptr<Group>(new Group(config));
  if (!group->initialize()) return {};
  for (const auto& row:evidence.rows_->rows) {
    const auto n=group->history_->rows.size();
    if (n<stored->size()) {
      const auto& r=(*stored)[n];
      if (r.input!=row.input || r.expected!=row.result || r.event.event_id!=n+1 ||
          r.event.producer_sequence!=n+1 || r.event.producer_id!=config.group.generation ||
          r.event.correlation_id!=row.input[1]+1 || r.event.causation_id!=row.input[0] ||
          r.owner_ns!=row.input[2] || r.source_ns!=r.owner_ns) return {};
    }
    // Replay to an unpublished owner. No Gateway outputs are returned.
    (void)group->turn(Event::decode(row.input));
    if (group->history_->rows.size()!=n+1 || group->history_->rows.back()!=row) return {};
  }
  if (!group->start_writer(next,{})) return {};
  return group;
}
} // namespace gtrader::execution_projection
