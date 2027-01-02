#ifdef NDEBUG
#undef NDEBUG
#endif
#include "soak_schedule_v1.hpp"
#include "in_memory_execution_fixture.hpp"
#include "../applications/execution_projection/src/memory_business_internal.hpp"
#include "../applications/continuous_sim/placement_v1.hpp"
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <future>
#include <gtrader/execution_projection/memory_settlement_delivery_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>
#include <fcntl.h>
#include <sys/file.h>
#include <fstream>
#include <gtrader/execution_projection/memory_archive_relay_v1.hpp>
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <gtrader/execution/trade_report_message_v1.hpp>
#include <gtrader/gateway_sim/simulated_fill_v1.hpp>
#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>
#include <gtrader/strategy_sim/quote_message_v1.hpp>
#include <netinet/in.h>
#include <sys/socket.h>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/execution_projection/fenced_counter_v1.hpp>
#include <gtrader/execution_projection/system_config_v1.hpp>
#include <chrono>
#include <cerrno>
#include <sys/resource.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(__linux__)
#include <sched.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <semaphore>
#include <unistd.h>
#include <sys/wait.h>
#include <poll.h>
#include <csignal>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t fail_allocation_at_least;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}
namespace {
using namespace gtrader;
using namespace execution_projection;
using namespace std::chrono_literals;
using Group=MemoryBusinessGroupV1;
using Delivery=MemorySettlementDeliveryV1;
using Step=BusinessStepV1;
using Kind=MemoryRouteKindV1;
using Fact=MemoryRouteFactV1;
using Side=contracts::Side;
using Path=std::filesystem::path;

void archive_wait_budget() {
  using runtime::detail::archive_wait_v1;
  constexpr auto batch=static_cast<unsigned>(runtime::ArchiveBatchV1::Standard);
  // Empty triggers a commit. Its sync can consume part or all of the wait
  // budget, and the owner can publish the next batch before that sync ends.
  assert(archive_wait_v1(0us,0,false)==2ms);
  assert(archive_wait_v1(500us,batch-1,false)==1500us);
  assert(archive_wait_v1(2ms,1,false)==0us);
  assert(archive_wait_v1(300ms,0,false)==0us);
  assert(archive_wait_v1(50us,batch,false)==0us);
  assert(archive_wait_v1(50us,batch+1,false)==0us);
  assert(archive_wait_v1(0us,0,true)==0us);
}

void compacted_history_masks() {
  using Rows=business::HistoryRows;
  constexpr auto n=Rows::block_size;
  Rows rows;
  rows.reserve(3*n+1);
  // Two masks per row are transient and shared across consecutive blocks.
  const auto bound=(4*n+1)*sizeof(business::Row)+4*Rows::metadata+2*n*sizeof(business::U);
  assert(rows.retained_bound()==bound);
  const auto sample=[](std::size_t i) {
    business::Row r{};
    if (i<n) {
      r.input.fill(UINT64_MAX);
      r.result.fill(UINT64_MAX);
    } else if (i<2*n) {
      r.input[i%48]=UINT64_MAX-i;
      r.result[47-i%48]=i+1;
    }
    return r;
  };
  for (std::size_t i=0;i<3*n+1;++i)
    assert(rows.append([&](business::Row& r) { r=sample(i); return true; }));
  rows.retire(2*n-1);
  assert(!rows.reclaimed()); // Dense first block, incomplete confirmation of the second.
  rows.retire(3*n+1);
  assert(rows.reclaimed() && rows.retained_bound()+rows.reclaimed()==bound);
  for (std::size_t i=0;i<3*n+1;++i) assert(rows[i]==sample(i));
}

void unpublished_rows() {
  business::HistoryRows rows;
  constexpr auto block=business::HistoryRows::block_size;
  rows.prefetch_next(2); // No storage yet.
  rows.reserve(block+2);
  const business::Row blank{};
  const auto append=[&](std::size_t n) {
    assert(rows.append([&](business::Row& row) {
      assert(rows.size()==n && row==blank);
      row.input[0]=n+1;
      row.result.back()=n+2;
      return true;
    }));
    assert(rows.size()==n+1 && rows.back().result.back()==n+2);
  };
  rows.prefetch_next(SIZE_MAX); // No initialized rows yet.
  append(0); // Cold path without any idle time.
  for (std::size_t i=1;i<block;++i) {
    rows.warm_next(3);
    rows.warm_next(3);
    rows.prefetch_next(2); // Last pair spans two separately allocated blocks.
    append(i);
  }
  rows.retire(block);
  rows.prefetch_next(0);
  rows.prefetch_next(SIZE_MAX); // Clip to the two warmed rows after retirement.
  assert(rows.reclaimed() && rows[0].input[0]==1);
  assert(rows.retained_bound(true)+2*sizeof(business::Row)==rows.retained_bound());
  assert(!rows.append([&](business::Row& row) {
    row.input.front()=row.input.back()=123;
    row.result.front()=row.result.back()=456;
    return false;
  }));
  rows.prefetch_next(SIZE_MAX); // Rejection invalidated both touched endpoints.
  assert(rows.size()==block && rows.back().input.front()==block);
  append(block);
  assert(rows.retained_bound(true)==rows.retained_bound() && rows[0].input[0]==1);
  rows.warm_next(3); // Capacity ends inside this block.
  rows.prefetch_next(2);
  append(block+1);
  rows.prefetch_next(2);
  assert(!rows.append([](business::Row&) { return true; }));
  assert(rows.size()==block+2 && rows[block].input.back()==0);
  business::HistoryRows closed;
  closed.reserve(2);
  closed.warm_next(2);
  closed.freeze();
  closed.warm_next(1);
  closed.prefetch_next(SIZE_MAX); // The unused block has been released.
  assert(closed.empty() && !closed.append([](business::Row&) { return true; }));
}

BusinessGroupConfigV1 config() {
  test::MemoryFixture f;
  BusinessPartitionV1 a{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      f.strategy,f.reference,902,1,802,86,8,91,43,4,{}};
  a.strategy.lots=8;
  auto b=a;
  b.scope.account_id=b.strategy.account=b.reference.book.account_id=20;
  b.scope.partition_key=8;
  b.strategy.intent_id_base=200;
  b.strategy.side=Side::Sell;
  b.strategy.threshold_ticks=98;
  b.strategy.lots=4;
  ++b.order;
  ++b.reservation;
  ++b.plan;
  return {{1,99,7,11},{a,b},{5,{{1,10,20,7,99}}},{7,99,99,11,5},95,12,32};
}

constexpr InternalPairV1 pair{95,12,1,5,11,4,99,{902,802,700,200,100,802},{903,803,701,201,201,803}};

std::array<int,2> connected_trade_sockets(std::string_view transport) {
  std::array<int,2> endpoints{};
  if (transport=="unix") {
    assert(::socketpair(AF_UNIX,SOCK_STREAM,0,endpoints.data())==0);
    return endpoints;
  }
  assert(transport=="tcp");
  const int listener=::socket(AF_INET,SOCK_STREAM,0);
  assert(listener>=0);
  sockaddr_in address{};
  address.sin_family=AF_INET;
  address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  assert(::bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0);
  socklen_t length=sizeof(address);
  assert(::getsockname(listener,reinterpret_cast<sockaddr*>(&address),&length)==0);
  assert(::listen(listener,1)==0);
  endpoints[0]=::socket(AF_INET,SOCK_STREAM,0);
  assert(endpoints[0]>=0 && ::connect(endpoints[0],
      reinterpret_cast<const sockaddr*>(&address),length)==0);
  endpoints[1]=::accept(listener,nullptr,nullptr);
  assert(endpoints[1]>=0 && ::close(listener)==0);
  return endpoints;
}

// The simulator transports the immutable plan to a child. Its response
// travels through the same framed ports as an independent report producer.
void transport(const Path& dir,std::string_view mode) {
  using Status=runtime::StreamMessageStatusV1;
  const auto c=config();
  const auto& scope=c.partitions.front().scope;
  const bool auth=mode=="authenticated-tcp";
  const auto sockets=connected_trade_sockets(auth ? "tcp" : mode);
  runtime::TcpAuthSourceV1 source{1,7,90,42,execution::kTradeReportMessageKindV1,{}};
  source.key.fill(0x69); // isolated simulation fixture
  const auto deadline=std::chrono::steady_clock::now()+10s;
  int plans[2]{};
  assert(::pipe(plans)==0);
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ::close(plans[1]);
    ::close(sockets[1]);
    ems::RoutePlanV1 plan{};
    static_assert(std::is_trivially_copyable_v<ems::RoutePlanV1>);
    assert(::read(plans[0],&plan,sizeof plan)==sizeof plan);
    const auto fill=gateway_sim::simulated_fill_v1(plan,{1,90,7,42},2,702,501,31,2,99);
    assert(fill);
    const auto send=[&](auto& port) {
      std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> body{};
      for (auto epoch:{43,42,42}) {
        auto frame=execution::encode_trade_report_message_v1(*fill,epoch,body);
        assert(frame && port.queue_send(*frame)==Status::Queued);
        for (;;) {
          const auto result=port.poll_send();
          if (result==Status::Sent) break;
          assert((result==Status::Pending || result==Status::WouldBlock) &&
                 std::chrono::steady_clock::now()<deadline);
          std::this_thread::yield();
        }
      }
    };
    if (auth) {
      auto session=runtime::authenticate_tcp_client_v1(sockets[0],source,deadline);
      assert(session);
      runtime::AuthenticatedTcpSenderV1 sender(std::move(session));
      send(sender);
    } else {
      runtime::StreamMessagePortV1 sender(sockets[0]);
      send(sender);
    }
    _exit(0);
  }
  ::close(plans[0]);
  ::close(sockets[0]);
  const auto archive=dir/mode;
  auto owner=Group::start(c,archive);
  std::array<std::uint8_t,strategy_sim::kQuoteMessagePayloadSizeV1> input{};
  auto book=test::MemoryFixture{}.quote(1);
  ++book.source.epoch;
  auto stale=strategy_sim::encode_quote_message_v1(1,book,105,input);
  assert(owner && stale && owner->ingest(0,scope,*stale,105)==Step::Refused);
  --book.source.epoch;
  auto quote=strategy_sim::encode_quote_message_v1(1,book,105,input);
  assert(owner && quote && owner->ingest(0,scope,*quote,105)==Step::Reserved);
  Fact out{};
  assert(owner->submit(0,106,out)==Step::Submitted);
  const auto release_sender=[&] {
    assert(::write(plans[1],&out.plan,sizeof out.plan)==sizeof out.plan);
    ::close(plans[1]);
  };
  const auto receive=[&](auto& port) {
    for (auto expected:{Step::Refused,Step::Reported,Step::Replay}) {
      for (;;) {
        auto frame=port.poll_receive();
        if (frame.status==Status::Message) {
          auto wrong=frame.message;
          ++wrong.envelope.causation_id;
          {
            runtime::HotPathIoScopeV1 hot;
            assert(owner->ingest(0,scope,wrong,107)==Step::Refused);
            assert(owner->ingest(0,scope,frame.message,107)==expected);
          }
          assert(port.release_received());
          break;
        }
        const bool pending=frame.status==Status::Pending || frame.status==Status::WouldBlock;
        const bool in_time=std::chrono::steady_clock::now()<deadline;
        if (!pending || !in_time)
          std::fprintf(stderr,"transport=%.*s receive_status=%u expected_step=%u in_time=%d errno=%d\n",
              int(mode.size()),mode.data(),unsigned(frame.status),unsigned(expected),in_time,errno);
        assert(pending && in_time);
        std::this_thread::yield();
      }
    }
  };
  if (auth) {
    release_sender(); // The peer waits for the handshake before sending.
    auto session=runtime::authenticate_tcp_server_v1(sockets[1],source,deadline);
    assert(session);
    runtime::AuthenticatedTcpReceiverV1 receiver(std::move(session));
    receive(receiver);
  } else {
    // On macOS getpeername on a UNIX stream fails after the last peer
    // closes, even when all frames remain readable. Adopt before dispatch.
    runtime::StreamMessagePortV1 receiver(sockets[1]);
    assert(receiver.valid());
    release_sender();
    receive(receiver);
  }
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
  auto b=owner->balance(0);
  auto seal=owner->finish();
  assert(b && b->position==2 && b->notional_ticks==198 && b->reserved==6 && seal);
  owner=Group::reopen(c,archive,*seal,archive.string()+".copy");
  assert(owner && owner->balance(0)==b && owner->finish());
}

struct Stall {
  std::binary_semaphore reached{0},go{0};
  bool first=true;
  std::chrono::seconds timeout{15};
  static int sync(void* p,int fd) noexcept {
    auto& s=*static_cast<Stall*>(p);
    if (s.first) {
      s.first=false;
      s.reached.release();
      assert(s.go.try_acquire_for(s.timeout));
    }
    return ::fsync(fd);
  }
};

// Hold one writer on its pins. Check the actual byte boundary of every
// sync, including the short tail and the last batch before an I/O failure.
void local_drain(const Path& dir,bool coalesce,bool fail,bool primary_gate=false,bool transport=false) {
  assert(std::filesystem::create_directory(dir));
  auto c=config();
  c.coalesce_archive=coalesce;
  constexpr unsigned orders=257; // 514 rows: two retired batches plus two.
  c.active_slots=orders;
  c.partitions.resize(1);
  c.partitions[0].strategy.max_sequence=orders;
  c.partitions[0].limit=orders*8;
  struct Gate {
    Stall stall;
    bool fail{};
    unsigned calls{};
    std::array<off_t,10> ends{};
    bool partial{};
    static ssize_t write(void* raw,int fd,const std::uint8_t* data,std::size_t n) noexcept {
      auto& g=*static_cast<Gate*>(raw);
      if (g.fail && g.calls==1) {
        if (g.partial) { errno=ENOSPC; return -1; }
        g.partial=true;
        return ::write(fd,data,9);
      }
      return ::write(fd,data,n);
    }
    static int sync(void* raw,int fd) noexcept {
      auto& g=*static_cast<Gate*>(raw);
      assert(g.calls<g.ends.size());
      g.ends[g.calls]=::lseek(fd,0,SEEK_CUR);
      if (++g.calls==2 && g.fail) { errno=EIO; return -1; }
      return Stall::sync(&g.stall,fd);
    }
  } gate;
  gate.fail=fail;
  const runtime::JournalCommitIoV1 gated{&gate,transport ? Gate::write : nullptr,Gate::sync},plain{};
  auto group=Group::start(c,dir/"primary",primary_gate ? gated : plain);
  assert(group && group->start_replica(dir/"mirror",primary_gate ? plain : gated));
  assert(gate.stall.reached.try_acquire_for(10s));
  for (std::uint64_t i=1;i<=orders;++i) {
    Fact pending{};
    const auto now=104+i;
    assert(group->quote(0,test::MemoryFixture{}.quote(i),now,now)==Step::Reserved);
    const auto lane=group->order_lane(0,i-1);
    assert(lane && group->submit(*lane,now+1,pending)==Step::Submitted);
  }
  assert(group->request_archive_stop());
  const auto progress=[&] {
    return primary_gate ? std::optional{group->archive_progress()} : group->replica_progress();
  };
  const auto before=progress();
  assert(before && before->queued==2*orders && !before->local.confirmed);
  gate.stall.go.release();
  const auto primary=group->finish();
  const auto mirror=group->finish_replica();
  const auto after=progress();
  constexpr auto frame=runtime::owner_frame_header_and_trailer_v1+8*business::Codec::width;
  const auto batch=coalesce && !transport ? 256U : 64U;
  assert(after && gate.calls==(fail ? (transport ? 1U : 2U) : 1+(2*orders+batch-1)/batch));
  for (unsigned i=0;i<gate.calls;++i)
    assert(gate.ends[i]==off_t((before->in_flight+std::min(i*batch,2*orders))*frame));
  const auto file=dir/(primary_gate ? "primary" : "mirror");
  if (fail) {
    assert(primary_gate ? mirror : primary);
    assert(!(primary_gate ? primary : mirror) && !after->local.verified && after->local.confirmed==before->in_flight &&
           after->in_flight==batch && after->queued==2*orders-batch);
    if (transport)
      assert(gate.partial && std::filesystem::file_size(file)==before->in_flight*frame+9);
  } else {
    assert(primary && mirror && mirror->file.crc32==primary->file.crc32 &&
           mirror->cut.attempted==primary->cut.attempted &&
           after->local.verified==before->published && after->local.confirmed==before->published);
    const auto& seal=primary_gate ? *primary : *mirror;
    assert(seal.file.length==before->published*frame);
    auto replay=Group::Replay::open(c,file,seal);
    assert(replay);
    replay->advance(UINT64_MAX);
    assert(replay->complete() && !replay->difference());
    std::filesystem::resize_file(file,seal.file.length-1);
    assert(!Group::Replay::open(c,file,seal) && !Group::reopen(c,file,seal,dir/"missing-tail"));
    assert(!std::filesystem::exists(dir/"missing-tail"));
  }
}

void replay_drain_budget(const Path& dir) {
  using Replay=Group::Replay;
  auto c=config();
  c.active_slots=8;
  const auto path=dir/"fixed-batch";
  auto group=Group::start(c,path);
  assert(group && group->quote(0,test::MemoryFixture{}.quote(1),105,105)==Step::Reserved);
  const auto base=group->capacity(0)->planned_bytes;
  const auto seal=group->finish();
  assert(seal);
  group.reset();
  auto fixed=Replay::open(c,path,*seal);
  assert(fixed);
  const auto history=fixed->source_history_bytes();
  fixed.reset();

  // A fixed-batch archive has the same identity under the local drain policy.
  // The two live buffers must still fit when no cursor is present.
  c.coalesce_archive=true;
  const auto writer=base+512*(runtime::owner_frame_header_and_trailer_v1+8*business::Codec::width);
  c.memory_budget_bytes=writer-1;
  assert(!Group::reopen(c,path,*seal,dir/"short-writer"));
  assert(!std::filesystem::exists(dir/"short-writer"));
  c.memory_budget_bytes=writer;
  auto reports=Group::reopen(c,path,*seal,dir/"exact-writer");
  assert(reports && reports->capacity(0)->planned_bytes==writer && reports->finish());
  reports.reset();

  const auto read=base+history+640*seal->cut.attempted;
  assert(writer<read && read<writer+history);
  c.memory_budget_bytes=read-1;
  Replay::BudgetPool pool(read);
  assert(!Replay::open(c,path,*seal,&pool) && pool.available()==read);
  c.memory_budget_bytes=read;
  auto image=Replay::open(c,path,*seal,&pool);
  assert(image && !pool.available());
  image->advance(UINT64_MAX);
  auto other=c;
  other.coalesce_archive=false;
  assert(image->can_resume(c) && !image->can_resume(other));
  reports=Replay::resume_reports(std::move(image),path,*seal,dir/"resumed");
  assert(reports && reports->finish() && !pool.available());
  reports.reset();
  assert(pool.available()==read);

  // A settlement consumer can keep the source alive beyond cursor destruction.
  // At the handoff, charge that history together with both writer buffers.
  for (const bool enough:{false,true}) {
    c.memory_budget_bytes=writer+history-(enough ? 0 : 1);
    Replay::BudgetPool shared(c.memory_budget_bytes);
    image=Replay::open(c,path,*seal,&shared);
    assert(image);
    image->advance(UINT64_MAX);
    assert(image->complete() && !image->difference());
    auto prefix=image->verified_prefix();
    const auto next=dir/(enough ? "with-prefix" : "short-prefix");
    reports=Replay::resume_reports(std::move(image),path,*seal,next);
    assert(bool(reports)==enough);
    if (reports) assert(reports->finish());
    assert(std::filesystem::exists(next)==enough);
    reports.reset();
    assert(!shared.available());
    prefix={};
    assert(shared.available()==c.memory_budget_bytes);
  }
}

void immutable_copy_batch(const Path& dir) {
  auto c=config();
  c.active_slots=64;
  c.partitions[0].limit=64*8;
  auto group=Group::start(c,dir/"immutable-source");
  assert(group);
  for (std::uint64_t i=1;i<=64;++i) {
    Fact pending{};
    const auto now=104+i;
    assert(group->quote(0,test::MemoryFixture{}.quote(i),now,now)==Step::Reserved);
    const auto lane=group->order_lane(0,i-1);
    assert(lane && group->submit(*lane,now+1,pending)==Step::Submitted);
  }
  const auto path=dir/"immutable-copy";
  unsigned syncs=0;
  const auto sync=[](void* ctx,int fd) noexcept {
    ++*static_cast<unsigned*>(ctx);
    return ::fsync(fd);
  };
  const auto seal=std::async(std::launch::async,[&] {
    return group->copy_prefix(path,{&syncs,nullptr,sync});
  }).get();
  assert(seal && seal->cut.attempted>128 && seal->cut.attempted<=512);
  assert(syncs==1);
  auto copy=Group::Replay::open(c,path,*seal);
  assert(copy);
  copy->advance(UINT64_MAX);
  assert(copy->complete() && !copy->difference());
  const auto primary=group->finish();
  assert(primary && primary->cut.attempted==seal->cut.attempted);
  std::ifstream a(path,std::ios::binary),b(dir/"immutable-source",std::ios::binary);
  using It=std::istreambuf_iterator<char>;
  assert(a && b && std::equal(It(a),It{},It(b),It{}));
}

void live_prefix(const Path& dir) {
  auto c=config();
  c.active_slots=2;
  c.partitions.resize(1);
  const auto& scope=c.partitions.front().scope;
  Stall primary,copy;
  auto owner=Group::start(c,dir/"prefix-primary",{&primary,nullptr,Stall::sync});
  assert(owner && primary.reached.try_acquire_for(10s));
  assert(!owner->copy_prefix(dir/"owner-copy"));
  std::thread empty([&] { assert(!owner->copy_prefix(dir/"empty-copy")); });
  empty.join();
  assert(!std::filesystem::exists(dir/"empty-copy"));
  Fact submit{};
  assert(owner->quote(0,test::MemoryFixture{}.quote(1),105,105)==Step::Reserved);
  assert(owner->submit(0,106,submit)==Step::Submitted);
  const auto published=owner->archive_progress().published;
  std::optional<runtime::ReplaySealV1> prefix;
  std::thread coordinator([&] {
    {
      runtime::HotPathIoScopeV1 hot;
      assert(!owner->copy_prefix(dir/"hot-copy"));
    }
    prefix=owner->copy_prefix(dir/"live-copy",{&copy,nullptr,Stall::sync});
  });
  assert(copy.reached.try_acquire_for(10s));
  std::thread duplicate([&] { assert(!owner->copy_prefix(dir/"duplicate-copy")); });
  duplicate.join();
  Fact fill{0,Kind::Fill,submit.plan,1,2,702,501,0,2,99};
  assert(owner->report(0,scope,fill,107)==Step::Reported &&
         owner->account_reserved(10)==6 && owner->archive_progress().published==published+1);
  assert(!owner->archive_progress().local.confirmed);
  copy.go.release();
  coordinator.join();
  assert(prefix && prefix->cut.attempted==published);
  auto snapshot=Group::Replay::open(c,dir/"live-copy",*prefix);
  assert(snapshot);
  snapshot->advance(UINT64_MAX);
  assert(snapshot->complete() && snapshot->current()->primary->account_reserved==8);
  auto failure=[](void*,int) noexcept -> int { errno=ENOSPC; return -1; };
  std::optional<runtime::ReplaySealV1> newer;
  std::thread next([&] {
    assert(!owner->copy_prefix(dir/"live-copy"));
    assert(!owner->copy_prefix(dir/"lost-prefix",{nullptr,nullptr,failure}));
    newer=owner->copy_prefix(dir/"next-copy");
  });
  next.join();
  assert(newer && newer->cut.attempted==published+1);
  Fact cancel{};
  assert(owner->cancel(0,950,108,cancel)==Step::CancelRequested);
  primary.go.release();
  auto complete=owner->finish();
  assert(complete && complete->cut.attempted==published+2);
  // Check the archived request words independently of the business replay.
  // Neither the quote nor the incoming fill may carry an outbound request.
  const auto rows=runtime::load_owner_archive_v1<business::Input,business::Result>(
      dir/"prefix-primary",complete->manifest,*complete,business::Codec{});
  assert(rows && rows->size()>=4 && submit.kind==Kind::Submit && cancel.kind==Kind::CancelRequest);
  const auto check_request=[&](std::size_t i,Step step,const MemoryRouteWordsV1& words) {
    const auto& result=(*rows)[rows->size()-4+i].expected;
    assert(result.front()==std::uint64_t(step));
    // One step and eleven balance words precede the single-lane request.
    assert(std::equal(words.begin(),words.end(),result.begin()+12));
  };
  check_request(0,Step::Reserved,{});
  check_request(1,Step::Submitted,memory_route_words_v1(submit));
  check_request(2,Step::Reported,{});
  check_request(3,Step::CancelRequested,memory_route_words_v1(cancel));
  auto reader=Group::Replay::resume_reports(std::move(snapshot),dir/"prefix-primary",
                                           *complete,dir/"from-live");
  Fact retry{};
  assert(reader && reader->balance(0)->cancel_id==950 && reader->account_reserved(10)==6 &&
         reader->report(0,scope,fill,109)==Step::Replay &&
         reader->submit(0,110,retry)==Step::Replay && retry==Fact{} && reader->finish());
  assert(Group::Replay::open(c,dir/"live-copy",*prefix));
}

