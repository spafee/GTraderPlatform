// Offline inspector for quiescent runs. Never attach to a trading owner.
// Output is provisional until the final record AND a successful exit.
#include "recovery_v2.hpp"

#include <string_view>

namespace {
// Only field literals and integer coordinates produced by the comparator
// are printed. Never copy input strings or provisional rows to diagnostics.
void print_difference(U term,const MemoryBusinessGroupV1::CutDifference& diff) {
  const auto& scope=diff.source.scope;
  std::cerr<<"{\"kind\":\"replay_difference\"";
  const auto put=[](const char* key,auto value) {
    std::cerr<<",\""<<key<<"\":\""<<value<<"\"";
  };
  put("field",diff.field); put("term",term); put("tenant",scope.tenant);
  put("partition",scope.partition); put("generation",scope.generation);
  put("revision",scope.revision); put("day",diff.day); put("cut",diff.source.attempted);
  if (diff.ordinal) put("ordinal",diff.ordinal);
  if (diff.account) put("account",diff.account);
  if (diff.venue) put("venue",diff.venue);
  if (diff.instrument) put("instrument",diff.instrument);
  if (diff.order) put("order",diff.order);
  if (!diff.evidence.empty()) put("evidence",diff.evidence);
  if (!diff.replay.empty()) put("replay",diff.replay);
  std::cerr<<"}\n";
}

void observe(U term,const R::Projection& projection,D::Status status,bool extended) {
  const auto& h=*projection.cut;
  const auto& s=h.origin.cut.scope;
  require(status==D::Status::Confirmed || status==D::Status::Unknown ||
          status==D::Status::Conflict,"unexpected lookup status");
  const auto start=[&](const char* kind,U account) {
    std::cout<<"{\"kind\":\""<<kind<<"\"";
    const auto put=[](const char* name,auto value) {
      std::cout<<",\""<<name<<"\":\""<<value<<"\"";
    };
    put("term",term); put("account",account); put("day",h.trading_day);
    put("generation",s.generation); put("partition",s.partition); put("tenant",s.tenant);
    put("revision",s.revision); put("cut",h.origin.cut.attempted); put("consumer",h.consumer);
    put("projection",h.projection_version);
    put("receipt",status==D::Status::Confirmed?"confirmed":status==D::Status::Conflict?"conflict":"unknown");
    return put;
  };
  const auto end=[](){std::cout<<"}\n";};
  for (const auto& a:h.accounts) {
    // Funding belongs to this segment's cut. It is not a daily tariff schedule.
    const auto& currency=a.terms.currency;
    require(currency.valid() && a.terms.group==s,"funding scope");
    // The existing manager persists and compares every detail field.
    require(extended || (currency.code=="USD" && currency.minor_units==2),"legacy currency");
    auto put=start("funds",a.terms.account);
    if (extended) {
      put("currency",currency.code); put("currency_id",currency.id);
      put("currency_revision",currency.revision); put("minor_units",U(currency.minor_units));
    }
    put("opening",a.terms.opening_balance); put("margin_rate",a.terms.margin_per_lot);
    put("fee_rate",a.terms.fee_per_lot); put("balance",a.cash.balance);
    put("available",a.cash.available); put("used_margin",a.cash.used_margin);
    put("frozen_margin",a.cash.frozen_margin); put("frozen_fees",a.cash.frozen_commission);
    put("fee",a.cash.commission); put("filled",a.cash.filled_lots); put("working",a.cash.working_lots);
    end();
  }
  for (const auto& p:h.positions) {
    auto put=start("position",p.account);
    put("venue",p.venue); put("instrument",p.instrument); put("lots",p.lots); end();
  }
  for (const auto& o:h.orders) {
    auto put=start("order",o.account);
    put("venue",o.venue); put("instrument",o.instrument); put("order",o.order);
    if (extended) {
      put("intent",o.intent); put("sent",o.balance.sent); put("accepted",o.balance.accepted);
    }
    put("internal",o.balance.internal); put("external",o.balance.external);
    put("reserved",o.balance.reserved); put("withdrawn",o.balance.withdrawn);
    put("rejected",o.balance.rejected); put("cancelled",o.balance.cancelled); end();
  }
  for (const auto& a:projection.amounts) {
    auto put=start("cost",a.account); put("order",a.order);
    if (extended) {
      put("currency_id",a.currency);
    }
    put("notional",a.notional_minor); put("fee",a.commission_minor); put("used_margin",a.used_margin_minor);
    put("frozen_margin",a.frozen_margin_minor); put("frozen_fees",a.frozen_commission_minor); end();
  }
  for (const auto& l:h.lines) {
    const auto& x=l.original;
    auto put=start("effective",x.account_id);
    require(x.side==contracts::Side::Buy || x.side==contracts::Side::Sell,"execution side");
    put("side",x.side==contracts::Side::Buy?"buy":"sell");
    put("order",x.order_id); put("venue",x.venue_id); put("instrument",x.instrument_id);
    put("session",x.venue_session_id); put("execution",x.execution_id);
    if (extended) {
      put("original_producer",x.envelope.producer_id); put("original_partition",x.envelope.partition_key);
      put("original_epoch",l.source_epoch); put("original_event",x.envelope.event_id);
    }
    put("original",x.quantity_lots); put("original_ticks",x.price_ticks);
    put("lots",l.effective_lots); if(l.effective_price_ticks) put("ticks",*l.effective_price_ticks);
    if(l.correction) {
      if (extended) {
        put("change",l.correction->kind==execution::CorrectionKindV2::Reverse?"reverse":"replace");
        put("change_partition",l.correction->source_key.partition_key);
        put("change_event",l.correction->source_key.event_id);
      }
      put("correction",l.correction->correction_id); put("producer",l.correction->producer_id);
      put("epoch",l.correction->source_epoch); put("source_sequence",l.correction->producer_sequence);
      put("prior",l.correction->predecessor_revision); put("change_revision",l.correction->revision);
    }
    end();
  }
  for (const auto& r:projection.ingress) {
    for (const auto& f:r.facts()) {
      constexpr const char* names[]={"invalid","submit","accepted","fill","cancel_request","cancelled","rejected"};
      const auto& p=f.plan;
      const U k=U(f.kind);require(k && k<std::size(names),"kind");
      auto put=start(names[k],p.account_id);
      if (extended) {
        put("producer",r.cut.scope.producer_id); put("source_partition",r.cut.scope.partition_key);
        put("epoch",r.cut.scope.epoch); put("intent",p.intent_id);
      }
      put("book",r.cut.scope.book_id); put("venue",p.venue_id); put("instrument",p.instrument_id);
      put("order",p.order_id); put("order_revision",p.order_revision); put("session",p.expected_venue_session_id);
      put("event",f.event_id); put("source_sequence",f.source_sequence); put("order_lots",p.lots);
      put("limit_ticks",p.limit_price_ticks); put("lots",f.lots);
      if(f.execution_id) {put("execution",f.execution_id);put("ticks",f.price_ticks);}
      if(f.cancel_request_id) put("cancel_request",f.cancel_request_id);
      end();
    }
  }
}
}

