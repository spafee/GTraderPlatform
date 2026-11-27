#include <gtrader/positions/position_delta_projection.hpp>

#include <cassert>
#include <filesystem>
#include <functional>
#include <string>
#include <unistd.h>
#include <vector>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-position-delta-XXXXXX";
  const char* created=::mkdtemp(pattern.data());
  assert(created);
  const auto directory=std::filesystem::path(created);
  const auto path=directory/"ingress.wal";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const execution::TradeReportV1 buy{
      {1,1,7,90,10,800,700,1},500,101,1,10,4001,7,99,
      contracts::Side::Buy,4,100};
  auto sell=buy;
  sell.envelope.event_id=2;
  sell.envelope.producer_sequence=11;
  sell.execution_id=501;
  sell.side=contracts::Side::Sell;
  sell.quantity_lots=2;
  {
    execution::ExecutionIngressJournal ingress(path,stream);
    assert(ingress.healthy());
    assert(ingress.commit_durable(buy).ack==
           execution::AckLevel::DurableCommitted);
    const auto pending=positions::PositionDeltaProjectionV1::rebuild(ingress);
    assert(pending && pending->source_fact_count()==0);
    assert(!pending->delta_lots(1,10,99).has_value());
    assert(ingress.apply_committed().ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.append(sell).ack==execution::AckLevel::BusinessApplied);
    const auto applied=positions::PositionDeltaProjectionV1::rebuild(ingress);
    assert(applied && applied->source_fact_count()==2);
    assert(applied->source_sequence()==11);
    assert(applied->delta_lots(1,10,99)==2);
    assert(!applied->delta_lots(1,20,99).has_value());
  }
  {
    execution::ExecutionIngressJournal ingress(path,stream);
    assert(ingress.healthy());
    assert(ingress.append(buy).status==execution::IngressAppendStatus::Replay);
    const auto replay=positions::PositionDeltaProjectionV1::rebuild(ingress);
    assert(replay && replay->source_fact_count()==2);
    assert(replay->source_sequence()==11);
    assert(replay->delta_lots(1,10,99)==2);
    const auto detached=directory/"detached.wal";
    std::filesystem::rename(path,detached);
    std::filesystem::copy_file(detached,path);
    assert(!ingress.path_identity_matches());
    assert(!positions::PositionDeltaProjectionV1::rebuild(ingress));
    std::filesystem::remove(path);
    std::filesystem::rename(detached,path);
  }
  {
    execution::ExecutionIngressJournal first(path,stream);
    execution::ExecutionIngressJournal second(directory/"other.wal",
                                              {1,91,8,43});
    auto duplicate=buy;
    duplicate.envelope={3,1,8,91,20,800,700,1};
    assert(second.append(duplicate).ack==
           execution::AckLevel::BusinessApplied);
    std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
        sources{first,second};
    assert(!positions::PositionDeltaProjectionV1::rebuild(sources));
    sources={first,first};
    assert(!positions::PositionDeltaProjectionV1::rebuild(sources));
  }
  std::filesystem::remove_all(directory);
}