void verify_mixed_receipt(const Path& dir,Group::Replay& replay,
                          const Group::Replay::Reconciliation& closing,
                          std::span<FencedCounterV1* const> endpoints);

void scenario(const Path& dir) {
  auto c=config();
  test::MemoryFixture fixture;
  const auto q=fixture.quote(1);
  const auto& scope=c.partitions.front().scope;
  c.coalesce_archive=true;
  Stall stall;
  auto group=Group::start(c,dir/"group",{&stall,nullptr,Stall::sync});
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  assert(stall.reached.try_acquire_for(10s));
  Fact request{},output{};
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  {
    runtime::HotPathIoScopeV1 hot;
    assert(group->quote(1,q,105,105)==Step::Reserved);
    auto wrong=pair;
    ++wrong.sell.token;
    assert(group->confirm(0,1,wrong,105)==Step::Refused);
    assert(group->balance(0)->reserved==8 && group->balance(1)->reserved==4);
    assert(group->confirm(0,1,pair,106)==Step::Matched);
    assert(group->confirm(0,1,pair,106)==Step::Replay);
    assert(group->balance(0)->position==4 && group->balance(1)->position==-4);
    assert(group->submit(1,106,output)==Step::Refused && output==Fact{});
    assert(group->submit(0,106,request)==Step::Submitted && request.lots==4);
    assert(group->submit(0,106,output)==Step::Replay && output==Fact{});
    assert(!group->finish() && !group->checkpoint());
  }
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  const auto blocked=group->archive_progress();
  assert(!blocked.local.confirmed && !blocked.local.verified && blocked.published>4 &&
         !group->archive_diagnostic());
  stall.go.release();
  const auto cut=group->checkpoint();
  const auto prefix=group->finish();
  assert(cut && prefix && prefix->cut.attempted>4);
  const auto drained=group->archive_progress();
  assert(drained.published==blocked.published && drained.local.confirmed==drained.published &&
         drained.local.verified==prefix->cut.attempted &&
         group->archive_diagnostic()->confirmed_through==drained.published);
  group.reset();
  auto wrong=c;
  ++wrong.partitions[1].scope.epoch;
  assert(!Group::recover(wrong,*cut,dir/"group",*prefix,dir/"wrong"));
  assert(!std::filesystem::exists(dir/"wrong"));
  for (const auto name:{"reader1","reader2"}) {
    auto reader=Group::reopen(c,dir/"group",*prefix,dir/name);
    output=request;
    assert(reader && reader->cancel(0,950,107,output)==Step::Refused && output==Fact{});
    assert(!reader->checkpoint() && reader->finish());
  }
  assert(!Group::recover(c,*cut,dir/"group",*prefix,{}));
  group=Group::recover(c,*cut,dir/"group",*prefix,dir/"continued");
  assert(group && group->balance(0)->reserved==4 && group->balance(1)->reserved==0);
  // Unknown external result survives restart. Neither replay nor retry sends it.
  assert(!Group::recover(c,*cut,dir/"group",*prefix,dir/"duplicate"));
  assert(group->submit(0,107,output)==Step::Replay && output==Fact{});
  auto p=request.plan;
  Fact accepted{0,Kind::Accepted,p,1,2,701};
  Fact fill{0,Kind::Fill,p,1,3,702,501,0,2,99};
  Fact cancelled{0,Kind::Cancelled,p,1,4,703,0,950,2};
  Fact late{0,Kind::Fill,p,1,5,704,502,0,1,98};
  execution::ExecutionCorrectionV2 replace{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,
      execution::CorrectionKindV2::Replace,{1,91,7,43,901},{1,90,7,42,702},
      contracts::ReplacementTradeV2{10,99,Side::Buy,902,1,1,97}};
  auto reverse=replace;
  reverse.source_key.event_id=reverse.source_event_id=902;
  reverse.correction_id=1002;
  reverse.producer_sequence=reverse.revision=2;
  reverse.predecessor_revision=1;
  reverse.kind=execution::CorrectionKindV2::Reverse;
  reverse.replacement.reset();
  test::count_owner_allocations=true;
  assert(group->report(0,c.partitions[1].scope,accepted,108)==Step::Refused);
  assert(group->report(0,scope,accepted,108)==Step::Reported);
  assert(group->report(0,scope,fill,109)==Step::Reported);
  assert(group->report(0,scope,fill,109)==Step::Replay);
  assert(group->revoke(0,110)==Step::Revoked);
  assert(group->cancel(0,950,110,output)==Step::CancelRequested && output.plan==p);
  const auto cancel_request=output;
  assert(group->cancel(0,950,110,output)==Step::Replay && output==Fact{});
  assert(group->report(0,scope,cancelled,111)==Step::Reported);
  assert(group->balance(0)->reserved==2);
  assert(group->close_day(20241129,112)==Step::DayClosed);
  assert(group->report(0,scope,late,113)==Step::Reported);
  // A late fill consumes one cancelled lot. Read the current reservation
  // and execution together before a correction can change either again.
  const auto after_late=group->balance(0);
  assert(after_late && after_late->position==7 && after_late->reserved==1 &&
         after_late->internal==4 && after_late->external==3 && after_late->cancelled);
  assert(group->correct(0,replace,114)==Step::Corrected);
  auto before=group->balance(0);
  assert(before && before->position==6 && before->reserved==2 && before->notional_ticks==591);
  assert(group->correct(0,reverse,115)==Step::Corrected);
  assert(group->correct(0,replace,115)==Step::Replay);
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(!std::async(std::launch::async,[&] { return group->balance(0); }).get());
  assert(after_late->position==7 && after_late->reserved==1);
  const auto end=group->balance(0);
  assert(end && end->position==5 && end->reserved==3 && end->external==1 &&
      end->internal==4 && end->notional_ticks==494 && end->cancelled && end->revoked);
  const auto full=group->checkpoint();
  const auto complete=group->finish();
  assert(full && complete && complete->cut.attempted==prefix->cut.attempted+9);
  group.reset();
  // Rebuild through the common owner clock without creating a gateway or a writer.
  assert(!Group::Replay::open(wrong,dir/"continued",*complete));
  assert(!Group::Replay::open(c,dir/"continued",*prefix));
  auto replay=Group::Replay::open(c,dir/"continued",*complete);
  assert(replay && !replay->current() && !replay->settlement_lines());
  replay->advance(1000,0);
  assert(!replay->current());
  const auto first=replay->step();
  assert(first && first->step==Step::Reserved && first->primary->account_reserved==8);
  Group::Replay::Funding terms{c.group,10,c.partitions[0].reference.currency,10000,100,2};
  assert((replay->funds(terms)==Group::Replay::Cash{first->archive_ordinal,0,8,10000,9184,0,800,0,16}));
  assert(replay->warm_to(3));
  const auto match=replay->step();
  assert(match && match->step==Step::Matched && match->primary && match->peer &&
      match->primary->balance.position==4 && match->peer->balance.position==-4 &&
      match->primary->balance.notional_ticks==396 && match->peer->balance.notional_ticks==396);
  assert((replay->funds(terms)==Group::Replay::Cash{match->archive_ordinal,4,4,9992,9184,400,400,8,8}));
  terms.account=20;
  assert((replay->funds(terms)==Group::Replay::Cash{match->archive_ordinal,4,0,9992,9592,400,0,8,0}));
  terms.account=10;
  replay->advance(7);
  const auto close=replay->current();
  assert(close && close->step==Step::DayClosed && !close->primary &&
      close->trading_day==20241129 && close->owner_ns==112);
  const auto after_close=replay->step();
  assert(after_close && after_close->step==Step::Reported &&
      after_close->primary->instrument_position==7 && after_close->primary->order==902);
  replay->advance(5,2);
  const auto final=replay->current();
  assert(final && final->step==Step::Corrected && final->primary->balance==*end &&
      final->archive_ordinal==complete->cut.attempted && final->primary->available_lots==5 &&
      replay->complete() && !replay->difference() && !replay->step());
  assert((replay->funds(terms)==Group::Replay::Cash{final->archive_ordinal,5,3,9990,9184,500,300,10,6}));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!replay->settlement_lines());
  }
  const auto lines=replay->settlement_lines();
  assert(lines && lines->size()==4);
  // The receiver sees only the four-lot residual, not the internal pair
  // or accounting corrections. The idle seller also needs a fenced cut.
  FencedCounterV1 buyer(scope,8,2,16),seller(c.partitions[1].scope,8,2,16);
  const auto active=buyer.activate(*buyer.cut(),1,0,1);
  const auto idle=seller.activate(*seller.cut(),1,0,1);
  using Dispatch=CounterDispatchV1;
  assert(active && idle &&
         buyer.try_command(*active,1,scope,request,{100,101,105,10},106)==Dispatch::Applied);
  for (const auto& fact:{accepted,fill})
    assert(buyer.try_report(scope,fact)==Dispatch::Applied);
  assert(buyer.try_command(*active,1,scope,cancel_request,{},110)==Dispatch::Applied);
  for (const auto& fact:{cancelled,late})
    assert(buyer.try_report(scope,fact)==Dispatch::Applied);
  assert(buyer.revoke(*active) && seller.revoke(*idle));
  const auto left=buyer.history(),right=seller.history();
  assert(left && right && left->cut.position==3 && !right->cut.orders);
  std::array histories{*left,*right};
  std::array endpoints{&buyer,&seller};
  using Replay=Group::Replay;
  const auto ordinal=complete->cut.attempted;
  auto other=terms;
  other.account=20;
  std::array accounts{
      Replay::AccountCut{terms,{ordinal,5,3,9990,9184,500,300,10,6},5},
      Replay::AccountCut{other,{ordinal,4,0,9992,9592,400,0,8,0},8}};
  std::array positions{Replay::PositionCut{10,7,99,5},Replay::PositionCut{20,7,99,-4}};
  std::array orders{
      Replay::OrderCut{10,7,99,902,802,100,{4,1,3,494,950,5,true,true,true,false,true,0}},
      Replay::OrderCut{20,7,99,903,803,201,{4,0,0,396,0,-4,false,false,false,false,false,0}}};
  Replay::Reconciliation closing{*complete,c.group.generation,20241129,
      accounts,positions,orders,histories};
  const auto prepare_mixed=[&] {
    return Delivery::prepare(*replay,18,1,dir/"continued",closing,endpoints);
  };
  assert(replay->reconcile(closing).complete);
  // The online evidence above includes an internal match, late reports and
  // two revisions across a day boundary. Reproduce the same first mismatch
  // after stepping the owner clock and after independent full-speed replay.
  {
    auto full_speed=Replay::open(c,dir/"continued",*complete);
    assert(full_speed);
    full_speed->advance(UINT64_MAX);
    assert(full_speed->reconcile(closing).complete);
    const auto currency=accounts[0].terms.currency;
    ++accounts[0].cash.available;
    for (auto& account:accounts) {
      const auto saved=account.terms.currency;
      for (const auto precision:{false,true}) {
        if (precision) ++account.terms.currency.minor_units;
        else account.terms.currency.code=currency.code=="EUR" ? "USD" : "EUR";
        assert(account.terms.currency.valid());
        const auto bad=replay->reconcile(closing);
        assert(!bad.complete && bad.first.field=="funds.currency" &&
               bad.first.account==account.terms.account &&
               bad.first.evidence.empty() && bad.first.replay.empty());
        account.terms.currency=saved;
      }
    }
    --accounts[0].cash.available;
    positions[1].lots=-5;
    ++orders[1].balance.reserved;
    for (const auto* image:{replay.get(),full_speed.get()}) {
      const auto mismatch=image->reconcile(closing);
      const auto& diff=mismatch.first;
      assert(!mismatch.complete && diff && diff.source.scope==c.group &&
          diff.source.attempted==ordinal && !diff.ordinal && diff.day==20241129 &&
          diff.field=="position.lots" && diff.account==20 && diff.venue==7 && diff.instrument==99 &&
          !diff.order && diff.evidence=="-5" && diff.replay=="-4");
    }
    positions[1].lots=-4;
    const auto order=replay->reconcile(closing).first;
    assert(order.field=="order.reserved" && order.order==903 && order.account==20 &&
           order.evidence=="1" && order.replay=="0");
    --orders[1].balance.reserved;
    assert(!replay->reconcile(closing).first);
  }
  verify_mixed_receipt(dir,*replay,closing,endpoints);
  positions[0].lots=3;
  assert(!prepare_mixed());
  positions[0].lots=5;
  ++accounts[0].cash.commission;
  assert(!prepare_mixed());
  --accounts[0].cash.commission;
  ++orders[1].intent;
  assert(!prepare_mixed());

  const auto& buy=lines->at(0);
  const auto& sell=lines->at(1);
  assert(buy.original.execution_id==700 && sell.original.execution_id==701 &&
         buy.original.venue_session_id==c.internal_session &&
         sell.original.venue_session_id==c.internal_session &&
         buy.original.account_id==10 && sell.original.account_id==20 &&
         buy.source_epoch==pair.epoch && sell.source_epoch==pair.epoch &&
         buy.effective_lots==4 && sell.effective_lots==4 &&
         buy.effective_price_ticks==99 && sell.effective_price_ticks==99);
  const auto& reversed=lines->at(2);
  assert(reversed.original.execution_id==501 && reversed.original.quantity_lots==2 &&
         reversed.original.price_ticks==99 && reversed.source_epoch==scope.epoch &&
         reversed.correction && reversed.correction->tie()==reverse.tie() &&
         !reversed.effective_price_ticks && reversed.effective_lots==0);
  const auto& late_line=lines->at(3);
  assert(late_line.original.execution_id==502 && late_line.effective_price_ticks==98 &&
         late_line.effective_lots==1 && !late_line.correction);
  auto changed=late_line;
  assert(!settlement::apply_settlement_correction_v1(changed,replace));
  changed=reversed;
  changed.correction.reset();
  auto other_account=replace;
  ++other_account.replacement->account_id;
  assert(!settlement::apply_settlement_correction_v1(changed,other_account) &&
         !changed.correction && !settlement::apply_settlement_correction_v1(changed,reverse));
  assert(settlement::apply_settlement_correction_v1(changed,replace) &&
         changed.effective_price_ticks==97 && changed.effective_lots==1 &&
         !settlement::apply_settlement_correction_v1(changed,replace));
  auto invalid=terms;
  invalid.currency.code="EUR";
  assert(!replay->funds(invalid));
  invalid=terms;
  invalid.margin_per_lot=UINT64_MAX;
  assert(!replay->funds(invalid));
  invalid=terms;
  ++invalid.group.generation;
  assert(!replay->funds(invalid));
  assert(!Group::Replay::resume_reports(std::move(replay),dir/"group",*prefix,dir/"short-tail"));
  auto snapshot=Group::Replay::open(c,dir/"group",*prefix);
  assert(snapshot && snapshot->step());
  assert(!Group::Replay::resume_reports(std::move(snapshot),dir/"continued",*complete,dir/"partial-snapshot"));
  snapshot=Group::Replay::open(c,dir/"group",*prefix);
  assert(snapshot);
  snapshot->advance(UINT64_MAX);
  auto resumed=Group::Replay::resume_reports(std::move(snapshot),dir/"continued",*complete,dir/"incremental");
  assert(resumed && resumed->balance(0)==end && resumed->balance(1)->position==-4 &&
      resumed->account_reserved(10)==3 && resumed->position(10,7,99)==5);
  assert(!resumed->checkpoint() && resumed->cancel(0,951,116,output)==Step::Refused && output==Fact{});
  assert(resumed->correct(0,reverse,116)==Step::Replay);
  const auto resumed_seal=resumed->finish();
  assert(resumed_seal && resumed_seal->cut.attempted==complete->cut.attempted &&
      resumed_seal->file.crc32==complete->file.crc32);
  group=Group::recover(c,*full,dir/"group",*prefix,dir/"repaired");
  assert(group && group->balance(0)==end && group->balance(1)->position==-4);
  assert(group->report(0,scope,late,116)==Step::Replay);
  assert(group->correct(0,reverse,116)==Step::Replay);
  assert(group->finish());
  // A shorter witness cannot certify the end of a longer archive.
  auto shorter=Group::start(c,dir/"shorter");
  assert(shorter && shorter->quote(0,q,105,105)==Step::Reserved);
  auto short_cut=shorter->checkpoint();
  assert(short_cut && shorter->finish());
  assert(!Group::recover(c,*short_cut,dir/"continued",*complete,dir/"ahead"));
  std::filesystem::resize_file(dir/"continued",complete->file.length-1);
  assert(!Group::reopen(c,dir/"continued",*complete,dir/"corrupt"));
  assert(!Group::Replay::open(c,dir/"continued",*complete));
}

void exclusive_accounts(const Path& dir) {
  auto c=config();
  c.active_slots=4;
  auto active=Group::start(c,dir/"exclusive");
  assert(active);
  auto competing=c;
  ++competing.group.partition;
  ++competing.group.generation;
  auto& p=competing.partitions.front();
  p.scope.account_id=p.strategy.account=p.reference.book.account_id=5;
  // Acquiring the first account must roll back if the second is busy.
  assert(!Group::start(competing,dir/"duplicate-account"));
  assert(!std::filesystem::exists(dir/"duplicate-account"));
  competing.partitions.resize(1);
  auto separate=Group::start(competing,dir/"disjoint");
  assert(separate && separate->finish());
  std::thread concurrent([&] {
    assert(!Group::start(c,dir/"duplicate-thread"));
  });
  concurrent.join();
  const auto q=test::MemoryFixture{}.quote(1);
  assert(active->quote(0,q,105,105)==Step::Reserved);
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    Fact command{};
    _exit(active->submit(0,106,command)==Step::Refused && command==Fact{} ? 0 : 1);
  }
  int code{};
  assert(::waitpid(child,&code,0)==child && WIFEXITED(code) && WEXITSTATUS(code)==0);
  Fact order{};
  assert(active->submit(0,106,order)==Step::Submitted);
  auto cut=active->checkpoint();
  auto seal=active->finish();
  assert(cut && seal);
  auto copy=*cut;
  cut.reset();
  active.reset();
  assert(!Group::start(c,dir/"between-owners"));
  assert(!Group::recover(c,copy,dir/"wrong-origin",*seal,dir/"bad-handoff"));
  assert(!Group::start(c,dir/"after-failed-handoff"));
  // Make the worker's private path copy the only large allocation in
  // this four-slot recovery. Fail before a filesystem call or thread launch.
  const Path source=dir/"exclusive";
  const Path target(std::string(8*1024*1024,'x'));
  const auto retry=copy;
  test::fail_allocation_at_least=target.native().size();
  auto failed=Group::recover(c,copy,source,*seal,target);
  assert(!test::fail_allocation_at_least && !failed);
  assert(!Group::start(c,dir/"after-launch-failure"));
  for (const auto& partition:c.partitions) {
    auto single=c;
    single.partitions={partition};
    assert(!Group::start(single,dir/"partial-after-launch-failure"));
  }
  auto handoff=Group::recover(c,retry,source,*seal,dir/"taken");
  assert(handoff && handoff->account_reserved(10)==8 && handoff->active_count()==1);
  assert(!Group::recover(c,copy,source,*seal,dir/"twice"));
  assert(!Group::start(c,dir/"duplicate-recovery"));
  auto reader=Group::reopen(c,dir/"exclusive",*seal,dir/"read-only-account");
  assert(reader && !reader->checkpoint() && reader->finish());
  assert(handoff->finish());
  auto former=Group::start(c,dir/"former-owner");
  assert(former && former->quote(0,test::MemoryFixture{}.quote(1),105,105)==Step::Reserved);
  assert(former->finish());
  auto newer=Group::start(c,dir/"newer-owner");
  assert(newer && !former->checkpoint());
  // Repeated stop/destruction of an older issuer cannot release its successor.
  assert(former->finish() && !Group::start(c,dir/"stale-release") && newer->finish());
  newer.reset();
  assert(!former->checkpoint());
  auto abandoned=Group::start(c,dir/"abandoned");
  assert(abandoned && abandoned->quote(0,test::MemoryFixture{}.quote(1),105,105)==Step::Reserved);
  auto final_cut=abandoned->checkpoint();
  assert(final_cut && abandoned->finish() && !Group::start(c,dir/"still-held"));
  final_cut.reset();
  auto fresh=Group::start(c,dir/"after-drop");
  assert(fresh && fresh->finish());
}

// A separate process verifies the actual prefix. Neither a local sync nor
// completion of the sender is an acknowledgement from the receiver.
void continuity_receipts(const Path& dir) {
  using Relay=MemoryArchiveRelayV1;
  using Session=ContinuousTradingV1;
  using Funding=Group::Replay::Funding;
  auto c=config();
  c.active_slots=64;
  for (bool acknowledge:{false,true}) {
    const auto prefix=dir/(acknowledge ? "acknowledged" : "unacknowledged");
    assert(std::filesystem::create_directory(prefix));
    const auto sockets=connected_trade_sockets("tcp");
    const auto reverse=connected_trade_sockets("tcp");
    runtime::TcpAuthSourceV1 source{c.group.tenant,c.group.partition,c.group.generation,
                                    c.group.revision,Relay::kind,{}};
    source.key.fill(0x71);
    auto ack=source;
    ack.kind=Relay::receipt_kind;
    ack.key.fill(0x72);
    const auto deadline=std::chrono::steady_clock::now()+15s;
    const auto child=::fork();
    assert(child>=0);
    if (!child) {
      ::close(sockets[0]);
      ::close(reverse[1]);
      auto session=runtime::authenticate_tcp_server_v1(sockets[1],source,deadline);
      assert(session);
      runtime::AuthenticatedTcpReceiverV1 receiver(std::move(session));
      auto back=runtime::authenticate_tcp_client_v1(reverse[0],ack,deadline);
      assert(back);
      runtime::AuthenticatedTcpSenderV1 response(std::move(back));
      auto snapshot=Relay::receive_snapshot(receiver,c,prefix/"received",1<<20,deadline,
                                             acknowledge ? &response : nullptr);
      assert(snapshot && snapshot->image->complete());
      ::_exit(0);
    }
    ::close(sockets[1]);
    ::close(reverse[0]);
    auto session=runtime::authenticate_tcp_client_v1(sockets[0],source,deadline);
    assert(session);
    runtime::AuthenticatedTcpSenderV1 sender(std::move(session));
    auto back=runtime::authenticate_tcp_server_v1(reverse[1],ack,deadline);
    assert(back);
    runtime::AuthenticatedTcpReceiverV1 reply(std::move(back));
    Relay relay(sender,c.group,deadline);
    const auto currency=c.partitions[0].reference.currency;
    std::array funds{Funding{c.group,10,currency,10000,100,2},
                     Funding{c.group,20,currency,10000,100,2}};
    auto owner=Session::start(c,{c.group,20241128,1,90},{3,1ULL<<30,18,100},
                              funds,prefix/"primary");
    Session::Handle h{};
    Fact order{};
    assert(owner && owner->quote(0,test::MemoryFixture{}.quote(1),105,105,h)==Step::Reserved);
    assert(owner->submit(h,106,order)==Step::Submitted);
    const auto before=owner->window(h.segment).value();
    assert(!before.receiver_ack && before.unacknowledged_rows==before.published);
    auto pin=owner->source(h.segment).value();
    auto received=std::async(std::launch::async,[&]{
      return pin.transfer(prefix/"spool",relay,reply);
    }).get();
    int status{};
    assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    const auto w=owner->window(h.segment).value();
    assert(bool(received)==acknowledge && w.receiver_ack==(acknowledge ? before.published : 0));
    assert(owner->exposure(10)->held==8);
    Fact cancel{};
    assert(owner->cancel(h,99000,107,cancel)==Step::CancelRequested);
    assert(owner->window(h.segment)->unacknowledged_rows==w.unacknowledged_rows+1);
    assert(owner->exposure(10)->held==8);
  }
}