int main(int argc,char** argv) try {
  const bool diagnose=argc>=4 && std::string_view(argv[argc-1])=="--difference";
  const int args=argc-int(diagnose);
  const bool extended=args==4 && std::string_view(argv[3])=="--extended";
  require(args==3 || extended,"expected run and scenario [--extended] [--difference]");
  RecoveryV2::DifferenceObserver difference;
  if (diagnose) difference=[printed=false](U term,const auto& diff) mutable {
    if (!printed) print_difference(term,diff);
    printed=true;
  };
  const auto s=Scenario::parse(argv[2]);
  const auto report=RecoveryV2::inspect(argv[1],RecoveryV2::control(argv[1]),s,
      [extended](U term,const R::Projection& p,D::Status status){observe(term,p,status,extended);},difference);
  require(!report.submits && report.lookups==report.segments &&
          report.confirmed+report.unknown+report.conflicts==report.segments &&
          (report.frozen || report.confirmed==report.segments),"lookup only");
  std::cout<<"{\"kind\":\"end\",\"basis\":\"segment_projection\",\"segments\":\""<<report.segments
           <<"\",\"orders\":\""<<report.orders<<"\",\"fills\":\""<<report.fills
           <<"\",\"confirmed\":\""<<report.confirmed<<"\",\"unknown\":\""<<report.unknown
           <<"\",\"conflicts\":\""<<report.conflicts<<"\",\"frozen_lots\":\""<<report.frozen_lots
           <<"\",\"unsettled_lots\":\""<<report.unsettled_lots
           <<"\",\"frozen\":\""<<report.frozen<<"\"}"<<std::endl;
  return std::cout?0:1;
} catch (const std::exception& e) {std::cerr<<e.what()<<'\n'; return 1;}
