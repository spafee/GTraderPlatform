#pragma once
#include <gtrader/execution_projection/counter_journal_v1.hpp>
#include <ostream>

namespace gtrader::test {
// The detection site may be a later request on another route. Always read
// the owner snapshot after leaving the callback. No IDs from the wire.
inline void describe_counter_failure_v1(std::ostream& out,
    const execution_projection::counter::CounterJournalV1& journal) {
  if (runtime::HotPathIoScopeV1::active()) return;
  const auto sample=journal.monitor();
  if (!sample) {
    out<<" native_snapshot=unavailable";
    return;
  }
  const auto length=[](const auto& r){return r ? r->last-r->first+1 : 0;};
  const auto& x=sample->exposure;
  out<<" native_attempted="<<sample->cut.attempted<<" native_confirmed="<<x.confirmed
     <<" native_uncertain="<<length(x.uncertain)<<" native_queued="<<length(x.queued)
     <<" native_rejected="<<length(x.rejected)<<" native_first_loss="<<sample->cut.first_loss;
  if (const auto miss=journal.first_miss()) {
    out<<" first_action="<<std::uint64_t(miss->action)<<" first_origin="<<std::uint64_t(miss->origin)
       <<" first_segment="<<miss->segment<<" first_route="<<miss->route<<" first_order="<<miss->order
       <<" first_seen_confirmed="<<miss->confirmed<<" first_seen_queued="<<miss->queued;
  }
  if (const auto pressure=journal.last_admission_pressure()) {
    out<<" last_denied_at="<<pressure->attempted<<" last_denied_queued="<<pressure->queued
       <<" last_denied_limit="<<pressure->limit;
  }
}
}