void archive_relay(const Path& dir) {
  using Relay=MemoryArchiveRelayV1;
  auto c=config();
  c.active_slots=64;
  c.partitions[0].limit=64*8;
  for (int mode=0;mode<9;++mode) {
    const auto prefix=dir/("relay-"+std::to_string(mode));
    assert(std::filesystem::create_directory(prefix));
    const auto sockets=connected_trade_sockets("tcp");
    runtime::TcpAuthSourceV1 source{c.group.tenant,c.group.partition,c.group.generation,
                                    c.group.revision,Relay::kind,{}};
    source.key.fill(0x71); // simulation only
    const auto reverse=connected_trade_sockets("tcp");
    auto ack=source;
    ack.kind=Relay::receipt_kind;
    ack.key.fill(0x72);
    std::array<int,2> update{};
    if (mode>=6) update=connected_trade_sockets("tcp");
    const auto deadline=std::chrono::steady_clock::now()+15s;
    const auto child=::fork();
    assert(child>=0);
    if (!child) {
      ::close(sockets[0]);
      auto session=runtime::authenticate_tcp_server_v1(sockets[1],source,deadline);
      assert(session);
      runtime::AuthenticatedTcpReceiverV1 receiver(std::move(session));
      ::close(reverse[1]);
      auto back=runtime::authenticate_tcp_client_v1(reverse[0],ack,deadline);
      assert(back);
      runtime::AuthenticatedTcpSenderV1 response(std::move(back));
      if (mode==5) {
        // A correctly authenticated reply for the same extent, row count
        // and CRC but a different transfer cannot acknowledge this attempt.
        using Status=runtime::StreamMessageStatusV1;
        while (std::chrono::steady_clock::now()<deadline) {
          const auto frame=receiver.poll_receive();
          if (frame.status==Status::Pending || frame.status==Status::WouldBlock) {
            std::this_thread::yield();
            continue;
          }
          assert(frame.status==Status::Message);
          const auto& msg=frame.message;
          if (msg.envelope.causation_id==1) {
            assert(receiver.release_received());
            continue;
          }
          assert(msg.payload.size()==40);
          std::array<std::uint8_t,56> stale{};
          std::ranges::copy(msg.payload,stale.begin());
          stale[24]^=1;
          assert(response.queue_send({msg.envelope,Relay::receipt_kind,stale})==Status::Queued);
          while (std::chrono::steady_clock::now()<deadline) {
            const auto result=response.poll_send();
            if (result==Status::Sent) ::_exit(0);
            assert(result==Status::Pending || result==Status::WouldBlock);
            std::this_thread::yield();
          }
          break;
        }
        ::_exit(1);
      }
      auto expected=c;
      if (mode==2) ++expected.partitions.back().limit;
      {
        runtime::HotPathIoScopeV1 hot;
        assert(!Relay::receive(receiver,expected,prefix/"received",1<<20,deadline));
        assert(!Relay::receive_snapshot(receiver,expected,prefix/"received",1<<20,deadline));
      }
      assert(!Relay::receive(receiver,expected,prefix/"received",1<<20,{}));
      assert(!std::filesystem::exists(prefix/"received"));
      if (mode!=0) {
        expected.memory_budget_bytes=64ULL<<20;
        Group::Replay::BudgetPool relay_pool(expected.memory_budget_bytes);
        auto ready=Relay::receive_snapshot(receiver,expected,prefix/"received",1<<20,deadline,
                                           mode==4 ? nullptr : &response,&relay_pool);
        assert(bool(ready)==(mode==4 || mode>=6));
        if (!ready) ::_exit(0);
        assert(ready->image && ready->image->complete() && !relay_pool.available());
        auto wrong=expected;
        ++wrong.partitions.back().limit;
        assert(!ready->image->can_resume(wrong) && ready->image->can_resume(expected));
        wrong=expected;
        wrong.memory_budget_bytes=1;
        assert(!ready->image->can_resume(wrong));
        std::unique_ptr<Group> view;
        if (mode>=6) {
          // Use only receiver files. Fetch the later seal on a new session.
          ::close(update[0]);
          auto link=runtime::authenticate_tcp_server_v1(update[1],source,deadline);
          assert(link);
          runtime::AuthenticatedTcpReceiverV1 next(std::move(link));
          Relay::Base base{prefix/"received",ready->seal};
          auto later=Relay::receive_reports(next,expected,std::move(ready->image),
              prefix/"received-final",prefix/"reports",1<<20,deadline,nullptr,mode==8 ? &base : nullptr);
          if (mode==7) {
            assert(!later && !std::filesystem::exists(prefix/"reports"));
            ::_exit(0);
          }
          assert(later && later->seal.cut.attempted==ready->seal.cut.attempted+1);
          view=std::move(later->group);
        } else {
          view=Group::Replay::resume_reports(std::move(ready->image),prefix/"received",
                                              ready->seal,prefix/"reports");
        }
        Fact old{};
        assert(view && view->account_reserved(10)==64*8 && !view->checkpoint() &&
               view->submit(0,200,old)==Step::Replay && old==Fact{});
        assert(view->balance(0)->cancel_id==(mode>=6 ? 99000u : 0u));
        assert(view->finish());
        ::_exit(0);
      }
      auto seal=Relay::receive(receiver,expected,prefix/"received",1<<20,deadline,&response);
      assert(seal);
      auto view=Group::reopen(c,prefix/"received",*seal,prefix/"reports");
      Fact old{};
      assert(view && view->account_reserved(10)==64*8 &&
             view->submit(0,200,old)==Step::Replay && old==Fact{});
      assert(view->finish());
      ::_exit(0);
    }
    ::close(sockets[1]);
    {
      auto session=runtime::authenticate_tcp_client_v1(sockets[0],source,deadline);
      assert(session);
      runtime::AuthenticatedTcpSenderV1 sender(std::move(session));
      ::close(reverse[0]);
      auto back=runtime::authenticate_tcp_server_v1(reverse[1],ack,deadline);
      assert(back);
      runtime::AuthenticatedTcpReceiverV1 reply(std::move(back));
      Relay relay(sender,c.group,deadline);
      assert(!relay.receipt(reply));
      auto group=Group::start(c,prefix/"primary");
      assert(group);
      const auto submit_batch=[&](std::uint64_t shift) {
        for (std::uint64_t i=1;i<=64;++i) {
          Fact pending{};
          const auto now=104+i+shift;
          assert(group->quote(0,test::MemoryFixture{}.quote(i),now,now)==Step::Reserved);
          auto lane=group->order_lane(0,i-1);
          assert(lane && group->submit(*lane,now+1,pending)==Step::Submitted);
        }
      };
      submit_batch(0);
      if (mode>=6) {
        // Hold the prefix sync in the cold coordinator while the live
        // owner processes another command. The receipt covers only the cut.
        const auto first=group->archive_progress().published;
        Stall slow;
        std::optional<runtime::ReplaySealV1> remote,local;
        std::thread uploader([&] {
          struct Both { runtime::JournalCommitIoV1 io; Stall* slow; } both{relay.replica_io(),&slow};
          const auto write=[](void* ctx,int fd,const std::uint8_t* data,std::size_t n) noexcept {
            const auto& io=static_cast<Both*>(ctx)->io;
            return io.write(io.context,fd,data,n);
          };
          const auto sync=[](void* ctx,int fd) noexcept {
            return Stall::sync(static_cast<Both*>(ctx)->slow,fd);
          };
          auto copy=group->copy_prefix(prefix/"live-spool",{&both,write,sync});
          assert(copy && copy->cut.attempted==first && relay.finish(*copy));
          local=copy;
          remote=relay.receipt(reply);
        });
        assert(slow.reached.try_acquire_for(10s));
        Fact cancel{};
        assert(group->cancel(0,99000,200,cancel)==Step::CancelRequested);
        slow.go.release();
        uploader.join();
        assert(remote && remote->cut.attempted==first);
        auto snapshot=Group::Replay::open(c,prefix/"received",*remote);
        assert(snapshot);
        snapshot->advance(UINT64_MAX);
        if (mode==7) {
          // The same order identities and counts, but different owner times.
          // This file replays by itself and cannot extend the first snapshot.
          assert(group->finish());
          group=Group::start(c,prefix/"alternative");
          assert(group);
          submit_batch(1);
          assert(group->cancel(0,99000,200,cancel)==Step::CancelRequested);
        }
        ::close(update[1]);
        auto link=runtime::authenticate_tcp_client_v1(update[0],source,deadline);
        assert(link);
        runtime::AuthenticatedTcpSenderV1 next(std::move(link));
        Relay transfer(next,c.group,deadline);
        if (mode!=8) assert(group->start_replica(prefix/"final-spool",transfer.replica_io()));
        const auto final=group->finish();
        if (mode==8) {
          assert(local && final);
          Relay::Base base{prefix/"live-spool",*local},full{prefix/"primary",*final};
          auto damaged=base;
          ++damaged.seal.file.crc32;
          assert(!transfer.send_suffix(damaged,full) && !transfer.send_suffix(base,base));
          auto sent=transfer.send_suffix(base,full);
          assert(sent && *sent==final->file.length-local->file.length && *sent<local->file.length);
          assert(!transfer.send_suffix(base,full));
        } else {
          const auto spool=group->finish_replica();
          assert(final && final->cut.attempted==first+1 && spool &&
                 spool->file.crc32==final->file.crc32 && transfer.finish(*spool));
        }
        if (mode==7) {
          assert(Group::Replay::open(c,prefix/"alternative",*final));
        } else {
          auto resumed=Group::Replay::resume_reports(std::move(snapshot),prefix/"primary",
                                                     *final,prefix/"resume");
          assert(resumed && resumed->balance(0)->cancel_id==99000 && resumed->finish());
        }
      } else {
        // Catch up after the owner has published more than one transport frame.
        assert(group->start_replica(prefix/"spool",relay.replica_io()));
        const auto primary=group->finish();
        auto copy=group->finish_replica();
        assert(primary && copy && copy->file.length>65536 && copy->file.crc32==primary->file.crc32);
        if (mode==3) ++copy->file.crc32;
        {
          runtime::HotPathIoScopeV1 hot;
          assert(!relay.finish(*copy));
        }
        if (mode!=1) assert(relay.finish(*copy) && !relay.finish(*copy));
        {
          runtime::HotPathIoScopeV1 hot;
          assert(!relay.receipt(reply));
        }
        auto received=relay.receipt(reply);
        assert(bool(received)==(mode==0) && !relay.receipt(reply));
        if (received) {
          assert(received->file.inode!=copy->file.inode &&
                 received->file.crc32==primary->file.crc32 &&
                 received->cut.attempted==primary->cut.attempted);
          assert(Group::Replay::open(c,prefix/"received",*received));
          assert(!Group::Replay::open(c,prefix/"primary",*received));
        }
      }
    }
    int status{};
    assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    if (mode==5) assert(!std::filesystem::exists(prefix/"received"));
    else if (mode>=6) assert(std::filesystem::file_size(prefix/"received")<std::filesystem::file_size(prefix/"primary"));
    else assert(std::filesystem::file_size(prefix/"received")==std::filesystem::file_size(prefix/"primary"));
  }
}

void counter_discrepancy(const Path& dir) {
  auto c=config();
  c.active_slots=2;
  c.partitions.resize(1);
  const auto& s=c.partitions.front().scope;
  auto group=Group::start(c,dir/"counter-difference");
  const auto q=test::MemoryFixture{}.quote(1);
  Fact out{};
  assert(group && group->quote(0,q,105,105)==Step::Reserved &&
         group->submit(0,106,out)==Step::Submitted);
  Fact fill{0,Kind::Fill,out.plan,1,2,702,501,0,2,99};
  assert(group->report(0,s,fill,107)==Step::Reported);
  const auto seal=group->finish();
  assert(seal && !group->compare_counter_facts({}).complete);
  for (int mode=0;mode<4;++mode) {
    FencedCounterV1 counter(s,8,2,32);
    auto channel=counter.activate(*counter.cut(),1,0,1);
    assert(channel && counter.try_command(*channel,1,s,out,{100,101,105,10},106)==CounterDispatchV1::Applied);
    if (mode!=1) {
      auto seen=fill;
      if (mode==2) --seen.price_ticks;
      assert(counter.try_report(s,seen)==CounterDispatchV1::Applied);
    }
    if (mode==3) {
      auto late=fill;
      ++late.event_id;
      ++late.execution_id;
      ++late.source_sequence;
      assert(counter.try_report(s,late)==CounterDispatchV1::Applied);
    }
    assert(counter.revoke(*channel));
    auto proof=counter.history();
    assert(proof);
    const auto check=group->compare_counter_facts(std::span{&*proof,1});
    assert(check.complete==(mode==0) && check.compared==(mode==1 || mode==2 ? 1u : 2u));
    if (mode) {
      assert(check.first_conflict==seal->cut.attempted+(mode==3));
      assert(check.first && check.first.ordinal==(mode==3 ? 0 : check.first_conflict));
      assert(check.first.account==10 && check.first.venue==7 && check.first.instrument==99);
    } else assert(!check.first);
    assert(group->account_reserved(10)==6);
  }
}

void archive_catchup(const Path& dir) {
  struct Short {
    int calls{};
    static ssize_t write(void* ctx,int fd,const std::uint8_t* data,std::size_t n) noexcept {
      auto& self=*static_cast<Short*>(ctx);
      if (self.calls++==0) return ::write(fd,data,std::min<std::size_t>(17,n));
      errno=ENOSPC;
      return -1;
    }
  } disk;
  const auto c=config();
  auto group=Group::start(c,dir/"partial",{&disk,Short::write,nullptr});
  assert(group);
  const auto failed=[&](std::uint64_t number) {
    const auto end=std::chrono::steady_clock::now()+10s;
    for (;;) {
      auto p=group->archive_progress();
      assert(p.attempt==number && !p.local.verified);
      if (p.local.state==runtime::AsyncArchiveWorkerV1::State::Failed) return;
      assert(std::chrono::steady_clock::now()<end);
      std::this_thread::yield();
    }
  };
  failed(1);
  const auto unknown=group->archive_diagnostic();
  assert(unknown && unknown->uncertain && unknown->uncertain->first==1);
  const auto q=test::MemoryFixture{}.quote(1);
  Fact out{};
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!group->restart_archive(dir/"hot") && !group->archive_progress().attempt);
    assert(group->quote(0,q,105,105)==Step::Reserved);
    assert(group->submit(0,106,out)==Step::Submitted);
  }
  assert(!std::filesystem::exists(dir/"hot"));
  assert(group->restart_archive(dir/"partial"));
  failed(2);
  assert(std::filesystem::file_size(dir/"partial")==17);
  auto no_sync=[](void*,int) noexcept { return -1; };
  assert(group->restart_archive(dir/"unsynced",{nullptr,nullptr,no_sync}));
  failed(3);
  assert(group->archive_diagnostic()->uncertain && !group->archive_progress().local.confirmed);
  Stall stall;
  assert(group->restart_archive(dir/"fresh",{&stall,nullptr,Stall::sync}));
  assert(stall.reached.try_acquire_for(10s));
  assert(!group->restart_archive(dir/"concurrent"));
  assert(group->submit(0,107,out)==Step::Replay && out==Fact{});
  assert(group->account_reserved(10)==8 && group->quote(1,q,107,107)==Step::Reserved);
  stall.go.release();
  const auto seal=group->finish();
  const auto final=group->archive_progress();
  assert(seal && final.attempt==4 && final.local.verified==final.published &&
         !group->restart_archive(dir/"stopped"));
  group.reset();
  auto restored=Group::reopen(c,dir/"fresh",*seal,dir/"recovered");
  assert(restored && restored->account_reserved(10)==8 && restored->account_reserved(20)==4 &&
         restored->submit(0,108,out)==Step::Replay && out==Fact{} && restored->finish());
}

void failures(const Path& dir) {
  auto c=config();
  test::MemoryFixture fixture;
  auto q=fixture.quote(1);
  Fact request{};
  auto group=Group::start(c,dir/"empty");
  assert(group);
  const auto empty=group->finish();
  assert(empty);
  group=Group::reopen(c,dir/"empty",*empty,dir/"empty-copy");
  assert(group && group->balance(0)->reserved==0 && group->finish());
  group=Group::start(c,dir/"revoke");
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  assert(group->revoke(0,105)==Step::Revoked);
  assert(group->submit(0,106,request)==Step::Refused && request==Fact{});
  assert(group->quote(1,q,105,106)==Step::Reserved);
  assert(group->submit(1,111,request)==Step::Refused);
  assert(group->finish());
  auto denied=c;
  denied.partitions[0].limit=7;
  group=Group::start(denied,dir/"limit");
  assert(group && group->quote(0,q,105,105)==Step::Observed);
  assert(group->submit(0,105,request)==Step::Refused && group->balance(0)->reserved==0);
  assert(group->finish());
  auto fail=[](void*,int) noexcept {return -1;};
  group=Group::start(c,dir/"fault",{nullptr,nullptr,fail});
  assert(group && group->start_replica(dir/"independent"));
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  assert(group->submit(0,106,request)==Step::Submitted);
  assert(group->request_archive_stop());
  const auto independent=group->finish_replica();
  assert(independent && !group->finish() && group->balance(0)->reserved==8 && group->checkpoint());
  auto secondary=Group::reopen(c,dir/"independent",*independent,dir/"independent-copy");
  assert(secondary && secondary->balance(0)->reserved==8 && !secondary->checkpoint());
  assert(secondary->submit(0,107,request)==Step::Replay && request==Fact{} && secondary->finish());
  const auto failed=group->archive_progress();
  const auto diagnostic=group->archive_diagnostic();
  assert(failed.local.state==runtime::AsyncArchiveWorkerV1::State::Failed &&
         failed.published>=2 && !failed.local.verified && !failed.local.confirmed &&
         diagnostic && diagnostic->uncertain && diagnostic->uncertain->first==1 &&
         diagnostic->uncertain->last<=failed.published);
  group=Group::start(c,dir/"dual");
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  assert(group->quote(1,q,105,105)==Step::Reserved);
  Fact second{};
  assert(group->submit(0,106,request)==Step::Submitted);
  assert(group->cancel(0,87,106,second)==Step::Refused && second==Fact{});
  assert(group->submit(1,106,second)==Step::Submitted);
  Fact conflict{};
  assert(group->cancel(1,86,106,conflict)==Step::Refused && conflict==Fact{});
  Fact f{0,Kind::Fill,request.plan,1,2,701,501,0,1,99};
  assert(group->report(0,c.partitions[0].scope,f,107)==Step::Reported);
  f.plan=second.plan;
  assert(group->report(1,c.partitions[1].scope,f,107)==Step::Isolated);
  assert(group->balance(1)->reserved==4 && !group->checkpoint() && !group->finish());
}
void continuous(const Path& dir) {
  auto c=config();
  auto base=c.partitions.front();
  base.strategy.lots=4;
  base.strategy.max_sequence=8;
  base.limit=8;
  base.order_capacity=4;
  auto other=base;
  other.strategy.intent_id_base=300;
  other.scope.feed_partition=other.strategy.source.partition=4;
  ++other.order;
  ++other.plan;
  ++other.reservation;
  other.scope.instrument_id=other.strategy.instrument=other.reference.instrument.instrument_id=100;
  auto third=base;
  third.strategy.intent_id_base=500;
  third.order+=17; // leave holes below the generated range
  third.plan+=2;
  third.reservation+=2;
  c.partitions={base,other,third};
  auto bad=c;
  ++bad.partitions[1].limit;
  assert(!Group::start(bad,dir/"split-limit"));
  bad=c;
  bad.partitions[1].plan=UINT64_MAX-1;
  assert(!Group::start(bad,dir/"overflow"));
  bad=c;
  bad.partitions[1].strategy.intent_id_base=base.strategy.intent_id_base+4;
  assert(!Group::start(bad,dir/"overlapping-intents"));
  bad=c;
  bad.partitions[1].scope.feed_partition=bad.partitions[1].strategy.source.partition=3;
  assert(!Group::start(bad,dir/"ambiguous-feed"));
  auto group=Group::start(c,dir/"multi");
  assert(group && !group->find_order(base.order));
  assert(!group->find_order(base.order+2) && !group->find_order(third.order+1) &&
         !group->find_order(UINT64_MAX));
  test::MemoryFixture f;
  auto q=f.quote(1),q2=q;
  q2.instrument=100;
  q2.source=other.strategy.source;
  Fact a{},b{},d{},out{};
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  assert(group->quote(0,q,105,105)==Step::Reserved);
  assert(group->quote(0,q,105,105)==Step::Replay);
  assert(group->quote(1,q2,105,105)==Step::Reserved);
  assert(group->quote(2,q,105,105)==Step::Observed && !group->order_lane(2,0));
  assert(group->account_reserved(10)==8);
  assert(group->submit(0,105,a)==Step::Submitted && group->submit(1,105,b)==Step::Submitted);
  Fact fill{0,Kind::Fill,a.plan,1,2,702,501,0,4,99};
  assert(group->report(0,base.scope,fill,106)==Step::Reported);
  assert(group->position(10,7,99)==4 && group->account_reserved(10)==4);
  assert(group->quote(0,f.quote(2),106,106)==Step::Reserved);
  auto second=group->order_lane(0,1);
  assert(second && *second!=0 && group->submit(*second,106,d)==Step::Submitted);
  assert(d.plan.order_id==third.order+1 && group->find_order(d.plan.order_id)==second &&
         group->find_order(a.plan.order_id)==0 && group->find_order(b.plan.order_id)==1);
  assert(!group->find_order(d.plan.order_id+1) && !group->find_order(third.order+10));
  assert(a.plan.plan_id!=d.plan.plan_id && a.plan.risk_token!=d.plan.risk_token);
  assert(group->report(0,base.scope,fill,107)==Step::Replay);
  execution::ExecutionCorrectionV2 reverse{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,
      execution::CorrectionKindV2::Reverse,{1,91,7,43,901},{1,90,7,42,702},{}};
  assert(group->correct(0,reverse,107)==Step::Corrected);
  assert(group->account_reserved(10)==12 && group->position(10,7,99)==0);
  assert(group->quote(2,f.quote(2),107,107)==Step::Observed);
  Fact other_fill{0,Kind::Fill,b.plan,1,3,703,502,0,4,99};
  assert(group->report(1,other.scope,other_fill,108)==Step::Reported);
  assert(group->position(10,7,100)==4 && group->position(10,7,99)==0);
  Fact latest{0,Kind::Fill,d.plan,2,4,704,503,0,4,99};
  assert(group->report(*second,base.scope,latest,108)==Step::Reported);
  assert(group->quote(2,f.quote(3),108,108)==Step::Reserved);
  assert(group->account_reserved(10)==8 && group->position(10,7,99)==4);
  assert(group->correct(0,reverse,109)==Step::Replay);
  assert(group->submit(2,109,out)==Step::Submitted);
  assert(group->cancel(2,9999,110,out)==Step::CancelRequested);
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  const auto seal=group->finish();
  assert(seal);
  bad=c;
  ++bad.partitions[0].order_capacity;
  assert(!Group::reopen(bad,dir/"multi",*seal,dir/"wrong-size"));
  group=Group::reopen(c,dir/"multi",*seal,dir/"multi-copy");
  assert(group && group->account_reserved(10)==8 && group->position(10,7,100)==4 &&
      group->position(10,7,99)==4 && group->order_lane(0,1)==second);
  assert(group->report(1,other.scope,other_fill,111)==Step::Replay);
  assert(group->report(0,base.scope,fill,111)==Step::Replay);
  assert(group->correct(0,reverse,111)==Step::Replay);
  assert(group->quote(0,f.quote(3),111,111)==Step::Refused);
  assert(group->finish());
  group=Group::reopen(c,dir/"multi",*seal,dir/"multi-conflict");
  assert(group);
  // A new fill on a still-open third lane may not reuse the first
  // lane's event ID in the same source namespace.
  Fact conflict{0,Kind::Fill,out.plan,3,latest.source_sequence+1,fill.event_id,504,0,4,99};
  assert(group->report(2,third.scope,conflict,112)==Step::Isolated && !group->finish());
  group=Group::reopen(c,dir/"multi",*seal,dir/"multi-distinct");
  conflict.event_id=705;
  assert(group && group->report(2,third.scope,conflict,112)==Step::Reported &&
      group->position(10,7,99)==8 && group->finish());
}

void group_takeover(const Path& dir,bool pending) {
  using End=FencedCounterV1;
  using Dispatch=CounterDispatchV1;
  using Replay=Group::Replay;
  const auto c=config();
  const auto& a=c.partitions[0];
  const auto& b=c.partitions[1];
  End primary(a.scope,8,4,64),idle(b.scope,8,4,64);
  auto first=primary.activate(*primary.cut(),1,0,1);
  auto second=idle.activate(*idle.cut(),1,0,1);
  const auto file=dir/(pending ? "pending" : "filled");
  auto old=Group::start(c,file);
  test::MemoryFixture fixture;
  Fact submit{};
  assert(first && second && old && old->quote(0,fixture.quote(1),105,105)==Step::Reserved);
  assert(old->submit(0,106,submit)==Step::Submitted &&
         primary.try_command(*first,1,a.scope,submit,{100,101,105,10},106)==Dispatch::Applied);
  if (!pending) {
    Fact fill{0,Kind::Fill,submit.plan,1,2,701,501,0,8,99};
    assert(primary.try_report(a.scope,fill)==Dispatch::Applied &&
           old->report(0,a.scope,fill,107)==Step::Reported);
  }
  const auto start=std::chrono::steady_clock::now();
  const auto transfer=old->checkpoint();
  const auto archive=old->finish();
  assert(transfer && archive && primary.revoke(*first) && idle.revoke(*second));
  auto owner=Group::recover(c,*transfer,file,*archive,file.string()+".next");
  auto replay=Replay::open(c,file,*archive);
  assert(owner && replay);
  replay->advance(UINT64_MAX);
  const auto n=archive->cut.attempted;
  using U=std::uint64_t;
  const U filled=pending ? 0 : 8,held=8-filled;
  std::array cash{
      Replay::AccountCut{{c.group,10,a.reference.currency,10000,100,2},
        {n,filled,held,10000-2*filled,9184,100*filled,100*held,2*filled,2*held},filled},
      Replay::AccountCut{{c.group,20,b.reference.currency,10000,100,2},
        {n,0,0,10000,10000,0,0,0,0},8}};
  std::array positions{Replay::PositionCut{10,7,99,std::int64_t(filled)},Replay::PositionCut{20,7,99,0}};
  Replay::OrderCut order{10,7,99,902,802,100,
      {0,filled,held,99*filled,0,std::int64_t(filled),true,false,false,false,false,0}};
  std::array histories{*primary.history(),*idle.history()};
  Replay::Reconciliation proof{*archive,c.group.generation,20241128,cash,positions,{&order,1},histories};
  std::array ends{&primary,&idle};
  Group::Authorization grant{proof,ends,3,110};
  assert(replay->reconcile(proof).complete);
  if (pending) {
    assert(owner->reauthorize(*replay,grant).empty() && owner->account_reserved(10)==8 &&
           primary.cut()==histories[0].cut && idle.cut()==histories[1].cut);
    assert(owner->finish());
    return;
  }
  // The last endpoint changes after comparison. The first must stay revoked
  // at its old term, even though its cut remains valid throughout.
  auto interim=idle.activate(histories[1].cut,2,0,108);
  assert(interim && idle.revoke(*interim) && owner->reauthorize(*replay,grant).empty() &&
         primary.cut()==histories[0].cut && idle.cut()->term==2);
  std::array current{*primary.history(),*idle.history()};
  proof.receivers=current;
  auto reader=Group::reopen(c,file,*archive,file.string()+".reader");
  assert(reader && reader->reauthorize(*replay,grant).empty() && reader->finish());
  ++cash[1].available_lots;
  assert(owner->reauthorize(*replay,grant).empty());
  --cash[1].available_lots;
  std::swap(ends[0],ends[1]);
  assert(owner->reauthorize(*replay,grant).empty());
  std::swap(ends[0],ends[1]);
  grant.term=2;
  assert(owner->reauthorize(*replay,grant).empty() && primary.cut()==current[0].cut);
  grant.term=3;
  {
    runtime::HotPathIoScopeV1 hot;
    assert(owner->reauthorize(*replay,grant).empty());
  }
  // Keep the retired connection alive throughout the handoff. Its next
  // packet may encounter a busy turn but may never acquire the new term.
  std::atomic<bool> done{},attempted{};
  std::thread stale([&] {
    do {
      auto result=primary.try_command(*first,3,a.scope,submit,{100,101,105,10},110);
      assert(result==Dispatch::Fenced || result==Dispatch::Busy);
      attempted.store(true);
      std::this_thread::yield();
    } while (!done.load());
  });
  while (!attempted.load()) std::this_thread::yield();
  std::vector<End::Channel> channels;
  const auto deadline=std::chrono::steady_clock::now()+5s;
  do {
    assert(std::chrono::steady_clock::now()<deadline);
    channels=owner->reauthorize(*replay,grant);
  } while (channels.empty());
  done.store(true);
  stale.join();
  assert(channels.size()==2 && owner->reauthorize(*replay,grant).empty());
  assert(old->quote(0,fixture.quote(2),111,111)==Step::Refused);
  auto q=fixture.quote(2);
  assert(owner->quote(0,q,111,111)==Step::Refused);
  q.exchange_time_ns=111;
  q.receive_time_ns=112;
  assert(owner->quote(0,q,113,113)==Step::Reserved);
  Fact next{};
  auto lane=owner->order_lane(0,1);
  assert(lane && owner->submit(*lane,114,next)==Step::Submitted);
  const MemoryDispatchTimeV1 time{111,112,113,10};
  assert(primary.try_command(*first,3,a.scope,next,time,114)==Dispatch::Fenced &&
         idle.try_command(*second,3,b.scope,next,time,114)==Dispatch::Fenced &&
         primary.try_command(channels[0],3,a.scope,next,time,114)==Dispatch::Applied);
  const auto received=std::chrono::steady_clock::now();
  assert(primary.try_command(channels[0],3,a.scope,next,time,114)==Dispatch::Replay &&
         primary.revoke(channels[0]) && idle.revoke(channels[1]));
  std::array final{*primary.history(),*idle.history()};
  auto seal=owner->finish();
  assert(seal && final[0].cut.orders==2 && final[0].cut.reserved==8 &&
         owner->compare_counter_facts(final).complete);
  auto check=Group::reopen(c,file.string()+".next",*seal,file.string()+".verify");
  assert(check && check->account_reserved(10)==8 && check->finish());
  std::printf("local_cooperative_handoff_to_new_accept_us=%lld\n",
      static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(received-start).count()));
}

void independent_counters(const Path& dir) {
  auto c=config();
  auto& a=c.partitions[0];
  auto& b=c.partitions[1];
  b.scope.account_id=b.strategy.account=b.reference.book.account_id=a.scope.account_id;
  b.scope.instrument_id=b.strategy.instrument=b.reference.instrument.instrument_id=100;
  b.scope.feed_partition=b.strategy.source.partition=4;
  a.limit=b.limit=12;
  auto group=Group::start(c,dir/"two-counters");
  SimulatedCounterV1 first(a.scope,8,2,8),second(b.scope,4,2,8);
  auto q=test::MemoryFixture{}.quote(1);
  Fact x{},y{};
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  q.source=b.strategy.source;
  q.instrument=100;
  assert(group->quote(1,q,105,105)==Step::Reserved);
  assert(group->submit(0,106,x)==Step::Submitted && group->submit(1,106,y)==Step::Submitted);
  assert(first.record(a.scope,x) && second.record(b.scope,y));
  Fact buy{0,Kind::Fill,x.plan,1,2,701,501,0,8,99};
  Fact sell{0,Kind::Fill,y.plan,1,2,701,502,0,4,99};
  assert(first.record(a.scope,buy) && second.record(b.scope,sell));
  assert(group->report(1,b.scope,second.facts().back(),107)==Step::Reported);
  assert(group->report(0,a.scope,first.facts().back(),107)==Step::Reported);
  assert(group->position(10,7,99)==8 && group->position(10,7,100)==-4 &&
      group->account_reserved(10)==0 && group->finish());
}

void many_accounts(const Path& dir) {
  auto c=config();
  auto p=c.partitions.front();
  p.strategy.max_sequence=3;
  c.partitions.clear();
  for (unsigned i=0;i<64;++i) {
    p.scope.account_id=p.strategy.account=p.reference.book.account_id=100+i;
    p.strategy.intent_id_base=1000+i*10;
    ++p.order;
    ++p.plan;
    ++p.reservation;
    c.partitions.push_back(p);
  }
  auto group=Group::start(c,dir/"accounts");
  test::MemoryFixture f;
  assert(group);
  for (unsigned i=0;i<64;++i) {
    assert(group->quote(i,f.quote(1),105,105)==Step::Reserved);
    assert(group->account_reserved(100+i)==8);
  }
  const auto seal=group->finish();
  assert(seal);
  group=Group::reopen(c,dir/"accounts",*seal,dir/"accounts-copy");
  assert(group && group->account_reserved(163)==8 && group->finish());
}

void overlap(const Path& dir) {
  auto c=config();
  c.partitions.resize(1);
  auto& p=c.partitions.front();
  p.limit=24;
  p.order_capacity=3;
  auto group=Group::start(c,dir/"overlap");
  assert(group);
  test::MemoryFixture f;
  for (unsigned n=1;n<=3;++n)
    assert(group->quote(0,f.quote(n),104+n,104+n)==Step::Reserved);
  const auto first=group->order_lane(0,0),second=group->order_lane(0,1),third=group->order_lane(0,2);
  assert(first && second && third && !group->order_lane(0,3));
  Fact a{},b{},out{};
  assert(group->submit(*second,107,b)==Step::Submitted);
  assert(group->submit(*first,107,a)==Step::Submitted);
  assert(group->account_reserved(10)==24);
  assert(group->quote(0,f.quote(4),108,108)==Step::Refused);
  assert(group->quote(0,f.quote(1),108,108)==Step::Replay);
  assert(group->revoke(0,108)==Step::Revoked && group->balance(*third)->revoked);
  assert(group->submit(*third,108,out)==Step::Refused && out==Fact{});
  Fact first_fill{0,Kind::Fill,a.plan,1,3,705,505,0,2,99};
  Fact second_fill{0,Kind::Fill,b.plan,2,2,704,504,0,3,99};
  assert(group->report(*second,p.scope,second_fill,109)==Step::Reported);
  auto cut=group->checkpoint();
  auto seal=group->finish();
  assert(cut && seal);
  group=Group::recover(c,*cut,dir/"overlap",*seal,dir/"overlap-restored");
  assert(group && group->report(*first,p.scope,first_fill,110)==Step::Reported);
  assert(group->report(*second,p.scope,second_fill,110)==Step::Replay);
  assert(group->account_reserved(10)==19 && group->position(10,7,99)==5);
  assert(group->cancel(*second,9100,110,out)==Step::CancelRequested && out.plan==b.plan);
  assert(group->balance(*first)->cancel_id==0);
  assert(group->finish());
  group=Group::reopen(c,dir/"overlap",*seal,dir/"conflict");
  assert(group);
  first_fill.source_sequence=2;
  assert(group->report(*first,p.scope,first_fill,110)==Step::Isolated);
  assert(!group->finish());
}

void shared_feed_boundaries(const Path& dir) {
  auto c=config();
  c.partitions.front().strategy.max_sequence=1;
  c.partitions.back().strategy.max_sequence=2;
  c.partitions.back().limit=8;
  auto group=Group::start(c,dir/"shared-bounds");
  test::MemoryFixture f;
  const auto first=f.quote(1);
  auto second=f.quote(2);
  assert(group && group->quote(1,first,105,105)==Step::Reserved);
  assert(group->quote(0,first,105,105)==Step::Reserved);
  assert(group->quote(1,second,106,106)==Step::Reserved);
  assert(group->quote(0,second,106,106)==Step::Refused);
  assert(group->quote(1,second,106,106)==Step::Replay);
  assert(group->quote(1,f.quote(UINT64_MAX),106,106)==Step::Refused);
  // Even a shorter subscriber must detect a changed observation from its feed.
  ++second.ask_lots;
  assert(group->quote(0,second,106,106)==Step::Isolated && !group->finish());
}

// One independently pinned consumer and source scope. The offline receiver
// publishes a synced file before returning, never appends economic deltas.
struct TestConsumer final : Delivery::Consumer {
  using U=std::uint64_t;
  Path root;
  Delivery::Key expected;
  int submits{},queries{};
  bool reject{},offline{},lose_reply{},wrong_key{},wrong_payload{};
  TestConsumer(Path dir,Delivery::Key key):root(std::move(dir)),expected(key) {}
  std::optional<Delivery::Receipt> lookup(const Delivery::Key& key) override {
    ++queries;
    if (offline || key.scope!=expected.scope || key.consumer!=expected.consumer) return {};
    std::ifstream in(root/"committed",std::ios::binary|std::ios::ate);
    if (!in) return {};
    const auto n=std::streamoff(in.tellg());
    assert(n>0 && n%8==0);
    Delivery::Receipt r{expected,std::vector<U>(std::size_t(n)/8)};
    in.seekg(0);
    assert(in.read(reinterpret_cast<char*>(r.committed.data()),n));
    const auto& v=r.committed;
    assert(v.size()>=7 && (v[0]==1 || v[0]==2));
    r.key={v[1],{v[2],v[3],v[4],v[5]},v[6]};
    if (wrong_key) ++r.key.ordinal;
    if (wrong_payload) ++r.committed.back();
    return r;
  }
  Delivery::Attempt submit(const Delivery::Receipt& candidate,const Delivery::Receipt* prior) override {
    using A=Delivery::Attempt;
    const auto& key=candidate.key;
    const std::span<const U> body=candidate.committed;
    ++submits;
    if (key.scope!=expected.scope || key.consumer!=expected.consumer || reject) return A::Rejected;
    if (offline) return A::Unknown;
    struct Guard { int fd; ~Guard() { ::close(fd); } };
    Guard lock{::open((root/"lock").c_str(),O_RDWR|O_CREAT,0600)};
    assert(lock.fd>=0 && !::flock(lock.fd,LOCK_EX));
    if (auto current=lookup(key)) {
      if (current->key==key)
        return current->committed==candidate.committed ? A::Submitted : A::Conflict;
      if (!prior || prior->key!=current->key || prior->committed!=current->committed ||
          key.ordinal<=current->key.ordinal) return A::Conflict;
    } else if (prior || key!=expected || std::filesystem::exists(root/"committed")) {
      return A::Conflict;
    }
    const auto staged=root/"pending";
    const int fd=::open(staged.c_str(),O_CREAT|O_EXCL|O_WRONLY,0600);
    assert(fd>=0);
    const auto bytes=std::span{reinterpret_cast<const std::uint8_t*>(body.data()),body.size_bytes()};
    assert(runtime::journal_commit_bytes_v1(fd,bytes)==runtime::JournalCommitStatusV1::Durable);
    assert(!::close(fd) && !::rename(staged.c_str(),(root/"committed").c_str()));
    const int dir=::open(root.c_str(),O_RDONLY|O_DIRECTORY);
    assert(dir>=0 && !::fsync(dir) && !::close(dir));
    if (lose_reply) throw 1;
    return A::Submitted;
  }
};

void verify_mixed_receipt(const Path& dir,Group::Replay& replay,
                          const Group::Replay::Reconciliation& closing,
                          std::span<FencedCounterV1* const> endpoints) {
  const auto prepare_mixed=[&] {
    return Delivery::prepare(replay,18,1,dir/"continued",closing,endpoints,UINT64_MAX,
                             [seal=closing.origin]{ return seal; });
  };
  {
    using Replay=Group::Replay;
    const auto& currency=closing.accounts.front().terms.currency;
    auto instrument=config().partitions.front().reference.instrument;
    assert(Replay::turnover(494,instrument,currency)==49400);
    assert(!Replay::turnover(UINT64_MAX,instrument,currency));
    instrument.contract_multiplier={1,1};
    assert(!Replay::turnover(1,instrument,currency) && Replay::turnover(10,instrument,currency)==1);
    instrument.price_tick={10,2};
    assert(Replay::turnover(UINT64_MAX,instrument,currency)==UINT64_MAX);
    ++instrument.quote_currency_id;
    assert(!Replay::turnover(1,instrument,currency));
    std::optional<runtime::ReplaySealV1> tip=closing.origin;
    Replay::BudgetPool pool(1<<20);
    auto make=[&] {
      return Delivery::prepare_current(replay,19,dir/"continued",closing,endpoints,
                                       [&]{ return tip; },pool,65536);
    };
    tip.reset();
    assert(!make());
    tip=closing.origin;
    ++tip->cut.attempted;
    assert(!make());
    tip=closing.origin;
    ++tip->file.crc32;
    assert(!make());
    tip=closing.origin;
    tip->cut.first_loss=1;
    assert(!make());
    tip=closing.origin;
    const auto needed=65536+closing.origin.cut.attempted*2048+replay.projection_scratch();
    assert(needed>65536 && needed<pool.available());
    auto tight=pool.reserve(pool.available()-needed+1);
    assert(tight && !make() && pool.available()==needed-1);
    tight.reset();
    auto held=pool.reserve(pool.available());
    assert(held && !make() && !pool.available());
    held.reset();
    auto item=make();
    assert(item && item->projection() && pool.available()<(1<<20));
    const auto& view=*item->projection();
    assert(view.ingress.size()==2 && view.cut->lines.size()==4 && view.amounts.size()==2);
    assert(view.amounts[0].order==902 && view.amounts[0].notional_minor==49400 &&
           view.amounts[0].commission_minor==10 && view.amounts[0].used_margin_minor==500 &&
           view.amounts[0].frozen_margin_minor==300 && view.amounts[0].frozen_commission_minor==6 &&
           view.amounts[1].order==903 && view.amounts[1].notional_minor==39600);
    const auto store=dir/"money";
    assert(std::filesystem::create_directory(store));
    TestConsumer sink(store,item->key());
    ++tip->cut.attempted;
    assert(item->submit_once(sink,dir)==Delivery::Status::Forbidden && !sink.submits);
    tip=closing.origin;
    sink.lose_reply=true;
    assert(item->submit_once(sink,dir)==Delivery::Status::Unknown && sink.submits==1);
    item.reset();
    assert(pool.available()==(1<<20));
    auto restart=make();
    assert(restart && restart->resolve(sink)==Delivery::Status::Confirmed && sink.submits==1);
    sink.wrong_payload=true;
    assert(make()->resolve(sink)==Delivery::Status::Conflict);
  }
  auto mixed=prepare_mixed();
  assert(mixed);
  const auto bytes=mixed->payload_bytes();
  assert(bytes>0 && mixed->retained_payload_bytes()==bytes);
  const auto limited=[&](std::uint64_t ceiling) {
    return Delivery::prepare(replay,18,1,dir/"continued",closing,endpoints,ceiling);
  };
  assert(!limited(0) && !limited(bytes-1) && limited(bytes));
  const auto root=dir/"mixed-receipt",marker=dir/"mixed-sender";
  assert(std::filesystem::create_directory(root) && std::filesystem::create_directory(marker));
  TestConsumer ledger(root,mixed->key());
  ledger.lose_reply=true;
  using Status=Delivery::Status;
  assert(mixed->submit_once(ledger,marker)==Status::Unknown && ledger.submits==1);
  assert(std::filesystem::file_size(root/"committed")==bytes);
  TestConsumer reopened(root,mixed->key());
  auto retry=prepare_mixed();
  assert(retry && retry->submit_once(reopened,marker)==Status::Unknown &&
         retry->resolve(reopened)==Status::Confirmed && !reopened.submits);
  // Independent lookups need not enumerate sets in the same order.
  auto permuted=closing;
  std::array positions{closing.positions[1],closing.positions[0]};
  std::array orders{closing.orders[1],closing.orders[0]};
  std::array histories{closing.receivers[1],closing.receivers[0]};
  std::array reversed{endpoints[1],endpoints[0]};
  const auto restore=[&] {
    return Delivery::prepare(replay,18,1,dir/"continued",permuted,reversed,bytes);
  };
  permuted.receivers=histories;
  assert(replay.reconcile(permuted).complete);
  assert(!Delivery::prepare(replay,18,1,dir/"continued",permuted,endpoints));
  const auto check=[&] {
    auto item=restore();
    assert(item && item->resolve(reopened)==Status::Confirmed && !reopened.submits);
  };
  check();
  permuted.positions=positions;
  check();
  permuted.orders=orders;
  check();
  assert(orders[0].order==903 && positions[0].account==20 && reversed[0]==endpoints[1]);
  ++orders[0].intent;
  assert(!restore());
  --orders[0].intent;
  reopened.wrong_payload=true;
  auto conflict=restore();
  assert(conflict && conflict->resolve(reopened)==Status::Conflict && !reopened.submits);
  reopened.wrong_payload=false;
  std::array funding{closing.accounts[1],closing.accounts[0]};
  permuted.accounts=funding;
  auto reordered_funding=restore();
  assert(reordered_funding && reordered_funding->resolve(reopened)==Status::Conflict &&
         !reopened.submits);
}

void same_quote(const Path& dir) {
  auto c=config();
  auto& p=c.partitions[0];
  p.limit=16;
  auto& second=c.partitions[1];
  second=p;
  ++second.order;
  ++second.plan;
  ++second.reservation;
  second.strategy.intent_id_base=200;
  auto group=Group::start(c,dir/"same-quote");
  const std::array<GroupIntentRangeV1,2> ranges{{{99,65},{200,65}}};
  SimulatedCounterV1 venue(p.scope,16,2,8,{},ranges);
  SimulatedCounterV1 single(p.scope,16,2,8);
  auto q=test::MemoryFixture{}.quote(1);
  Fact a{},b{};
  assert(group && group->quote(0,q,105,105)==Step::Reserved &&
      group->quote(1,q,105,105)==Step::Reserved);
  assert(group->submit(0,106,a)==Step::Submitted && group->submit(1,106,b)==Step::Submitted);
  auto wrong=b;
  ++wrong.plan.intent_id;
  assert(!venue.record(p.scope,wrong));
  assert(single.record(p.scope,a) && !single.record(p.scope,b));
  assert(venue.record(p.scope,a) && venue.record(p.scope,b) && venue.orders().size()==2);
  Fact fill{0,Kind::Fill,b.plan,1,2,801,601,0,8,99};
  assert(venue.record(p.scope,fill) && group->report(1,p.scope,fill,107)==Step::Reported);
  assert(group->position(10,7,99)==8 && group->account_reserved(10)==8);
  FencedCounterV1 endpoint(p.scope,16,2,32,ranges);
  auto channel=endpoint.activate(*endpoint.cut(),1,0,1);
  assert(channel);
  const auto send=[&](const Fact& fact) {
    return endpoint.try_command(*channel,1,p.scope,fact,{100,101,105,10},106);
  };
  assert(send(a)==CounterDispatchV1::Applied && send(b)==CounterDispatchV1::Applied);
  assert(send(b)==CounterDispatchV1::Replay);
  assert(endpoint.try_report(p.scope,fill)==CounterDispatchV1::Applied);
  Fact cancel{};
  assert(group->cancel(0,950,108,cancel)==Step::CancelRequested);
  assert(endpoint.try_command(*channel,1,p.scope,cancel,{},108)==CounterDispatchV1::Applied);
  Fact cancelled{0,Kind::Cancelled,a.plan,1,3,802,0,950,8};
  Fact late{0,Kind::Fill,a.plan,1,4,803,602,0,2,99};
  for (const auto& report:{cancelled,late}) {
    assert(endpoint.try_report(p.scope,report)==CounterDispatchV1::Applied);
    assert(group->report(0,p.scope,report,109+report.source_sequence)==Step::Reported);
  }
  assert(group->account_reserved(10)==6 && group->position(10,7,99)==10);
  assert(endpoint.revoke(*channel));
  const auto archive=group->finish();
  assert(archive);
  auto proof=endpoint.history();
  assert(proof);
  const auto check=group->compare_counter_facts(std::span{&*proof,1});
  assert(check.complete && check.compared==6);
  assert(proof->cut.reserved==0 && proof->cut.position==10 && proof->cut.orders==2);
  using Replay=Group::Replay;
  const auto ordinal=archive->cut.attempted;
  {
    auto limited=c;
    limited.memory_budget_bytes=512ULL<<20;
    Replay::BudgetPool pool(limited.memory_budget_bytes);
    auto image=Replay::open(limited,dir/"same-quote",*archive,&pool);
    assert(image && !pool.available() && !Replay::open(limited,dir/"same-quote",*archive,&pool));
    image->advance(UINT64_MAX);
    auto prefix=image->verified_prefix();
    image.reset();
    assert(!pool.available());
    prefix={};
    assert(pool.available()==limited.memory_budget_bytes);
  }
  auto replay=Replay::open(c,dir/"same-quote",*archive);
  Replay::AccountCut account{{c.group,10,p.reference.currency,10000,100,2},
      {ordinal,10,6,9980,8368,1000,600,20,12},10};
  Replay::PositionCut pos{10,7,99,10};
  std::array orders{
      Replay::OrderCut{10,7,99,903,803,201,{0,8,0,792,0,8,true,false,false,false,false,0}},
      Replay::OrderCut{10,7,99,902,802,100,{0,2,6,198,950,2,true,false,true,false,false,0}}};
  Replay::Reconciliation closing{*archive,c.group.generation,20241128,
      {&account,1},{&pos,1},orders,{&*proof,1}};
  assert(replay && !replay->reconcile(closing).complete);
  replay->advance(UINT64_MAX);
  assert(replay->complete() && replay->reconcile(closing).complete);
  auto bad=closing;
  ++bad.generation;
  assert(!replay->reconcile(bad).complete && !replay->reconcile(bad).first);
  bad=closing;
  bad.orders=bad.orders.first(1);
  assert(!replay->reconcile(bad).complete);
  bad=closing;
  bad.receivers={};
  assert(!replay->reconcile(bad).complete);
  for (auto field:{&orders[0].reservation,&orders[1].intent,&orders[1].balance.external,
                   &account.cash.archive_ordinal,&account.cash.frozen_margin,&account.cash.available,
                   &account.cash.frozen_commission,&account.available_lots,&closing.trading_day,
                   &closing.origin.file.crc32,&closing.origin.file.length,&closing.origin.cut.first_loss}) {
    ++*field;
    assert(!replay->reconcile(closing).complete);
    --*field;
  }
  ++pos.lots;
  assert(!replay->reconcile(closing).complete);
  --pos.lots;
  assert(replay->reconcile(closing).complete);
  std::array ends{&endpoint};
  const auto deliver=[&] { return replay->handoff(18,1,dir/"same-quote",closing,ends); };
  assert(!replay->handoff(0,1,dir/"same-quote",closing,ends) &&
         !replay->handoff(18,0,dir/"same-quote",closing,ends) &&
         !replay->handoff(18,1,dir/"same-quote",bad,ends));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!deliver());
  }
  std::filesystem::copy_file(dir/"same-quote",dir/"same-bytes");
  assert(!replay->handoff(18,1,dir/"same-bytes",closing,ends));
  auto package=deliver();
  assert(package && package->consumer==18 && package->projection_version==1 &&
         package->external_facts==6 && package->receivers.front()==proof->cut &&
         package->lines.size()==2 && package->lines[1].original.execution_id==602 &&
         package->accounts.front().cash==account.cash && package->positions.front().lots==10);
  const auto prepare=[&](unsigned version=1) {
    return Delivery::prepare(*replay,18,version,dir/"same-quote",closing,ends,UINT64_MAX,
                             [archive]{ return archive; });
  };
  using D=Delivery::Status;
  auto first_delivery=prepare();
  assert(first_delivery && first_delivery->key().ordinal==ordinal);
  const auto downstream=dir/"settlement";
  assert(std::filesystem::create_directory(downstream));
  const auto intents=dir/"sender-intents",refusal=dir/"rejected-intents";
  assert(std::filesystem::create_directory(intents) && std::filesystem::create_directory(refusal));
  TestConsumer target(downstream,first_delivery->key());
  auto untrusted=Delivery::prepare(*replay,18,1,dir/"same-quote",closing,ends);
  assert(untrusted && untrusted->submit_once(target,intents)==D::Forbidden && !target.submits);
  Replay::BudgetPool cold(1<<20);
  const auto initial=[&] {
    return Delivery::prepare_current(*replay,20,dir/"same-quote",closing,ends,
                                     [archive]{ return archive; },cold,65536);
  };
  const auto older=dir/"missed-ack";
  assert(std::filesystem::create_directory(older));
  auto pending=initial();
  assert(pending);
  TestConsumer booked(older,pending->key());
  booked.lose_reply=true;
  assert(pending->submit_once(booked,older)==D::Unknown && booked.submits==1);
  pending.reset();
  assert(cold.available()==(1<<20));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!prepare() && first_delivery->submit_once(target,intents)==D::Forbidden &&
           first_delivery->resolve(target)==D::Forbidden);
  }
  assert(!target.submits && !target.queries && std::filesystem::is_empty(intents));
  // A failed sender-side commit never contacts the consumer. The next
  // process sees a used key even if no business receipt can yet be found.
  const auto uncertain=dir/"uncertain-intents";
  assert(std::filesystem::create_directory(uncertain));
  auto fail_sync=[](void*,int fd) noexcept {
    assert(!::fsync(fd));
    errno=EIO;
    return -1;
  };
  auto lost_sync=prepare();
  assert(lost_sync && lost_sync->submit_once(target,uncertain,{nullptr,nullptr,fail_sync})==D::Unknown);
  assert(!std::filesystem::is_empty(uncertain) && !target.submits);
  const auto marker=std::filesystem::directory_iterator(uncertain)->path();
  std::filesystem::resize_file(marker,1);
  auto blocked=prepare();
  assert(blocked && blocked->submit_once(target,uncertain)==D::Unknown &&
         blocked->resolve(target)==D::Unknown && !target.submits && std::filesystem::file_size(marker)==1);
  auto lost_dir=prepare();
  assert(lost_dir && lost_dir->submit_once(target,dir/"missing-store")==D::Unknown && !target.submits);
  target.reject=true;
  auto refused=prepare();
  assert(refused && refused->submit_once(target,refusal)==D::Rejected);
  target.reject=false;
  assert(refused->submit_once(target,refusal)==D::Rejected && target.submits==1);
  auto inspect=prepare();
  assert(inspect && inspect->resolve(target)==D::Unknown &&
         inspect->submit_once(target,intents)==D::Unknown && target.submits==1);
  // Simulate the consumer committing and losing its reply before restart.
  target.lose_reply=true;
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    assert(first_delivery->submit_once(target,intents)==D::Unknown && target.submits==2);
    assert(first_delivery->submit_once(target,intents)==D::Unknown && target.submits==2);
    ::_exit(0);
  }
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
  TestConsumer restarted(downstream,first_delivery->key());
  restarted.offline=true;
  assert(first_delivery->resolve(restarted)==D::Unknown &&
         first_delivery->submit_once(restarted,intents)==D::Unknown && !restarted.submits);
  restarted.offline=false;
  assert(first_delivery->resolve(restarted)==D::Confirmed && !restarted.submits);
  const auto identity=runtime::verified_file_cut_v1(downstream/"committed");
  assert(identity);
  auto repeated_delivery=prepare(),divergent=prepare(2);
  assert(repeated_delivery && repeated_delivery->submit_once(restarted,intents)==D::Unknown &&
         repeated_delivery->resolve(restarted)==D::Confirmed);
  assert(divergent && divergent->key()==repeated_delivery->key() &&
         divergent->submit_once(restarted,intents)==D::Unknown && divergent->resolve(restarted)==D::Conflict);
  // Same account, same execution facts, different independently consistent
  // opening funds. A matching order total cannot acknowledge this payload.
  ++account.terms.opening_balance;
  ++account.cash.balance;
  ++account.cash.available;
  auto repriced=prepare();
  assert(repriced && repriced->resolve(restarted)==D::Conflict);
  --account.terms.opening_balance;
  --account.cash.balance;
  --account.cash.available;
  assert(runtime::verified_file_cut_v1(downstream/"committed")==identity);
  for (bool key:{true,false}) {
    auto mismatch=prepare();
    restarted.wrong_key=key;
    restarted.wrong_payload=!key;
    assert(mismatch && mismatch->resolve(restarted)==D::Conflict &&
           mismatch->submit_once(restarted,intents)==D::Conflict);
  }
  assert(!restarted.submits);
  restarted.wrong_key=restarted.wrong_payload=false;
  // Independent consumers must still deduplicate when an unrelated
  // controller presents the same content with no local marker history.
  const auto independent=dir/"independent";
  assert(std::filesystem::create_directory(independent));
  TestConsumer external_duplicate(downstream,first_delivery->key());
  auto separate=prepare();
  assert(separate && separate->submit_once(external_duplicate,independent)==D::Unknown &&
         separate->resolve(external_duplicate)==D::Confirmed && external_duplicate.submits==1 &&
         runtime::verified_file_cut_v1(downstream/"committed")==identity);
  assert(!first_delivery->prepare_next(*replay,dir/"same-quote",closing,ends));
  // A day-close changes the cut but not the encoded payload length.
  const auto two=first_delivery->payload_bytes()*2;
  // Reproduce the V1 wire layout with just the two 18-word order records
  // reversed. Keep the entire rest of the committed snapshot unchanged.
  auto old=restarted.lookup(first_delivery->key());
  assert(old);
  auto& body=old->committed;
  const std::array<std::uint64_t,6> first_key{10,7,99,902,802,100};
  const std::array<std::uint64_t,6> second_key{10,7,99,903,803,201};
  auto row=std::search(body.begin(),body.end(),first_key.begin(),first_key.end());
  assert(body.end()-row>=36 && std::equal(second_key.begin(),second_key.end(),row+18));
  std::swap_ranges(row,row+18,row+18);
  const auto prior=dir/"prior-receipt";
  assert(std::filesystem::create_directory(prior));
  TestConsumer writer(prior,first_delivery->key());
  assert(writer.submit(*old,nullptr)==Delivery::Attempt::Submitted);
  TestConsumer reader(prior,first_delivery->key());
  const auto before=runtime::verified_file_cut_v1(prior/"committed");
  auto current=prepare();
  assert(before && current && current->resolve(reader)==D::Conflict);
  auto lookup=Delivery::prepare_legacy_lookup(*replay,18,1,dir/"same-quote",closing,ends,two);
  assert(lookup && lookup->submit_once(reader,prior)==D::Unknown &&
         lookup->resolve(reader)==D::Confirmed && !reader.submits &&
         runtime::verified_file_cut_v1(prior/"committed")==before);
  reader.wrong_payload=true;
  auto changed_legacy=Delivery::prepare_legacy_lookup(*replay,18,1,dir/"same-quote",closing,ends);
  assert(changed_legacy && changed_legacy->resolve(reader)==D::Conflict && !reader.submits);
  reader.wrong_payload=false;
  const auto limited=[&](std::uint64_t ceiling) {
    auto item=Delivery::prepare(*replay,18,1,dir/"same-quote",closing,ends,ceiling);
    assert(item && item->resolve(restarted)==D::Confirmed);
    return item;
  };
  auto short_budget=limited(two-1),exact_budget=limited(two);
  // Two independent successors start from the same confirmed receipt.
  // The second extends a stale base even though its ordinal is larger.
  auto successor=[&](bool extra,const Delivery* established=nullptr) {
    const auto path=dir/(established ? "different-history" : extra ? "later-fork" : "next-day");
    auto restored=Group::reopen(c,dir/"same-quote",*archive,path);
    assert(restored && restored->close_day(20241129,established ? 119 : 120)==Step::DayClosed);
    if (extra) assert(restored->revoke(0,121)==Step::Revoked);
    auto seal=restored->finish();
    assert(seal);
    auto image=Replay::open(c,path,*seal);
    assert(image);
    image->advance(UINT64_MAX);
    auto next_proof=closing;
    next_proof.origin=*seal;
    next_proof.trading_day=20241129;
    account.cash.archive_ordinal=seal->cut.attempted;
    orders[1].balance.revoked=extra;
    assert(!inspect->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; }));
    assert(!short_budget->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; }) &&
           short_budget->status()==D::Confirmed);
    auto exact=exact_budget->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; });
    assert(exact && exact->retained_payload_bytes()==two &&
           exact->payload_bytes()==first_delivery->payload_bytes());
    if (!extra && !established) {
      auto historical_account=account;
      historical_account.cash.archive_ordinal=ordinal;
      auto historical=closing;
      historical.accounts={&historical_account,1};
      const auto advanced_tip=[seal]{ return seal; };
      assert(!Delivery::prepare_current(*replay,20,dir/"same-quote",historical,ends,
                                        advanced_tip,cold,65536));
      auto old_v2=Delivery::prepare_lookup(*replay,20,dir/"same-quote",historical,ends,cold,65536);
      TestConsumer fresh(older,booked.expected);
      assert(old_v2 && old_v2->submit_once(fresh,older)==D::Unknown && !fresh.submits &&
             old_v2->resolve(fresh)==D::Confirmed);
      auto new_v2=Delivery::prepare_current(*image,20,path,next_proof,ends,advanced_tip,
                                            cold,65536,old_v2.get());
      old_v2.reset();
      assert(new_v2 && new_v2->submit_once(fresh,older)==D::Unknown &&
             new_v2->resolve(fresh)==D::Confirmed && fresh.submits==1);
      new_v2.reset();
      assert(cold.available()==(1<<20));
      // Upgrade a verified v1 predecessor with a fresh independent cutoff.
      Replay::BudgetPool pool(1<<20);
      auto upgrade_root=dir/"v2-upgrade";
      assert(std::filesystem::create_directory(upgrade_root));
      TestConsumer target(upgrade_root,first_delivery->key());
      auto start=prepare();
      // closing shares mutable evidence with next_proof. Use the confirmed
      // predecessor and its committed bytes, never reconstruct the old cut.
      assert(!start);
      std::filesystem::copy_file(downstream/"committed",upgrade_root/"committed");
      const auto current=[&](const Delivery* before) {
        return Delivery::prepare_current(*image,18,path,next_proof,ends,
            [seal]{ return seal; },pool,65536,before);
      };
      assert(!current(inspect.get()));
      auto upgraded=current(first_delivery.get());
      assert(upgraded && !upgraded->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; }));
      assert(upgraded->submit_once(target,upgrade_root)==D::Unknown &&
             upgraded->resolve(target)==D::Confirmed && target.submits==1);
      assert(!current(upgraded.get()));
      // The consumer compares the complete prior in its historical order.
      // A canonical prior with the very same key must fail that comparison.
      auto stale=lookup->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; });
      const auto stale_marker=dir/"stale-upgrade";
      assert(std::filesystem::create_directory(stale_marker));
      assert(stale && stale->submit_once(restarted,stale_marker)==D::Conflict &&
             runtime::verified_file_cut_v1(downstream/"committed")==identity);
      auto upgrade=lookup->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; });
      assert(upgrade && upgrade->retained_payload_bytes()==two &&
             upgrade->submit_once(reader,prior)==D::Unknown && reader.submits==1 &&
             upgrade->resolve(reader)==D::Confirmed);
      auto canonical=Delivery::prepare(*image,18,1,path,next_proof,ends);
      assert(canonical && canonical->resolve(reader)==D::Confirmed && reader.submits==1);
    }
    auto result=first_delivery->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; });
    assert(result);
    if (established) {
      // Same first cut and a longer valid continuation, but its day-close
      // occurred at a different owner time from the confirmed second cut.
      assert(!established->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; }));
    }
    ++account.terms.opening_balance;
    ++account.cash.balance;
    ++account.cash.available;
    assert(image->reconcile(next_proof).complete);
    assert(!first_delivery->prepare_next(*image,path,next_proof,ends,[seal]{ return seal; }));
    --account.terms.opening_balance;
    --account.cash.balance;
    --account.cash.available;
    account.cash.archive_ordinal=ordinal;
    orders[1].balance.revoked=false;
    return result;
  };
  auto later=successor(true),tomorrow=successor(false);
  assert(tomorrow->key().ordinal==ordinal+1 && later->key().ordinal==ordinal+2);
  // Release two processes against the same prior receipt. Each opens its
  // own lock descriptor. Exactly one can publish, regardless of scheduling.
  const auto race=dir/"settlement-race";
  assert(std::filesystem::create_directory(race) &&
         std::filesystem::copy_file(downstream/"committed",race/"committed"));
  int gate[2]{};
  assert(!::pipe(gate));
  std::array<pid_t,2> writers{};
  for (unsigned i=0;i<writers.size();++i) {
    writers[i]=::fork();
    assert(writers[i]>=0);
    if (!writers[i]) {
      ::close(gate[1]);
      char go{};
      assert(::read(gate[0],&go,1)==1);
      TestConsumer external(race,first_delivery->key());
      auto& candidate=i ? *later : *tomorrow;
      const auto result=candidate.submit_once(external,race);
      if (result==D::Conflict) ::_exit(11);
      assert(result==D::Unknown && candidate.resolve(external)==D::Confirmed);
      ::_exit(10);
    }
  }
  ::close(gate[0]);
  assert(::write(gate[1],"xx",2)==2);
  ::close(gate[1]);
  unsigned winners=0;
  TestConsumer observed(race,first_delivery->key());
  const auto verify_winner=[&](unsigned i) {
    int code{};
    assert(::waitpid(writers[i],&code,0)==writers[i] && WIFEXITED(code));
    if (WEXITSTATUS(code)==10) {
      ++winners;
      const auto stored=observed.lookup(first_delivery->key());
      assert(stored && stored->key==(i ? later->key() : tomorrow->key()));
    } else assert(WEXITSTATUS(code)==11);
  };
  verify_winner(0);
  verify_winner(1);
  assert(winners==1);
  assert(tomorrow->submit_once(restarted,intents)==D::Unknown && tomorrow->resolve(restarted)==D::Confirmed);
  assert(successor(true,tomorrow.get()));
  const auto advanced=runtime::verified_file_cut_v1(downstream/"committed");
  assert(advanced && advanced!=identity);
  assert(later->submit_once(restarted,intents)==D::Conflict);
  auto stale=prepare();
  assert(stale && stale->submit_once(restarted,intents)==D::Unknown && stale->resolve(restarted)==D::Conflict);
  assert(runtime::verified_file_cut_v1(downstream/"committed")==advanced);
  auto rotated=endpoint.activate(proof->cut,2,1,120);
  assert(!prepare());
  assert(rotated && !deliver() && endpoint.revoke(*rotated) && !deliver());
  orders[1]=orders[0];
  assert(package->orders[1].order==902 && package->orders[1].balance.reserved==6);
  assert(!replay->reconcile(closing).complete);
  const std::array duplicate{*proof,*proof};
  assert(!group->compare_counter_facts(duplicate).complete);

  for (int mode=0;mode<3;++mode) {
    FencedCounterV1 conflict(p.scope,16,2,32,ranges);
    auto active=conflict.activate(*conflict.cut(),1,0,1);
    assert(active && conflict.try_command(*active,1,p.scope,a,{100,101,105,10},106)==CounterDispatchV1::Applied);
    auto timing=MemoryDispatchTimeV1{100,101,105,10};
    if (mode==0) ++timing.receive_ns;
    if (mode==1) --timing.exchange_ns;
    assert(conflict.try_command(*active,1,p.scope,mode==2 ? wrong : b,timing,106)==CounterDispatchV1::Rejected);
    assert(conflict.revoke(*active) && conflict.cut()->orders==1 && conflict.cut()->isolated);
  }
  FencedCounterV1 takeover(p.scope,16,2,32,ranges);
  auto first=takeover.activate(*takeover.cut(),1,0,1);
  assert(first && takeover.try_command(*first,1,p.scope,a,{100,101,105,10},106)==CounterDispatchV1::Applied);
  assert(takeover.revoke(*first));
  auto next=takeover.activate(*takeover.cut(),2,1,101);
  assert(next && takeover.try_command(*next,2,p.scope,b,{100,101,105,10},106)==CounterDispatchV1::Rejected);
}

void withdrawal(const Path& dir) {
  auto c=config();
  test::MemoryFixture f;
  auto q=f.quote(1);
  Fact out{};
  auto group=Group::start(c,dir/"withdraw");
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  assert(group->quote(0,q,105,111)==Step::Replay);
  assert(group->submit(0,106,out)==Step::Refused && out==Fact{});
  assert(group->submit(0,111,out)==Step::Refused);
  assert(group->withdraw(0,111)==Step::Withdrawn && group->account_reserved(10)==0);
  assert(group->withdraw(0,111)==Step::Replay && group->balance(0)->withdrawn==8);
  assert(group->quote(0,f.quote(2),111,111)==Step::Reserved);
  auto next=group->order_lane(0,1);
  assert(next && group->submit(*next,111,out)==Step::Submitted);
  assert(group->withdraw(*next,111)==Step::Refused && group->account_reserved(10)==8);
  auto seal=group->finish();
  assert(seal);
  group=Group::reopen(c,dir/"withdraw",*seal,dir/"withdraw-copy");
  assert(group && group->balance(0)->withdrawn==8 && group->account_reserved(10)==8);
  assert(group->finish());
  c.partitions[0].order_capacity=1;
  group=Group::start(c,dir/"full-time");
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  assert(group->quote(0,f.quote(2),106,111)==Step::Refused);
  assert(group->submit(0,106,out)==Step::Refused && out==Fact{} && group->finish());
  group=Group::start(c,dir/"full-conflict");
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  assert(group->quote(0,q,105,105)==Step::Replay);
  ++q.ask_lots;
  assert(group->quote(0,q,105,105)==Step::Isolated);
  assert(group->submit(0,106,out)==Step::Refused && !group->finish());
  group=Group::start(c,dir/"feed-conflict");
  assert(group && group->quote(0,q,105,105)==Step::Reserved);
  assert(group->quote(1,f.quote(1),105,105)==Step::Isolated && !group->finish());
}

void rollover(const Path& dir) {
  auto c=config();
  c.partitions.resize(1);
  auto& p=c.partitions[0];
  p.limit=32;
  p.strategy.max_sequence=5;
  c.active_slots=2;
  c.generation_orders=2;
  auto bad=c;
  bad.memory_budget_bytes=1;
  assert(!Group::start(bad,dir/"budget"));
  bad=c;
  bad.group.generation=UINT64_MAX;
  assert(!Group::start(bad,dir/"overflow-generation"));
  bad=c;
  bad.partitions[0].strategy.max_sequence=UINT64_MAX;
  assert(!Group::start(bad,dir/"overflow-history"));
  auto group=Group::start(c,dir/"reuse");
  test::MemoryFixture f;
  assert(group && group->slot_capacity()==2);
  using Status=runtime::QueueStatusV1;
  Group::QuoteInbox inbox(1);
  assert(group->poll_quote(0,inbox,8)==Status::WrongThread);
  assert(inbox.bind_consumer()==Status::Ok && inbox.bind_producer()==Status::Ok);
  assert(group->poll_quote(0,inbox,8)==Status::Empty);
  assert(group->poll_quote(0,inbox,8,false)==Status::Empty);
  assert(inbox.try_emplace(f.quote(1))==Status::Ok);
  assert(inbox.try_emplace(f.quote(2))==Status::Full);
  assert(group->poll_quote(UINT64_MAX,inbox,8)==Status::InvalidConfig);
  std::thread other([&]{ assert(group->poll_quote(0,inbox,8)==Status::WrongThread); });
  other.join();
  assert(group->poll_quote(0,inbox,0)==Status::Ok && inbox.pending()==1);
  assert(inbox.try_take().value==f.quote(1) && !group->active_count());
  auto generation=c.group.generation;
  Fact a{},b{},out{};
  assert(group->quote(0,f.quote(1),105,105)==Step::Reserved);
  assert(group->submit(0,105,a)==Step::Submitted);
  const auto original=group->active_slot(0);
  assert(original && original->generation==generation);
  assert(group->quote(0,f.quote(2),106,106)==Step::Reserved);
  auto previous=*group->order_lane(0,1);
  assert(group->submit(previous,106,b)==Step::Submitted);
  assert(group->quote(0,f.quote(3),107,107)==Step::Observed && group->active_count()==2);
  Fact done{0,Kind::Fill,a.plan,1,2,702,501,0,8,99};
  assert(group->report(0,p.scope,done,107)==Step::Reported && !group->active_slot(0));
  assert(group->quote(0,f.quote(4),108,108)==Step::Reserved);
  auto latest=*group->order_lane(0,2);
  auto current=group->active_slot(latest);
  assert(current && current->index==original->index && current->generation==generation+1);
  assert(group->generation_state(generation)->active==1 &&
         group->generation_state(generation+1)->orders==1);
  assert(group->submit(0,108,out)==Step::Replay && out==Fact{});
  assert(group->report(0,p.scope,done,108)==Step::Replay);
  assert(group->submit(latest,108,out)==Step::Submitted && out.plan!=a.plan);
  execution::ExecutionCorrectionV2 reverse{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,
      execution::CorrectionKindV2::Reverse,{1,91,7,43,901},{1,90,7,42,702},{}};
  assert(group->cancel(0,951,108,out)==Step::Refused && out==Fact{});
  assert(group->correct(0,reverse,109)==Step::Corrected);
  assert(group->correct(0,reverse,109)==Step::Replay);
  assert(group->cancel(0,951,109,out)==Step::Refused && out==Fact{});
  // The correction restored the local reservation only. Compare two
  // independent venue images of this exact original eight-lot order.
  using Dispatch=CounterDispatchV1;
  FencedCounterV1 full(p.scope,8,1,16),open(p.scope,8,1,16);
  const auto prepare=[&](FencedCounterV1& receiver){
    auto channel=receiver.activate(*receiver.cut(),1,0,1);
    assert(channel && receiver.try_command(*channel,1,p.scope,a,{100,101,105,10},105)==Dispatch::Applied);
    return channel;
  };
  auto full_link=prepare(full),old_link=prepare(open);
  assert(full.try_report(p.scope,done)==Dispatch::Applied);
  const auto refuse=[&](Group::CancelAuthority authority) {
    out=a;
    assert(group->protective_cancel(0,951,109,authority,out)==Step::Refused && out==Fact{});
    assert(!group->balance(0)->cancel_id && !group->balance(latest)->cancel_id);
  };
  refuse({full,*full_link,1}); // 8/8, terminal
  refuse({open,*old_link,1}); // Submit alone cannot prove presence
  auto partial=done;
  partial.lots=4;
  assert(open.try_report(p.scope,partial)==Dispatch::Applied);
  refuse({open,*full_link,1}); // matching term on a different receiver
  refuse({open,*old_link,2});
  assert(open.revoke(*old_link));
  refuse({open,*old_link,1});
  auto link=open.activate(*open.cut(),2,1,105);
  assert(link);
  refuse({open,*old_link,2}); // no revival even with the new term
  const Group::CancelAuthority valid{open,*link,2};
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  assert(group->protective_cancel(0,951,109,valid,out)==Step::CancelRequested);
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(out.kind==Kind::CancelRequest && out.plan==a.plan && out.cancel_request_id==951);
  assert(open.try_command(*link,2,p.scope,out,{},109)==Dispatch::Applied);
  // The receiver recorded a request. No cancellation receipt arrived.
  assert(group->protective_cancel(0,951,109,valid,out)==Step::Replay && out==Fact{});
  assert(group->protective_cancel(0,952,109,valid,out)==Step::Refused && out==Fact{});
  assert(group->cancel(0,951,109,out)==Step::Replay && out==Fact{});
  assert(group->balance(0)->cancel_id==951 && !group->balance(0)->cancelled &&
         !group->balance(latest)->cancel_id && group->active_slot(latest)->index==current->index &&
         group->active_slot(latest)->generation==current->generation);

  assert(group->account_reserved(10)==24 && group->balance(latest)->reserved==8 &&
      !group->active_slot(0) && group->active_count()==2);
  assert(group->quote(0,f.quote(5),109,109)==Step::Observed);
  assert(group->quote(0,f.quote(6),110,110)==Step::Refused);
  Fact late{0,Kind::Fill,b.plan,2,3,703,502,0,8,99};
  assert(group->report(previous,p.scope,late,110)==Step::Reported);
  assert(group->generation_state(generation)->active==0 && group->active_count()==1);
  assert(group->account_reserved(10)==16 && group->position(10,7,99)==8);
  auto seal=group->finish();
  assert(seal);
  group.reset();
  bad=c;
  ++bad.active_slots;
  assert(!Group::reopen(bad,dir/"reuse",*seal,dir/"wrong-slots"));
  c.memory_budget_bytes=64*1024*1024;
  auto cursor=Group::Replay::open(c,dir/"reuse",*seal);
  assert(cursor);
  while (cursor->step()) {}
  const auto final=cursor->current();
  assert(cursor->complete() && final && final->generation==generation+1 &&
         final->primary->order==b.plan.order_id && final->primary->instrument_position==8 &&
         final->primary->account_reserved==16);
  group=Group::reopen(c,dir/"reuse",*seal,dir/"reuse-replay");
  assert(group && group->generation()==generation+1 && group->active_count()==1 &&
      group->active_slot(latest)->index==original->index && group->account_reserved(10)==16);
  assert(group->balance(0)->cancel_id==951 && !group->balance(0)->cancelled &&
         !group->balance(latest)->cancel_id);
  assert(group->protective_cancel(0,951,110,valid,out)==Step::Refused && out==Fact{});
  assert(group->cancel(0,952,110,out)==Step::Refused && out==Fact{} && group->finish());
}

void protective_fence(const Path& dir) {
  using Session=ContinuousTradingV1;
  using Dispatch=CounterDispatchV1;
  auto c=config();
  c.partitions.resize(1);
  c.active_slots=1;
  auto& p=c.partitions[0];
  p.strategy.max_sequence=1;
  Group::Replay::Funding terms{c.group,10,p.reference.currency,10000,100,2};
  auto owner=Session::start(c,{c.group,20241128,1,90},{2,1ULL<<30,18,100},
                            {&terms,1},dir/"protective-fence");
  test::MemoryFixture f;
  Fact order{},out{};
  Session::Handle h{};
  assert(owner && owner->quote(0,f.quote(1),105,105,h)==Step::Reserved);
  assert(owner->submit(h,106,order)==Step::Submitted);
  FencedCounterV1 receiver(p.scope,8,1,16);
  auto live=receiver.activate(*receiver.cut(),1,0,1);
  assert(live && receiver.try_command(*live,1,p.scope,order,{100,101,105,10},106)==Dispatch::Applied);
  assert(receiver.try_report(p.scope,{0,Kind::Accepted,order.plan,1,2,701})==Dispatch::Applied);
  assert(owner->report(h,p.scope,{0,Kind::Fill,order.plan,1,2,702,501,0,8,99},107)==Step::Reported);
  execution::ExecutionCorrectionV2 reverse{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,
      execution::CorrectionKindV2::Reverse,{1,91,7,43,901},{1,90,7,42,702},{}};
  assert(owner->correct(h,reverse,108)==Step::Corrected);
  assert(owner->cancel(h,951,109,out)==Step::Refused && out==Fact{});
  assert(owner->protective_cancel(h,951,109,{receiver,*live,1},out)==Step::CancelRequested);
  // A revocation between the local decision and receiver ingress must
  // still win. No retransmission even if a fresh channel becomes available.
  assert(receiver.revoke(*live));
  assert(receiver.try_command(*live,1,p.scope,out,{},110)==Dispatch::Fenced);
  auto fresh=receiver.activate(*receiver.cut(),2,1,106);
  assert(fresh && owner->protective_cancel(h,951,111,{receiver,*fresh,2},out)==Step::Replay &&
         out==Fact{});
  assert(owner->cancel(h,952,112,out)==Step::Refused && out==Fact{});
  assert(owner->position(10,7,99)==0 && owner->exposure(10)->held==8);
  Fact late{0,Kind::Fill,order.plan,1,3,703,502,0,4,99};
  assert(owner->report(h,p.scope,late,113)==Step::Reported);
  assert(owner->report(h,p.scope,late,114)==Step::Replay);
  assert(owner->position(10,7,99)==4 && owner->exposure(10)->held==4);
}

void rolling(const Path& dir) {
  auto c=config();
  c.partitions.resize(1);
  auto& p=c.partitions.front();
  p.strategy.max_sequence=256;
  p.limit=16;
  Stall stall;
  auto group=Group::start(c,dir/"rolling",{&stall,nullptr,Stall::sync});
  assert(group && stall.reached.try_acquire_for(10s));
  Stall replica;
  assert(!group->replica_progress() && group->start_replica(dir/"mirror",{&replica,nullptr,Stall::sync}));
  assert(replica.reached.try_acquire_for(10s));
  assert(!group->start_replica(dir/"duplicate-mirror") && !group->finish_replica());
  test::MemoryFixture f;
  Fact old{},out{};
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  for (std::uint64_t n=1;n<=256;++n) {
    group->warm_next(UINT64_MAX);
    group->warm_next(0);
    group->warm_next(0);
    assert(group->active_count()==0 && !group->order_lane(0,n-1));
    auto now=104+n;
    assert(group->quote(0,f.quote(n),now,now)==Step::Reserved);
    // Warming the next hold and receipt must leave this live reservation
    // intact, including when the last admissible slot was just issued.
    group->warm_next(0);
    group->warm_next(0);
    const auto warmed=group->capacity(0);
    assert(warmed && warmed->issued==n && warmed->observed==n &&
           warmed->active_slots==1 && warmed->published_rows==3*(n-1)+1 &&
           group->account_reserved(10)==8);
    auto slot=group->order_lane(0,n-1);
    assert(slot && group->submit(*slot,now,out)==Step::Submitted);
    assert(group->find_order(out.plan.order_id)==slot && group->account_reserved(10)==8);
    Fact fill{0,Kind::Fill,out.plan,n,n+1,700+n,500+n,0,8,99};
    if (n==1) old=fill;
    assert(group->report(*slot,p.scope,fill,now)==Step::Reported);
  }
  assert(group->position(10,7,99)==2048 && group->account_reserved(10)==0);
  // Both writers reached their first sync before any of the 256 triples.
  const auto primary=group->archive_progress();
  assert(!primary.reclaimed_payload_bytes && !primary.local.confirmed &&
         primary.in_flight && primary.queued==3*256 &&
         primary.in_flight+primary.queued==primary.published);
  stall.go.release();
  const auto deadline=std::chrono::steady_clock::now()+10s;
  while (!group->archive_progress().reclaimed_payload_bytes) {
    assert(std::chrono::steady_clock::now()<deadline);
    assert(group->report(0,p.scope,old,361)==Step::Replay);
    std::this_thread::yield();
  }
  assert(group->report(0,p.scope,old,361)==Step::Replay);
  assert(group->quote(0,f.quote(1),361,361)==Step::Replay);
  group->warm_next(0);
  assert(group->quote(0,f.quote(257),361,361)==Step::Refused);
  const auto live=group->capacity(0);
  assert(live && !group->capacity(1) && live->active_slots==0 &&
      live->issued==256 && live->order_limit==256 && live->observed==live->quote_limit &&
      live->published_rows==768 && !live->unused_bytes_released &&
      live->planned_bytes<=live->ceiling_bytes);
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  const auto cut=group->checkpoint();
  auto seal=group->finish();
  assert(seal && cut && group->archive_progress().reclaimed_payload_bytes);
  const auto frozen=group->capacity(0);
  assert(frozen && frozen->unused_bytes_released>0 &&
         frozen->published_rows==live->published_rows &&
         frozen->retained_history_bound+frozen->unused_bytes_released==live->retained_history_bound &&
         cut->history_bytes()==frozen->retained_history_bound);
  assert(group->finish() && group->capacity(0)->unused_bytes_released==frozen->unused_bytes_released);
  const auto lag=group->replica_progress();
  assert(lag && lag->published==seal->cut.attempted && !lag->local.confirmed && !lag->local.verified);
  assert(lag->in_flight==primary.in_flight && lag->queued==primary.queued);
  const auto drained=group->archive_progress();
  assert(drained.local.confirmed==drained.published && !drained.in_flight && !drained.queued);
  replica.go.release();
  auto mirror=group->finish_replica();
  assert(mirror && mirror->cut.attempted==seal->cut.attempted &&
         mirror->file.crc32==seal->file.crc32 && mirror->file.inode!=seal->file.inode);
  assert(group->replica_progress()->local.verified==lag->published);
  assert(!Group::reopen(c,dir/"mirror",*seal,dir/"wrong-inode"));
  auto reader=Group::reopen(c,dir/"mirror",*mirror,dir/"direct-audit");
  assert(reader && reader->position(10,7,99)==2048 && !reader->checkpoint() && reader->finish());
  reader.reset();
  auto snapshot=Group::Replay::open(c,dir/"mirror",*mirror);
  assert(snapshot && snapshot->source_history_bytes()==cut->history_bytes());
  assert(snapshot->warm_to(512) && snapshot->step() && snapshot->step());
  snapshot->advance(UINT64_MAX);
  assert(snapshot->complete());
  auto audit=Group::Replay::resume_reports(std::move(snapshot),dir/"rolling",*seal,dir/"mirror-audit");
  assert(audit && audit->position(10,7,99)==2048 && !audit->checkpoint());
  assert(audit->report(0,p.scope,old,362)==Step::Replay);
  const auto resealed=audit->finish();
  assert(resealed && resealed->file.crc32==mirror->file.crc32 &&
         resealed->cut.attempted==mirror->cut.attempted);
  group.reset();
  // Reopen under a ceiling that fits the retained evidence, not the
  // original all-day directory of blank pages. Budget rejection is retryable.
  c.memory_budget_bytes=live->planned_bytes+cut->history_bytes()-1;
  assert(!Group::recover(c,*cut,dir/"rolling",*seal,dir/"over-budget") &&
         !std::filesystem::exists(dir/"over-budget"));
  ++c.memory_budget_bytes;
  auto recovered=Group::recover(c,*cut,dir/"rolling",*seal,dir/"rolling-recovered");
  assert(recovered && recovered->report(0,p.scope,old,362)==Step::Replay);
  ++old.price_ticks;
  assert(recovered->report(0,p.scope,old,363)==Step::Isolated && !recovered->finish());
  group=Group::reopen(c,dir/"rolling",*seal,dir/"rolling-copy");
  assert(group && group->position(10,7,99)==2048 && group->account_reserved(10)==0);
  assert(group->finish());
}

void fill_pool(const Path& dir) {
  using U=std::uint64_t;
  constexpr U count=500000;
  auto c=config();
  c.partitions.resize(1);
  auto& p=c.partitions.front();
  p.strategy.max_sequence=count+2;
  p.strategy.lots=p.correction_capacity=1;
  p.limit=count+1;
  test::MemoryFixture f;
  auto group=Group::start(c,dir/"full");
  assert(group && group->slot_capacity()==count);
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  for (U n=1;n<=count;++n) {
    assert(group->quote(0,f.quote(n),104+n,104+n)==Step::Reserved);
    auto lane=group->order_lane(0,n-1);
    assert(lane && group->active_slot(*lane)->index==n-1);
  }
  assert(group->active_count()==count && group->account_reserved(10)==count);
  assert(group->quote(0,f.quote(count+1),105+count,105+count)==Step::Observed);
  assert(group->withdraw(0,105+count)==Step::Withdrawn);
  assert(group->quote(0,f.quote(count+2),106+count,106+count)==Step::Reserved);
  const auto next=group->order_lane(0,count);
  assert(next && *next!=0 && !group->active_slot(0) &&
      group->active_slot(*next)->index==0 && group->active_count()==count &&
      group->generation_state(c.group.generation)->active==count-1 &&
      group->generation_state(c.group.generation+1)->active==1);
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  auto seal=group->finish();
  assert(seal);
  group.reset();
  group=Group::reopen(c,dir/"full",*seal,dir/"full-reopen");
  assert(group && group->active_count()==count && group->account_reserved(10)==count &&
      !group->active_slot(0) && group->active_slot(*next)->index==0 && group->finish());
  std::puts("live=500000 refused_overflow=1 withdrawn=1 reused=1 reopened=500000");
}

// Dedicated cores for the timed run only. No privileged real-time policy.
void configure_latency_thread(int index) {
#if defined(__APPLE__)
  const auto qos=QOS_CLASS_USER_INTERACTIVE;
  const int rc=pthread_set_qos_class_self_np(qos,0);
  std::printf("thread=%d qos=%u qos_result=%d\n",index,unsigned(qos),rc);
#else
  (void)index;
#endif
}
// An independent producer publishes actual input timestamps, with no
// dependency on the owner, simulated counter, archive or completion count.
template<bool Mixed,bool Recovery=false,bool Controller=false>
bool daily_capacity(const Path& dir,std::uint64_t rate,bool soak=false,bool close=false,bool lag=false) {
  using U=std::uint64_t;
  using Clock=std::chrono::steady_clock;
  constexpr U count=200000,depth=32,second=1000000000;
  // Workers inherit the background mask before any archive starts. Both
  // standard and controller measurements use the same placement as the
  // continuous application, leaving every arrival and its timestamps intact.
  const auto lead=test::owner_lead(soak,soak ? std::getenv("GTRADER_SOAK_OWNER_LEAD_MS") : nullptr);
  const bool pinned=soak && lead>1ms;
  continuous_sim::Placement placement(!soak || pinned);
  if (pinned && !placement.dedicated_feed())
    throw std::invalid_argument("longer owner polling requires dedicated Linux placement");
  if (soak) std::printf("owner_lead_ms=%lld\n",static_cast<long long>(lead.count()));
  // Preserve the independent arrival clock even during the 24-hour run.
  // Two seconds at peak, then spread the remainder through the next day.
  const auto offset=[&](U i) -> U {
    const U burst=rate*2;
    if (!soak || i<burst) return i*second/rate;
    const U duration=86398*second,intervals=count-burst-1;
    return 2*second+(duration/intervals)*(i-burst)+
        ((duration%intervals)*(i-burst))/intervals;
  };
  const auto cfg=SystemConfigV1::load(GTRADER_SYSTEM_CONFIG);
  assert(cfg && cfg->daily_order_slots==500000);
  constexpr U accounts=Mixed ? 4 : 1,strategies=Mixed ? 2 : 1,contracts=Mixed ? 4 : 1;
  constexpr U routes=accounts*strategies*contracts,per_route=count/routes;
  static_assert(count%routes==0 && depth%routes==0 && 500000%routes==0);
  auto c=config();
  c.partitions.resize(1);
  c.configure_slots(*cfg);
  c.generation_orders=50000;
  c.prefault_rows=3*count;
  c.coalesce_archive=true;
  const auto prototype=c.partitions.front();
  c.partitions.assign(routes,prototype);
  for (U r=0;r<routes;++r) {
    auto& p=c.partitions[r];
    const U a=r%accounts,k=r/accounts%contracts,s=r/(accounts*contracts);
    p.scope.account_id=p.strategy.account=p.reference.book.account_id=10+a;
    p.scope.instrument_id=p.strategy.instrument=p.reference.instrument.instrument_id=99+k;
    p.scope.feed_partition=p.strategy.source.partition=3+r;
    p.scope.partition_key+=r;
    p.order+=r;
    p.plan+=r;
    p.reservation+=r;
    p.strategy.max_sequence=p.order_capacity=c.active_slots/routes;
    p.strategy.intent_id_base+=r*p.order_capacity;
    p.strategy.lots=p.correction_capacity=1;
    p.strategy.max_age_ns=second*5;
    p.limit=depth/accounts;
    const bool buy=(a+k)%2==0;
    p.strategy.side=buy ? Side::Buy : Side::Sell;
    p.strategy.threshold_ticks=buy ? 100-std::int64_t(s) : 98-std::int64_t(s);
  }
  std::printf("accounts=%zu strategies_per_account=%zu contracts=%zu routes=%zu orders_per_route=%zu\n",
      size_t(accounts),size_t(strategies),size_t(contracts),size_t(routes),size_t(per_route));
  std::fflush(stdout);
  const auto file=dir/"daily";
  Stall stalled;
  stalled.timeout=120s;
  runtime::JournalCommitIoV1 io{};
  if (lag) io={&stalled,nullptr,Stall::sync};
  std::optional<runtime::ReplaySealV1> prefix;
  std::thread monitor;
  Clock::time_point start{},released{},copied{};
  U target=0,mirror_cut=0,primary_peak=0,mirror_peak=0,catchup_ns=0,confirmed=0;
  std::vector<FencedCounterV1::History> receipts;
  receipts.reserve(routes);
  std::vector<U> arrivals(count),elapsed(count),input(count),accepted(count);
  std::array<Fact,depth> pending{},stale{};
  std::array<U,depth> old_lanes{};
  std::array<U,depth> last_checked{};
  U duplicate_count=0;
  static_assert(!Recovery || (Mixed && depth==routes));
  using Status=runtime::QueueStatusV1;
  Group::QuoteInbox inbox(count);
  assert(inbox.bind_consumer()==Status::Ok);
  std::vector<U> submitted(count),scheduled(count),reported(count),before_submit(count);
  bool passed=false;
  const auto ns=[](auto t) {return U(std::chrono::duration_cast<std::chrono::nanoseconds>(t).count());};
  test::MemoryFixture fixture;
  const auto instant=[&] {return ns(Clock::now()-start);};
  constexpr U day_gap=120*second;
  const auto publish=[&](const BusinessGroupConfigV1* configs) {
    placement.producer();
    configure_latency_thread(1);
    assert(inbox.bind_producer()==Status::Ok);
    for (U i=0;i<count;++i) {
      constexpr U span=Controller && Recovery ? count/2 : count;
      const U d=i/span;
      const auto& binding=configs[d].partitions[i%routes];
      auto q=fixture.quote(i%span/routes+1);
      if constexpr (Controller) q.trading_day={2,1,std::uint32_t(binding.scope.trading_day)};
      q.instrument=binding.strategy.instrument;
      q.source=binding.strategy.source;
      scheduled[i]=offset(i);
      const auto target=start+std::chrono::nanoseconds(scheduled[i]);
#if defined(__linux__)
      if (soak || !placement.dedicated_feed() || rate<4000) std::this_thread::sleep_until(target-100us);
#else
      if (soak) std::this_thread::sleep_until(target-200us);
#endif
      while (Clock::now()<target) {
#if defined(__x86_64__)
        __builtin_ia32_pause();
#endif
      }
      const auto arrival=instant();
      arrivals[i]=arrival;
      q.exchange_time_ns=q.receive_time_ns=arrival+2+d*day_gap;
      assert(inbox.try_emplace(q)==Status::Ok);
    }
  };
  const auto measure=[&](U peak_queue) {
    for (U i=0;i<count;++i) elapsed[i]=accepted[i]-arrivals[i];
    const auto stage=[&](const char* name,const auto& from,const auto& to) {
      std::vector<U> v(count);
      for (U i=0;i<count;++i) {
        assert(to[i]>=from[i]);
        v[i]=to[i]-from[i];
      }
      std::sort(v.begin(),v.end());
      std::printf("stage=%s n=%zu p50_ns=%zu p99_ns=%zu p999_ns=%zu p9999_ns=%zu max_ns=%zu over_1ms=%zu\n",
          name,v.size(),size_t(v[count/2]),size_t(v[count*99/100]),
          size_t(v[count*999/1000]),size_t(v[count*9999/10000]),size_t(v.back()),
          size_t(v.end()-std::lower_bound(v.begin(),v.end(),1000000)));
      return v[count*99/100];
    };
    stage("scheduled-A",scheduled,arrivals);
    stage("AB",arrivals,input);
    const U core=stage("BC",input,submitted);
    const U order=stage("AC",arrivals,submitted);
    stage("CD",submitted,accepted);
    const U counter=stage("AD",arrivals,accepted);
    stage("scheduled-D",scheduled,accepted);
    stage("D-report",accepted,reported);
    // Attribute each slow sample by its own split, never by subtracting
    // aggregate percentiles. Both halves remain in the full BC gate.
    std::array<U,20> population{},over{};
    std::array<U,4> crossings{},slow_crossings{};
    const auto epoch=ns(start.time_since_epoch());
    U slow_quote=0,slow_submit=0,slow_both=0,slow_combined=0,worst=0;
    std::array<U,routes> worst_by_route{};
    for (U i=0;i<count;++i) {
      assert(input[i]<=before_submit[i] && before_submit[i]<=submitted[i]);
      if (submitted[i]-input[i]>submitted[worst]-input[worst]) worst=i;
      if constexpr (Mixed) {
        auto& peak=worst_by_route[i%routes];
        if (i<routes || submitted[i]-input[i]>submitted[peak]-input[peak]) peak=i;
      }
      const auto b=epoch+input[i],split=epoch+before_submit[i],c=epoch+submitted[i];
      const auto phase=(b%1000000)/50000;
      const auto crossing=unsigned(b/1000000!=split/1000000)+2*unsigned(split/1000000!=c/1000000);
      ++crossings[crossing];
      ++population[phase];
      if (submitted[i]-input[i]<=10000) continue;
      ++slow_crossings[crossing];
      ++over[phase];
      const bool quote=before_submit[i]-input[i]>10000;
      const bool submit=submitted[i]-before_submit[i]>10000;
      if (quote && submit) ++slow_both;
      else if (quote) ++slow_quote;
      else if (submit) ++slow_submit;
      else ++slow_combined;
    }
    std::printf("business_core_over_10us_by_phase_50us=");
    for (U i=0;i<population.size();++i)
      std::printf("%s%zu/%zu",i ? "," : "",size_t(over[i]),size_t(population[i]));
    std::puts("");
    std::printf("business_core_over_10us_by_ms_crossing");
    constexpr std::array names{"neither","quote","submit","both"};
    for (U i=0;i<crossings.size();++i)
      std::printf(" %s=%zu/%zu",names[i],size_t(slow_crossings[i]),size_t(crossings[i]));
    std::puts("");
    std::printf("bc_quote_only=%zu bc_submit_only=%zu bc_both=%zu bc_combined=%zu "
                "bc_worst_index=%zu bc_worst_quote_ns=%zu bc_worst_submit_ns=%zu\n",
        size_t(slow_quote),size_t(slow_submit),size_t(slow_both),size_t(slow_combined),
        size_t(worst),size_t(before_submit[worst]-input[worst]),size_t(submitted[worst]-before_submit[worst]));
    if constexpr (Mixed) {
      // Report each binding too, so a slow subset cannot disappear in an aggregate.
      std::vector<U> samples(per_route);
      const auto route_p99=[&](U r,const auto& from,const auto& to) {
        for (U j=0;j<per_route;++j) samples[j]=to[j*routes+r]-from[j*routes+r];
        std::sort(samples.begin(),samples.end());
        return size_t(samples[per_route*99/100]);
      };
      // Join slow BC samples to their own queue, scheduled ingress and clock
      // phase after the measured run. Whole-route percentiles are independent.
      U classified=0;
      for (U r=0;r<routes;++r) {
        const auto release=route_p99(r,scheduled,arrivals);
        const auto queue=route_p99(r,arrivals,input);
        const auto quote=route_p99(r,input,before_submit);
        const auto submit=route_p99(r,before_submit,submitted);
        std::array<U,4> split{};
        std::array<U,20> phase{};
        U slow=0,late=0,queued=0;
        for (U i=r;i<count;i+=routes) {
          if (submitted[i]-input[i]<=10000) continue;
          ++slow;
          late+=arrivals[i]-scheduled[i]>10000;
          queued+=input[i]-arrivals[i]>10000;
          ++phase[((epoch+input[i])%1000000)/50000];
          const auto part=unsigned(before_submit[i]-input[i]>10000)
                          +2*unsigned(submitted[i]-before_submit[i]>10000);
          ++split[part];
        }
        classified+=slow;
        std::printf("controller_split=%zu due_A_p99_ns=%zu AB_p99_ns=%zu quote_p99_ns=%zu submit_p99_ns=%zu "
                    "slow_bc=%zu late_input=%zu queued=%zu combined=%zu quote_only=%zu submit_only=%zu both=%zu phase_50us=",
            size_t(r),release,queue,quote,submit,size_t(slow),size_t(late),size_t(queued),
            size_t(split[0]),size_t(split[1]),size_t(split[2]),size_t(split[3]));
        for (U i=0;i<phase.size();++i) std::printf("%s%zu",i?",":"",size_t(phase[i]));
        std::puts("");
        const auto ac=route_p99(r,arrivals,submitted);
        const auto ad=route_p99(r,arrivals,accepted);
        // Keep the sorted BC values for the extra ranks. In a 6250-order
        // binding the existing floor(n*p) convention puts P99.99 at max.
        const auto bc=route_p99(r,input,submitted);
        const auto index=worst_by_route[r];
        assert(samples.back()==submitted[index]-input[index]);
        std::printf("route=%zu account=%zu strategy=%zu contract=%zu n=%zu BC_ns=%zu AC_ns=%zu AD_ns=%zu "
                    "BC_p999_ns=%zu BC_p9999_ns=%zu BC_max_ns=%zu BC_index=%zu "
                    "BC_quote_ns=%zu BC_submit_ns=%zu\n",
            size_t(r),size_t(10+r%accounts),size_t(r/(accounts*contracts)),
            size_t(99+r/accounts%contracts),size_t(per_route),bc,ac,ad,
            size_t(samples[per_route*999/1000]),size_t(samples[per_route*9999/10000]),
            size_t(samples.back()),size_t(index),size_t(before_submit[index]-input[index]),
            size_t(submitted[index]-before_submit[index]));
      }
      assert(classified==slow_quote+slow_submit+slow_both+slow_combined);
    }
    passed=core<=10000 && order<=50000 && counter<=100000;
    std::sort(elapsed.begin(),elapsed.end());
    const auto peak=[](const auto& values) {
      U best=0,left=0;
      for (U right=0;right<values.size();++right) {
        while (values[right]-values[left]>=1000000000) ++left;
        best=std::max(best,right-left+1);
      }
      return best;
    };
    std::printf("orders=%zu slots=%zu depth=32 generations=4 rate=%zu arrival_ns=%zu accepted_ns=%zu "
                "peak_arrivals=%zu peak_inputs=%zu peak_accepted=%zu peak_queue=%zu "
                "p50_ns=%zu p99_ns=%zu max_ns=%zu over_1ms=%zu drain_ns=%zu\n",
        size_t(count),size_t(c.active_slots),size_t(rate),size_t(arrivals.back()),size_t(accepted.back()),
        size_t(peak(arrivals)),size_t(peak(input)),size_t(peak(accepted)),size_t(peak_queue),
        size_t(elapsed[count/2]),size_t(elapsed[count*99/100]),size_t(elapsed.back()),
        size_t(elapsed.end()-std::lower_bound(elapsed.begin(),elapsed.end(),1000000)),
        size_t(accepted.back()-arrivals.back()));
    std::fflush(stdout);
    passed=passed && peak(accepted)>=4000 && accepted.back()<offset(count-1)+second+second/rate;
  };
  if constexpr (Controller) {
    using Session=ContinuousTradingV1;
    using Replay=Group::Replay;
    using Receiver=FencedCounterV1;
    using Dispatch=CounterDispatchV1;
    constexpr U days=Recovery ? 2 : 1,per_day=count/days,opening=100000000;
    constexpr U channels=routes*days;
    static_assert(per_day%routes==0 && per_day%50000==0);
    std::array<Replay::Funding,accounts> terms;
    for (U a=0;a<accounts;++a)
      terms[a]={c.group,10+a,prototype.reference.currency,opening,100,2};
    std::array<BusinessGroupConfigV1,days> configs;
    configs[0]=c;
    const U term=c.group.generation;
    auto session=Session::start(c,{c.group,20241128,term,1},
        {3,24ULL<<30,18,count},terms,file,io);
    assert(session && session->status(0)->available_slots==500000);
    if constexpr (Recovery) {
      configs[1]=Session::successor(c,20241129).value();
      auto next=Session::prepare(configs[1],{configs[1].group,20241129,term+1,day_gap},
                                 dir/"next");
      assert(next && session->arm(*next));
    }
    std::array<std::unique_ptr<Receiver>,channels> counters;
    std::array<std::optional<Receiver::Channel>,channels> grants;
    for (U j=0;j<channels;++j) {
      const auto& p=configs[j/routes].partitions[j%routes];
      counters[j]=std::make_unique<Receiver>(p.scope,depth/accounts,per_day/routes,
                                             2*per_day/routes+4*depth/routes);
      grants[j].emplace(counters[j]->activate(*counters[j]->cut(),term+j/routes,0,1).value());
    }
    std::array<Session::Handle,depth> handles{};
    std::array<Session::Handle,depth> originals{};
    U peak_queue=0,samples=0,max_pending=0;
    struct rusage before{},after{};
    assert(!getrusage(RUSAGE_SELF,&before));
    start=Clock::now()+100ms;
    std::thread producer([&] { publish(configs.data()); });
    placement.enter();
    configure_latency_thread(0);
#if defined(__linux__)
    struct rusage owner_start{},owner_end{};
    assert(!getrusage(RUSAGE_THREAD,&owner_start));
#endif
    // Only business timestamps cross midnight. A-D always use real elapsed
    // time. The producer never waits for the previous day's final report.
    U shift=0;
    const auto fill=[&](U i) {
      const auto& order=pending[i%depth];
      const U d=i/per_day,r=i%routes,n=i%per_day/routes,j=d*routes+r;
      const auto& p=configs[d].partitions[r];
      Fact report{0,Kind::Fill,order.plan,n+1,n+2,700000+n,900000+i,0,1,99};
      assert(counters[j]->try_report(p.scope,report)==Dispatch::Applied &&
          session->report(handles[i%depth],p.scope,report,instant()+shift+2)==Step::Reported);
      if (i<depth) {
        stale[i]=report;
        originals[i]=handles[i];
      }
      reported[i]=instant();
    };
    test::owner_allocations=test::owner_deallocations=0;
    test::count_owner_allocations=true;
    for (U i=0;i<count;++i) {
      const U d=i/per_day,r=i%routes,n=i%per_day/routes,j=d*routes+r;
      const auto& p=configs[d].partitions[r];
      shift=d*day_gap;
      auto status=session->poll_quote(r,inbox,512);
      while (status==Status::Empty) status=session->poll_quote(r,inbox,512,false);
      assert(status==Status::Ok);
      peak_queue=std::max(peak_queue,U(inbox.pending()));
      const auto tick=inbox.front();
      assert(tick.status==Status::Ok && tick.value && tick.value->sequence==n+1);
      const auto& q=*tick.value;
      auto& h=handles[i%depth];
      auto& order=pending[i%depth];
      input[i]=instant();
      const U now=input[i]+shift+2;
      assert(session->quote(r,q,now,now,h)==Step::Reserved);
      const auto dispatch=instant();
      assert(session->submit(h,dispatch+shift+2,order)==Step::Submitted);
      submitted[i]=instant();
      const MemoryDispatchTimeV1 timing{q.exchange_time_ns,q.receive_time_ns,now,p.strategy.max_age_ns};
      assert(counters[j]->try_command(*grants[j],term+d,p.scope,order,timing,
                                       instant()+shift+2)==Dispatch::Applied);
      accepted[i]=instant();
      before_submit[i]=dispatch;
      assert(inbox.discard_front()==Status::Ok);
      assert(h.segment==configs[d].group.generation && h.order==order.plan.order_id &&
          order.plan.intent_id==p.strategy.intent_id_base+n+1 &&
          order.plan.account_id==p.scope.account_id && order.plan.instrument_id==p.scope.instrument_id &&
          order.plan.side==p.strategy.side && order.plan.limit_price_ticks==p.strategy.threshold_ticks);
      if constexpr (Recovery) if (i>=c.generation_orders && i%c.generation_orders<depth) {
        const auto k=i%c.generation_orders;
        assert(session->report(originals[k],c.partitions[k].scope,stale[k],
                               instant()+shift+2)==Step::Replay);
        ++duplicate_count;
      }
      if (i+1==depth || i%c.generation_orders==0 || (i+1)%c.generation_orders==0) {
        const auto state=session->status(r).value();
        assert(state.day==p.scope.trading_day && state.term==term+d && !state.denials &&
               !state.isolated && state.active==std::min(i+1,depth));
        if (i+1>=depth) for (U a=0;a<accounts;++a)
          assert(session->exposure(10+a)->held==depth/accounts);
      }
      if (i+1>=depth) fill(i+1-depth);
      if ((i+1)%128==0) {
        const auto m=session->sample(r,1024,instant()+1);
        assert(m && !m->protecting && !m->failed_writers);
        max_pending=std::max(max_pending,m->pending_business);
        ++samples;
        if (lag) {
          const auto w=session->window(c.group.generation).value();
          if (!target && w.published>=150000 && (!Recovery || i>=per_day+depth) &&
              stalled.reached.try_acquire()) {
            assert(!w.primary_confirmed && m->alarm==Session::Alarm::Lagging);
            target=w.published;
            released=Clock::now();
            stalled.go.release();
          }
          if (target && !catchup_ns && w.primary_confirmed>=target)
            catchup_ns=ns(Clock::now()-released);
        }
      }
    }
    for (U i=count-depth+1;i<count;++i) fill(i);
    test::count_owner_allocations=false;
#if defined(__linux__)
    assert(!getrusage(RUSAGE_THREAD,&owner_end));
    std::printf("owner_minor=%ld owner_major=%ld owner_preemptions=%ld owner_voluntary=%ld\n",
        owner_end.ru_minflt-owner_start.ru_minflt,owner_end.ru_majflt-owner_start.ru_majflt,
        owner_end.ru_nivcsw-owner_start.ru_nivcsw,owner_end.ru_nvcsw-owner_start.ru_nvcsw);
#endif
    producer.join();
    assert(!test::owner_allocations && !test::owner_deallocations && !inbox.pending());
    assert(!session->status(0)->active && samples && (!lag || target));
    if constexpr (Recovery) assert(duplicate_count==3*depth);
    for (U a=0;a<accounts;++a) {
      const auto cash=session->exposure(10+a).value();
      assert(!cash.held && cash.filled==count/accounts && cash.available==opening-102*count/accounts);
      for (U k=0;k<contracts;++k) {
        const auto lots=std::int64_t(per_route*strategies);
        assert(session->position(10+a,7,99+k)==((a+k)%2 ? -lots : lots));
      }
    }
    assert(!getrusage(RUSAGE_SELF,&after));
    std::printf("controller_days=%zu samples=%zu max_pending=%zu release_rows=%zu duplicates=%zu "
                "planned_bytes=%zu minor=%ld major=%ld involuntary=%ld maxrss=%ld\n",
        size_t(days),size_t(samples),size_t(max_pending),size_t(target),size_t(duplicate_count),
        size_t(session->status(0)->planned_bytes),after.ru_minflt-before.ru_minflt,
        after.ru_majflt-before.ru_majflt,after.ru_nivcsw-before.ru_nivcsw,after.ru_maxrss);
    placement.leave();
    measure(peak_queue);
    const auto deadline=Clock::now()+120s;
    std::array<runtime::ReplaySealV1,days> seals;
    for (U d=0;d<days;++d) {
      auto source=session->source(configs[d].group.generation).value();
      const auto tip=source.progress().published;
      while (source.progress().local.confirmed<tip) {
        assert(Clock::now()<deadline);
        std::this_thread::sleep_for(1ms);
      }
      if (lag && !d && !catchup_ns) catchup_ns=ns(Clock::now()-released);
      seals[d]=std::async(std::launch::async,[&]{
        return source.copy(dir/std::to_string(d));}).get().value();
      assert(seals[d].cut.attempted==tip && !seals[d].cut.first_loss);
    }
    const auto drained=session->sample(0,0,instant()+1);
    assert(drained && !drained->pending_business && !drained->failed_writers);
    session.reset();
    for (U d=0;d<days;++d) {
      const auto& cfg_day=configs[d];
      const auto& seal=seals[d];
      std::vector<Replay::AccountCut> cash;
      std::vector<Replay::PositionCut> positions;
      std::vector<Replay::OrderCut> orders;
      receipts.clear();
      constexpr U filled=per_day/accounts;
      for (U a=0;a<accounts;++a) {
        const U balance=opening-d*filled*102;
        cash.push_back({{cfg_day.group,10+a,prototype.reference.currency,balance,100,2},
            {seal.cut.attempted,filled,0,balance-2*filled,balance-102*filled,100*filled,0,2*filled,0},
            depth/accounts});
        for (U k=0;k<contracts;++k) {
          const auto lots=std::int64_t(per_day/routes*strategies);
          positions.push_back({10+a,7,99+k,(a+k)%2 ? -lots : lots});
        }
      }
      for (U r=0;r<routes;++r) {
        const U j=d*routes+r;
        assert(counters[j]->revoke(*grants[j]));
        receipts.push_back(counters[j]->history().value());
        const auto& history=receipts.back();
        assert(history.cut.orders==per_day/routes && !history.cut.reserved);
        for (const auto& fact:history.facts()) if (fact.kind==Kind::Fill) {
          const auto& plan=fact.plan;
          orders.push_back({plan.account_id,7,plan.instrument_id,plan.order_id,plan.reservation_id,
              plan.intent_id,{0,1,0,99,0,plan.side==Side::Buy ? 1 : -1,true,false,false,false,false,0}});
        }
      }
      assert(orders.size()==per_day);
      const auto began=Clock::now();
      auto image=Replay::open(cfg_day,dir/std::to_string(d),seal);
      assert(image);
      image->advance(UINT64_MAX);
      const U generation=cfg_day.group.generation+(per_day-1)/c.generation_orders;
      const auto check=image->reconcile({seal,generation,cfg_day.partitions[0].scope.trading_day,
                                         cash,positions,orders,receipts});
      assert(check.complete && !check.first_conflict && check.compared==2*per_day);
      std::printf("controller_segment=%zu verified_rows=%zu verified_external_facts=%zu "
                  "catchup_ns=%zu replay_reconcile_ms=%zu\n",
          size_t(cfg_day.group.generation),size_t(seal.cut.attempted),size_t(check.compared),
          size_t(catchup_ns),size_t(ns(Clock::now()-began)/1000000));
    }
    return passed;
  }
  auto group=Group::start(c,file,io);
  assert(group && group->slot_capacity()==500000);
  if constexpr (Mixed) assert(group->start_replica(dir/"daily-replica"));
  if (lag) monitor=std::thread([&] {
    assert(stalled.reached.try_acquire_for(120s));
    const auto deadline=Clock::now()+120s;
    std::thread copier;
    // Sample on a cold thread. Measure catch-up to a fixed release cut,
    // independent of the moving publication cursor and copy duration.
    for (;;) {
      const auto p=group->archive_progress();
      const auto m=group->replica_progress();
      assert(m && Clock::now()<deadline && p.published>=p.local.confirmed &&
             m->published>=m->local.confirmed);
      primary_peak=std::max<U>(primary_peak,p.published-p.local.confirmed);
      mirror_peak=std::max<U>(mirror_peak,m->published-m->local.confirmed);
      if (!target && p.published>=150000 && m->local.confirmed>0) {
        assert(!p.local.confirmed);
        target=p.published;
        mirror_cut=m->local.confirmed;
        released=Clock::now();
        stalled.go.release();
        copier=std::thread([&] {
          prefix=group->copy_prefix(dir/"daily-prefix");
          copied=Clock::now();
        });
      }
      if (target && p.local.confirmed>=target) {
        confirmed=p.local.confirmed;
        catchup_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-released).count();
        break;
      }
      std::this_thread::sleep_for(1ms);
    }
    copier.join();
  });
  std::array<std::unique_ptr<FencedCounterV1>,routes> venues;
  {
    // The receiving endpoint, not the order payload, owns each channel.
    // Slot generation rollover never creates a new receiver term.
    const U term=c.group.generation;
    using Receiver=FencedCounterV1;
    using Dispatch=CounterDispatchV1;
    std::array<std::optional<Receiver::Channel>,routes> grants;
    for (U r=0;r<routes;++r) {
      venues[r]=std::make_unique<Receiver>(c.partitions[r].scope,depth/accounts,
                                          per_route,2*per_route+4*depth/routes);
      auto grant=venues[r]->activate(*venues[r]->cut(),term,0,1);
      assert(grant);
      grants[r].emplace(std::move(*grant));
    }
    struct rusage before{},after{};
    assert(!getrusage(RUSAGE_SELF,&before));
    start=Clock::now()+100ms;
    std::thread producer([&]{ publish(&c); });
    placement.enter();
    configure_latency_thread(0);
#if defined(__linux__)
    struct rusage owner_start{},owner_end{};
    assert(!getrusage(RUSAGE_THREAD,&owner_start));
#endif
    const auto fill=[&](U i) {
      const auto& order=pending[i%depth];
      const U r=i%routes,ordinal=i/routes;
      const auto& p=c.partitions[r];
      Fact report{0,Kind::Fill,order.plan,ordinal+1,ordinal+2,700000+ordinal,900000+i,0,1,99};
      auto lane=group->find_order(order.plan.order_id);
      if constexpr (Recovery) if (i<depth)
        assert(lane && group->active_slot(*lane) && group->active_slot(*lane)->index==i);
      assert(lane && lane==group->order_lane(r,ordinal) && venues[r]->try_report(p.scope,report)==Dispatch::Applied &&
          group->report(*lane,p.scope,report,instant()+2)==Step::Reported);
      if constexpr (Recovery) if (i<depth) {
        // The first wave acquired fresh slots in issue order.
        stale[i]=report;
        old_lanes[i]=*lane;
      }
      reported[i]=instant();
    };
    test::owner_allocations=test::owner_deallocations=0;
    test::count_owner_allocations=true;
    U peak_queue=0;
    for (U i=0;i<count;++i) {
      const U r=i%routes,ordinal=i/routes;
      const auto& p=c.partitions[r];
      if (soak && i>=rate*2) std::this_thread::sleep_until(
          start+std::chrono::nanoseconds(offset(i))-lead);
      auto status=group->poll_quote(r,inbox,512);
      while (status==Status::Empty) status=group->poll_quote(r,inbox,512,false);
      assert(status==Status::Ok);
      peak_queue=std::max(peak_queue,U(inbox.pending()));
      const auto tick=inbox.front();
      assert(tick.status==Status::Ok && tick.value && tick.value->sequence==ordinal+1);
      const auto& q=*tick.value;
      input[i]=instant();
      assert(group->quote(r,q,input[i]+2,input[i]+2)==Step::Reserved);
      const auto lane=group->order_lane(r,ordinal);
      auto& order=pending[i%depth];
      // Reuse the existing submit clock. Store only after D, without
      // taking an extra timestamp or moving either acceptance boundary.
      const auto dispatch=instant();
      assert(lane && group->submit(*lane,dispatch+2,order)==Step::Submitted);
      submitted[i]=instant();
      const MemoryDispatchTimeV1 timing{q.exchange_time_ns,q.receive_time_ns,input[i]+2,
                                        p.strategy.max_age_ns};
      assert(venues[r]->try_command(*grants[r],term,p.scope,order,timing,instant()+2)==Dispatch::Applied);
      accepted[i]=instant();
      before_submit[i]=dispatch;
      // Replay the first occupant's fill while its physical slot is live
      // again. Cover each slot exactly once in each successor generation.
      if constexpr (Recovery) if (i>=c.generation_orders && i%c.generation_orders<depth) {
        const auto slot=group->active_slot(*lane);
        assert(slot && slot->index<depth && slot->generation==c.group.generation+i/c.generation_orders);
        const U j=slot->index;
        assert(last_checked[j]!=slot->generation);
        last_checked[j]=slot->generation;
        const auto held=group->account_reserved(p.scope.account_id);
        assert(!group->active_slot(old_lanes[j]) && group->active_count()==depth);
        assert(group->report(old_lanes[j],c.partitions[j%routes].scope,stale[j],instant()+2)==Step::Replay);
        const auto after=group->active_slot(*lane);
        assert(after && after->index==j && after->generation==slot->generation &&
               group->account_reserved(p.scope.account_id)==held && group->active_count()==depth);
        ++duplicate_count;
      }
      assert(order.plan.intent_id==p.strategy.intent_id_base+ordinal+1 &&
          order.plan.account_id==p.scope.account_id && order.plan.instrument_id==p.scope.instrument_id &&
          order.plan.side==p.strategy.side && order.plan.limit_price_ticks==p.strategy.threshold_ticks);
      if (i+1==depth || (i+1)%c.generation_orders==0) {
        assert(group->active_count()==depth);
        for (U a=0;a<accounts;++a) assert(group->account_reserved(10+a)==depth/accounts);
        for (U j=0;j<routes;++j)
          assert(venues[j]->active_reserved(*grants[j])==depth/routes);
      }
      // The queue owns the immutable book through D. Retire exactly once
      // and leave producer-only timestamp arrays untouched until join.
      assert(inbox.discard_front()==Status::Ok);
      // Same order of business events. Drain the oldest eligible report
      // immediately after D, without waiting for the next independent tick.
      if (i+1>=depth) fill(i+1-depth);
    }
    for (U i=count-depth+1;i<count;++i) fill(i);
    test::count_owner_allocations=false;
#if defined(__linux__)
    assert(!getrusage(RUSAGE_THREAD,&owner_end));
    std::printf("owner_minor=%ld owner_major=%ld owner_preemptions=%ld owner_voluntary=%ld\n",
        owner_end.ru_minflt-owner_start.ru_minflt,owner_end.ru_majflt-owner_start.ru_majflt,
        owner_end.ru_nivcsw-owner_start.ru_nivcsw,owner_end.ru_nvcsw-owner_start.ru_nvcsw);
#endif
    producer.join();
    assert(!test::owner_allocations && !test::owner_deallocations &&
        group->active_count()==0 && group->generation()==c.group.generation+3);
    for (U r=0;r<routes;++r) {
      auto& v=*venues[r];
      assert(v.revoke(*grants[r]) && !v.active_reserved(*grants[r]));
      const auto verified=v.history();
      // Even when a stale producer claims a successor term, the revoked
      // channel cannot redeliver an old submit or create a new effect.
      assert(v.try_command(*grants[r],term+1,c.partitions[r].scope,pending[r],{},UINT64_MAX)
             ==Dispatch::Fenced);
      const auto& p=c.partitions[r];
      const auto signed_lots=p.strategy.side==Side::Buy ? std::int64_t(per_route) : -std::int64_t(per_route);
      assert(verified && verified->cut.orders==per_route && verified->facts().size()==per_route*2 &&
          verified->cut.position==signed_lots && !verified->cut.reserved &&
          group->position(p.scope.account_id,7,p.scope.instrument_id)==signed_lots*std::int64_t(strategies) &&
          group->account_reserved(p.scope.account_id)==0);
      U sends=0,fills=0;
      for (const auto& fact:verified->facts()) {
        const auto n=fact.kind==Kind::Submit ? sends++ : fills++;
        const auto lane=group->order_lane(r,n);
        assert(lane && group->find_order(fact.plan.order_id)==lane &&
            fact.plan.intent_id==p.strategy.intent_id_base+n+1 && fact.quote_sequence==n+1 &&
            fact.plan.account_id==p.scope.account_id && fact.plan.instrument_id==p.scope.instrument_id &&
            fact.plan.side==p.strategy.side && fact.lots==1);
        if (fact.kind!=Kind::Submit)
          assert(fact.kind==Kind::Fill && fact.price_ticks==99 && fact.source_sequence==n+2 &&
                 fact.event_id==700000+n && fact.execution_id==900000+n*routes+r && fills<=sends);
      }
      assert(fills==per_route && sends==per_route);
      receipts.push_back(*verified);
    }
    assert(!getrusage(RUSAGE_SELF,&after));
    std::printf("minor=%ld major=%ld involuntary=%ld maxrss=%ld\n",
        after.ru_minflt-before.ru_minflt,after.ru_majflt-before.ru_majflt,
        after.ru_nivcsw-before.ru_nivcsw,after.ru_maxrss);
    assert(!inbox.pending());
    placement.leave();
    measure(peak_queue);
    if (close) {
      if (soak) assert(accepted.back()>=86400*second);
      assert(group->close_day(20241129,instant()+2)==Step::DayClosed);
      std::printf("elapsed_ns=%zu closed_day=20241128 next_day=20241129\n",size_t(instant()));
    }
  }
  if (monitor.joinable()) monitor.join();
  const auto end=Clock::now();
  std::optional<runtime::ReplaySealV1> replica_cut;
  auto seal=group->finish();
  assert(seal);
  if constexpr (Mixed) {
    const auto mirror=group->finish_replica();
    if constexpr (Recovery) replica_cut=mirror;
    assert(mirror && mirror->manifest==seal->manifest && mirror->cut.attempted==seal->cut.attempted &&
           mirror->file.length==seal->file.length && mirror->file.crc32==seal->file.crc32 &&
           mirror->file.inode!=seal->file.inode && group->replica_progress()->local.verified==seal->cut.attempted);
    std::printf("replica_rows=%zu replica_bytes=%zu\n",size_t(mirror->cut.attempted),size_t(mirror->file.length));
  }
  if (lag) {
    assert(prefix && prefix->cut.attempted>=target && prefix->cut.attempted<seal->cut.attempted &&
           catchup_ns && seal->file.length%seal->cut.attempted==0);
    const auto width=seal->file.length/seal->cut.attempted;
    std::printf("release_rows=%zu mirror_confirmed_at_release=%zu sampled_primary_peak_rows=%zu "
                "sampled_primary_peak_bytes=%zu sampled_mirror_peak_rows=%zu sampled_mirror_peak_bytes=%zu "
                "catchup_ns=%zu confirmed_rows_per_s=%zu snapshot_rows=%zu suffix_rows=%zu\n",
        size_t(target),size_t(mirror_cut),size_t(primary_peak),size_t(primary_peak*width),
        size_t(mirror_peak),size_t(mirror_peak*width),size_t(catchup_ns),size_t(confirmed*second/catchup_ns),
        size_t(prefix->cut.attempted),size_t(seal->cut.attempted-prefix->cut.attempted));
  }
  const auto counter_cut=group->compare_counter_facts(receipts);
  assert(counter_cut.complete && !counter_cut.first_conflict && counter_cut.compared==count*2);
  const auto retired=group->archive_progress().reclaimed_payload_bytes;
  assert(retired>0);
  std::printf("reclaimed_payload_bytes=%zu\n",size_t(retired));
  const auto capacity=group->capacity(0);
  assert(capacity && capacity->issued==per_route && !capacity->active_slots &&
         capacity->unused_bytes_released && capacity->slot_limit==500000);
  std::printf("history_rows=%zu row_budget=%zu unused_reservation_bytes_released=%zu "
              "retained_history_bound=%zu planned_bytes=%zu ceiling_bytes=%zu\n",
      size_t(capacity->published_rows),size_t(capacity->row_limit),
      size_t(capacity->unused_bytes_released),size_t(capacity->retained_history_bound),
      size_t(capacity->planned_bytes),size_t(capacity->ceiling_bytes));
  group.reset();
  const auto sealed=Clock::now();
  if (lag) {
    auto snapshot=Group::Replay::open(c,dir/"daily-prefix",*prefix);
    assert(snapshot);
    snapshot->advance(UINT64_MAX);
    assert(snapshot->complete());
    group=Group::Replay::resume_reports(std::move(snapshot),file,*seal,dir/"daily-copy");
  } else group=Group::reopen(c,file,*seal,dir/"daily-copy");
  assert(group && !group->active_count() && group->generation()==c.group.generation+3);
  for (U a=0;a<accounts;++a) {
    assert(group->account_reserved(10+a)==0);
    for (U k=0;k<contracts;++k) {
      const auto lots=std::int64_t(per_route*strategies);
      assert(group->position(10+a,7,99+k)==((a+k)%2 ? -lots : lots));
    }
  }
  Fact out{};
  for (U i=0;i<count;++i) {
    const auto lane=group->order_lane(i%routes,i/routes);
    assert(lane && group->balance(*lane)->external==1 && !group->active_slot(*lane));
  }
  assert(group->submit(0,UINT64_MAX,out)==(close ? Step::Refused : Step::Replay) && out==Fact{});
  auto second_seal=group->finish();
  assert(second_seal && second_seal->cut.attempted==seal->cut.attempted);
  std::vector<FencedCounterV1::History> reversed(receipts.rbegin(),receipts.rend());
  const auto checked=group->compare_counter_facts(reversed);
  assert(checked.complete && checked.compared==count*2);
  std::printf("verified_external_facts=%zu\n",size_t(checked.compared));
  const auto progress=group->archive_progress();
  assert(progress.local.verified==progress.published && progress.published==seal->cut.attempted);
  std::printf("verified_rows=%zu seal_ms=%zu replay_and_reseal_ms=%zu\n",
      size_t(seal->cut.attempted),size_t(ns(sealed-end)/1000000),size_t(ns(Clock::now()-sealed)/1000000));
  std::fflush(stdout);
  if constexpr (Mixed) {
    // Independent post-run validation. The timed owner and its preallocated
    // lanes must be released before building the second replay image.
    group.reset();
    using Replay=Group::Replay;
    std::vector<Replay::AccountCut> cash;
    std::vector<Replay::PositionCut> positions;
    std::vector<Replay::OrderCut> orders;
    orders.reserve(count);
    constexpr U opening=100000000,filled=count/accounts;
    for (U a=0;a<accounts;++a) {
      cash.push_back({{c.group,10+a,prototype.reference.currency,opening,100,2},
          {seal->cut.attempted,filled,0,opening-2*filled,opening-102*filled,100*filled,0,2*filled,0},
          depth/accounts});
      for (U k=0;k<contracts;++k) {
        const auto lots=std::int64_t(per_route*strategies);
        positions.push_back({10+a,7,99+k,(a+k)%2 ? -lots : lots});
      }
    }
    for (const auto& history:reversed) {
      for (const auto& fact:history.facts()) {
        if (fact.kind!=Kind::Fill) continue;
        const auto& plan=fact.plan;
        orders.push_back({plan.account_id,7,plan.instrument_id,plan.order_id,plan.reservation_id,
            plan.intent_id,{0,1,0,99,0,plan.side==Side::Buy ? 1 : -1,true,false,false,false,false,0}});
      }
    }
    assert(orders.size()==count);
    auto cold_config=c;
    cold_config.memory_budget_bytes=8ULL<<30;
    Replay::BudgetPool pool(cold_config.memory_budget_bytes+(2ULL<<30));
    auto image=Replay::open(cold_config,dir/"daily-copy",*second_seal,&pool);
    assert(pool.available()==(2ULL<<30));
    assert(image && image->source_history_bytes()<capacity->published_rows*96*sizeof(U));
    std::printf("replay_source_history_bound=%zu\n",size_t(image->source_history_bytes()));
    image->advance(UINT64_MAX);
    Replay::Reconciliation proof{*seal,c.group.generation+3,close ? 20241129u : 20241128u,
                                 cash,positions,orders,reversed};
    std::array<FencedCounterV1*,routes> endpoints{};
    for (U r=0;r<routes;++r) endpoints[r]=venues[routes-r-1].get();
    const auto package=image->handoff(18,1,dir/"daily-copy",proof,endpoints);
    assert(package && package->external_facts==count*2 && package->lines.size()==count &&
           package->orders.size()==count && package->accounts.size()==accounts &&
           package->positions.size()==accounts*contracts && package->receivers.size()==routes &&
           package->origin.file==seal->file && package->local.file==second_seal->file);
    // Check ordered settlement output against independent receiver histories.
    // A matching account total alone would miss swapped fill identities.
    const auto& lines=package->lines;
    std::array<U,routes> cursor{};
    for (U i=0;i<count;++i) {
      const auto r=i%routes;
      const auto facts=receipts[r].facts();
      auto& j=cursor[r];
      while (j<facts.size() && facts[j].kind==Kind::Submit) ++j;
      assert(j<facts.size());
      const auto& f=facts[j++];
      const auto& scope=c.partitions[r].scope;
      const auto& line=lines[i];
      const auto& original=line.original;
      assert(f.kind==Kind::Fill && original.execution_id==f.execution_id &&
             original.envelope.event_id==f.event_id && original.envelope.producer_sequence==f.source_sequence &&
             original.envelope.tenant_id==scope.tenant_id && original.envelope.producer_id==scope.producer_id &&
             original.envelope.partition_key==scope.partition_key && line.source_epoch==scope.epoch &&
             original.venue_session_id==scope.venue_session_id && original.order_id==f.plan.order_id &&
             original.instrument_id==f.plan.instrument_id && original.account_id==f.plan.account_id &&
             original.order_revision==f.plan.order_revision && original.venue_id==f.plan.venue_id &&
             original.envelope.correlation_id==f.plan.plan_id && original.envelope.causation_id==f.plan.plan_id &&
             original.side==f.plan.side && original.quantity_lots==f.lots && original.price_ticks==f.price_ticks &&
             line.effective_lots==f.lots && line.effective_price_ticks==f.price_ticks && !line.correction);
    }
    for (U r=0;r<routes;++r) assert(cursor[r]==receipts[r].facts().size());
    std::printf("verified_settlement_lines=%zu\n",lines.size());
    if (Recovery || !lag) { // Include sealed rollover and soak runs after the measured window.
      // Outside the timed workload. Exercise the complete snapshot with a
      // receiver restart between submission and independent confirmation.
      const auto latest=[&] { return seal; };
      auto delivery=Delivery::prepare_current(*image,18,dir/"daily-copy",proof,endpoints,
                                              latest,pool,256ULL<<20);
      assert(delivery && delivery->projection()->amounts.size()==count);
      const auto downstream=dir/"downstream";
      assert(delivery && std::filesystem::create_directory(downstream));
      {
        TestConsumer consumer(downstream,delivery->key());
        assert(delivery->submit_once(consumer,dir)==Delivery::Status::Unknown);
      }
      TestConsumer recovered(downstream,delivery->key());
      assert(delivery->resolve(recovered)==Delivery::Status::Confirmed && !recovered.submits);
      assert(delivery->payload_bytes()==std::filesystem::file_size(downstream/"committed"));
      if constexpr (Recovery) {
        const U bytes=delivery->payload_bytes();
        delivery.reset();
        image.reset();
        assert(replica_cut);
        const auto t0=Clock::now();
        assert(pool.available()==(10ULL<<30));
        image=Replay::open(cold_config,dir/"daily-replica",*replica_cut,&pool);
        assert(image);
        image->advance(UINT64_MAX);
        assert(image->complete() && image->reconcile(proof).complete);
        const auto t1=Clock::now();
        auto backup=Delivery::prepare_current(*image,18,dir/"daily-replica",proof,endpoints,latest,pool,bytes);
        assert(backup && backup->payload_bytes()==bytes);
        TestConsumer restored(downstream,backup->key());
        assert(backup->submit_once(restored,dir)==Delivery::Status::Unknown && !restored.submits);
        assert(backup->resolve(restored)==Delivery::Status::Confirmed && !restored.submits);
        ++cash[0].cash.commission;
        assert(!image->reconcile(proof).complete);
        --cash[0].cash.commission;
        assert(duplicate_count==3*depth);
        // A fresh controller cannot rely on the first controller's local
        // marker. Only the simulated downstream can deduplicate this request.
        backup.reset();
        auto clean=Delivery::prepare_current(*image,18,dir/"daily-replica",proof,endpoints,latest,pool,bytes);
        const auto independent=dir/"independent";
        assert(clean && std::filesystem::create_directory(independent));
        const auto prior=runtime::verified_file_cut_v1(downstream/"committed");
        TestConsumer peer(downstream,clean->key());
        assert(prior && clean->submit_once(peer,independent)==Delivery::Status::Unknown &&
               peer.submits==1 && clean->resolve(peer)==Delivery::Status::Confirmed &&
               runtime::verified_file_cut_v1(downstream/"committed")==prior);
        std::printf("duplicate_reports=%zu independent_requests=%d committed_unchanged=1\n",
          size_t(duplicate_count),peer.submits);
        std::printf("verified_replica_bytes=%zu full_replay_ms=%zu verify_both_controllers_ms=%zu shared_marker_submits=%d\n",
          size_t(bytes),size_t(ns(t1-t0)/1000000),size_t(ns(Clock::now()-t1)/1000000),restored.submits);
      }
      std::printf("downstream_confirmed_orders=%zu downstream_bytes=%zu\n",orders.size(),
          size_t(std::filesystem::file_size(downstream/"committed")));
    }
    // Preserve total lots and cash while swapping two order owners.
    std::swap(orders.front().account,orders.back().account);
    assert(orders.front().account!=orders.back().account && !image->reconcile(proof).complete);
    std::printf("verified_accounts=%zu verified_positions=%zu verified_orders=%zu verified_receipts=%zu\n",
        cash.size(),positions.size(),orders.size(),reversed.size());
  }
  // Optional offline timeline. Nothing here runs during the measured
  // window. The preceding fill completes after D, starting at order 32.
  if (!close && std::getenv("GTRADER_QUEUE_TIMELINE")) {
    std::printf("queue_clock %zu %zu %zu %zu\n",size_t(ns(start.time_since_epoch())),
        size_t(lag ? ns(released-start) : 0),size_t(lag ? ns(copied-start) : 0),size_t(catchup_ns));
    for (U i=0;i<count;++i) {
      const U previous=i ? accepted[i-1] : 0;
      const U ready=i>=depth ? reported[i-depth] : previous;
      assert(previous<=ready && ready<=input[i] && arrivals[i]<=input[i]);
      if (input[i]-arrivals[i]<1000000) continue;
      std::printf("queue_tail %zu %zu %zu %zu %zu %zu %zu\n",size_t(i),size_t(arrivals[i]),
          size_t(input[i]),size_t(accepted[i]),size_t(i ? input[i-1] : 0),
          size_t(previous),size_t(ready));
    }
  }
  return passed;
}

// Supervise a process whose primary commit never returns. The independent
// receiver and the replica seal remain outside that process at termination.
void wedged_primary(const Path& dir) {
  auto c=config();
  c.partitions.resize(1);
  c.active_slots=2;
  const auto& scope=c.partitions.front().scope;
  FencedCounterV1 receiver(scope,8,2,32);
  const auto channel=receiver.activate(*receiver.cut(),1,0,1);
  assert(channel);
  struct Receipt {
    Fact order;
    runtime::ReplaySealV1 seal;
  };
  static_assert(std::is_trivially_copyable_v<Receipt> && sizeof(Receipt)<=512);
  int pipe[2]{};
  assert(!::socketpair(AF_UNIX,SOCK_STREAM,0,pipe));
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ::close(pipe[0]);
    std::binary_semaphore entered{0};
    const auto stall=[](void* signal,int) noexcept -> int {
      static_cast<std::binary_semaphore*>(signal)->release();
      for (;;) ::pause();
    };
    auto g=Group::start(c,dir/"wedged",{&entered,nullptr,stall});
    assert(g && entered.try_acquire_for(10s) && g->start_replica(dir/"surviving"));
    Receipt receipt{};
    assert(g->quote(0,test::MemoryFixture{}.quote(1),105,105)==Step::Reserved);
    assert(g->submit(0,106,receipt.order)==Step::Submitted);
    assert(g->request_archive_stop() && !g->archive_progress().local.confirmed);
    const auto backup=g->finish_replica();
    assert(backup);
    receipt.seal=*backup;
    assert(::write(pipe[1],&receipt,sizeof receipt)==sizeof receipt);
    // Even if the primary never returns, supervisor loss cannot strand
    // this test process. No destructor is allowed to certify a partial cut.
    char byte{};
    while (::read(pipe[1],&byte,1)>0) {}
    _exit(75);
  }
  ::close(pipe[1]);
  pollfd ready{pipe[0],POLLIN,0};
  Receipt receipt{};
  const bool received=::poll(&ready,1,15000)>0 &&
      ::read(pipe[0],&receipt,sizeof receipt)==sizeof receipt;
  if (!received) {
    ::kill(child,SIGKILL);
    ::waitpid(child,nullptr,0);
  }
  assert(received);
  assert(receiver.try_command(*channel,1,scope,receipt.order,{100,101,105,10},106)==CounterDispatchV1::Applied);
  assert(receiver.revoke(*channel));
  assert(receiver.try_command(*channel,2,scope,receipt.order,{},107)==CounterDispatchV1::Fenced);
  ::close(pipe[0]);
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==75);
  auto history=receiver.history();
  assert(history && history->cut.reserved==8);
  assert(!Group::reopen(c,dir/"wedged",receipt.seal,dir/"false-recovery"));
  auto recovered=Group::reopen(c,dir/"surviving",receipt.seal,dir/"reconciled");
  Fact extra{};
  assert(recovered && !recovered->checkpoint() && recovered->account_reserved(10)==8 &&
         recovered->submit(0,108,extra)==Step::Replay && extra==Fact{});
  Fact fill{0,Kind::Fill,receipt.order.plan,1,2,702,501,0,2,99};
  assert(receiver.try_report(scope,fill)==CounterDispatchV1::Applied);
  assert(recovered->report(0,scope,fill,109)==Step::Reported &&
         recovered->report(0,scope,fill,109)==Step::Replay &&
         recovered->account_reserved(10)==6);
  const auto reconciled=recovered->finish();
  assert(reconciled);
  assert(!recovered->compare_counter_facts(std::span{&*history,1}).complete);
  const auto current=receiver.history();
  assert(current && current->cut.reserved==6 && current->cut.position==2 &&
         recovered->compare_counter_facts(std::span{&*current,1}).complete);
  using Replay=Group::Replay;
  auto replay=Replay::open(c,dir/"reconciled",*reconciled);
  assert(replay);
  replay->advance(UINT64_MAX);
  Replay::AccountCut account{{c.group,10,c.partitions.front().reference.currency,10000,100,2},
      {reconciled->cut.attempted,2,6,9996,9184,200,600,4,12},2};
  Replay::PositionCut position{10,7,99,2};
  Replay::OrderCut order{10,7,99,902,802,100,{0,2,6,198,0,2,true,false,false,false,false,0}};
  Replay::Reconciliation evidence{*reconciled,c.group.generation,20241128,
      {&account,1},{&position,1},{&order,1},{&*history,1}};
  assert(!replay->reconcile(evidence).complete);
  evidence.receivers={&*current,1};
  const auto verified=replay->reconcile(evidence);
  assert(verified.complete && verified.compared==2);
  evidence.origin=receipt.seal;
  assert(!replay->reconcile(evidence).complete);
}

void restart(const Path& dir) {
  auto c=config();
  int receipt[2]{};
  assert(::pipe(receipt)==0);
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ::close(receipt[0]);
    auto g=Group::start(c,dir/"child");
    auto q=test::MemoryFixture{}.quote(1);
    assert(g && g->quote(0,q,105,105)==Step::Reserved && g->quote(1,q,105,105)==Step::Reserved);
    const auto seal=g->finish();
    static_assert(std::is_trivially_copyable_v<runtime::ReplaySealV1>);
    assert(seal && ::write(receipt[1],&*seal,sizeof *seal)==sizeof *seal);
    _exit(0);
  }
  ::close(receipt[1]);
  runtime::ReplaySealV1 seal{};
  assert(::read(receipt[0],&seal,sizeof seal)==sizeof seal);
  ::close(receipt[0]);
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
  auto wrong=c;
  ++wrong.partitions[1].order;
  assert(!Group::reopen(wrong,dir/"child",seal,dir/"mixed"));
  auto other=Group::start(wrong,dir/"other");
  auto q=test::MemoryFixture{}.quote(1);
  assert(other && other->quote(0,q,105,105)==Step::Reserved && other->quote(1,q,105,105)==Step::Reserved);
  auto other_cut=other->checkpoint();
  assert(other_cut && other->finish());
  assert(!Group::recover(wrong,*other_cut,dir/"child",seal,dir/"mixed"));
  auto g=Group::reopen(c,dir/"child",seal,dir/"parent");
  assert(g && g->balance(0)->reserved==8 && g->balance(1)->reserved==4);
  Fact output{};
  assert(g->submit(0,106,output)==Step::Refused && output==Fact{});
  assert(g->confirm(0,1,pair,106)==Step::Refused && g->finish());
}

}
int main(int argc,char** argv) {
  char root[]="/tmp/gtrader-group-XXXXXX";
  assert(::mkdtemp(root));
  if (argc==2 && std::string_view(argv[1])=="--fill-pool") {
    fill_pool(root);
    std::filesystem::remove_all(root);
    return 0;
  }
  const bool functional=argc==3 && std::string_view(argv[2])=="--functional-only";
  if ((argc==2 || functional) && std::string_view(argv[1]).starts_with("--controller-")) {
    const std::string_view mode=argv[1];
    bool passed=false;
    if (mode=="--controller-daily-capacity") passed=daily_capacity<false,false,true>(root,4000);
    else if (mode=="--controller-multi-capacity") passed=daily_capacity<true,false,true>(root,4000);
    else if (mode=="--controller-lag-capacity") passed=daily_capacity<true,false,true>(root,4000,false,false,true);
    else if (mode=="--controller-generation-recovery") passed=daily_capacity<true,true,true>(root,4000,false,true,true);
    else return 2;
    std::filesystem::remove_all(root);
    std::printf("functional=passed performance=%s enforce_performance=%d\n",
        passed ? "passed" : "missed",!functional);
    return (passed || functional) ? 0 : 1;
  }
  const bool soak=argc==2 && std::string_view(argv[1])=="--soak-24h";
  const bool rollover_run=argc==2 && std::string_view(argv[1])=="--peak-rollover";
  const bool recovery=(argc==2 || functional) && std::string_view(argv[1])=="--generation-recovery";
  const bool lag=(argc==2 || functional) && std::string_view(argv[1])=="--lag-capacity";
  if (recovery || lag || soak || rollover_run || ((argc==2 || functional) && (std::string_view(argv[1])=="--daily-capacity" ||
                  std::string_view(argv[1])=="--multi-capacity"))) {
    bool passed;
    if (recovery) passed=daily_capacity<true,true>(root,4000,false,true,true);
    else if (lag || soak || rollover_run || std::string_view(argv[1])=="--multi-capacity") {
      try {
        passed=daily_capacity<true>(root,4000,soak,soak || rollover_run,lag);
      } catch (const std::invalid_argument& error) {
        std::fprintf(stderr,"%s\n",error.what());
        std::filesystem::remove_all(root);
        return 2;
      }
    }
    else passed=daily_capacity<false>(root,4000);
    std::filesystem::remove_all(root);
    std::printf("functional=passed performance=%s enforce_performance=%d\n",
        passed ? "passed" : "missed",!functional);
    return (passed || functional) ? 0 : 1;
  }
  assert(argc==1);
  archive_wait_budget();
  compacted_history_masks();
  unpublished_rows();
  for (auto mode:{"unix","tcp","authenticated-tcp"}) transport(root,mode);
  continuous(root);
  independent_counters(root);
  group_takeover(root,true);
  group_takeover(root,false);
  many_accounts(root);
  shared_feed_boundaries(root);
  assert(std::filesystem::create_directory(Path(root)/"settlement-case"));
  same_quote(Path(root)/"settlement-case");
  withdrawal(root);
  overlap(root);
  rollover(root);
  protective_fence(root);
  rolling(root);
  wedged_primary(root);
  restart(root);
  local_drain(Path(root)/"standard",false,false);
  local_drain(Path(root)/"drain",true,false);
  local_drain(Path(root)/"drain-failure",true,true);
  local_drain(Path(root)/"primary-standard",false,false,true);
  local_drain(Path(root)/"primary-drain",true,false,true);
  local_drain(Path(root)/"primary-failure",true,true,true);
  local_drain(Path(root)/"primary-transport",true,false,true,true);
  local_drain(Path(root)/"mirror-transport",true,false,false,true);
  local_drain(Path(root)/"primary-short",true,true,true,true);
  local_drain(Path(root)/"mirror-short",true,true,false,true);
  replay_drain_budget(root);
  immutable_copy_batch(root);
  live_prefix(root);
  scenario(root);
  exclusive_accounts(root);
  continuity_receipts(root);
  archive_relay(root);
  counter_discrepancy(root);
  archive_catchup(root);
  failures(root);
  std::filesystem::remove_all(root);
}
