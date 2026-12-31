#pragma once
#include "scene_v2.hpp"
#include "timing_v2.hpp"
#include <bit>
#include <sys/stat.h>

// Private format for this offline simulator. The controller writes immutable
// logical words, never C++ object layouts or process-local channel handles.
namespace {
namespace control_v2 {
namespace fs=std::filesystem;
using Words=std::vector<U>;
using Seal=runtime::ReplaySealV1;
using Book=RollingAccountsV1;
using I=std::int64_t;
constexpr U format=0x4754433200000001ULL;

inline bool directory(const Path& p) { return fs::is_directory(fs::symlink_status(p)); }
inline bool regular(const Path& p) { return fs::is_regular_file(fs::symlink_status(p)); }
inline bool absent(const Path& p) { return fs::symlink_status(p).type()==fs::file_type::not_found; }

inline void sync_directory(const Path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
  require(fd>=0,"control directory open");
  const int status=::fsync(fd);
  require(!::close(fd) && !status,"control directory sync");
}

// Cold proof publication only. Keep the journal's native write loop and
// error handling. Its sync callback runs once after the last byte is written.
struct WriteTimes {
  U opened{},written{},synced{},closed{};
  static int sync(void* context,int fd) noexcept {
    static_cast<WriteTimes*>(context)->written=elapsed_ns();
    return ::fsync(fd);
  }
};

inline void write(const Path& file,Words data,WriteTimes* times=nullptr) {
  data.push_back(Storage::stamp(data));
  const int fd=::open(file.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
  require(fd>=0,"exclusive control evidence");
  runtime::JournalCommitIoV1 io{};
  if (times) {
    times->opened=elapsed_ns();
    io={times,nullptr,WriteTimes::sync};
  }
  const auto status=runtime::journal_commit_bytes_v1(fd,
      {reinterpret_cast<const std::uint8_t*>(data.data()),data.size()*sizeof(U)},io);
  if (times) times->synced=elapsed_ns();
  require(!::close(fd) && status==runtime::JournalCommitStatusV1::Durable,"control evidence sync");
  if (times) times->closed=elapsed_ns();
  sync_directory(file.parent_path());
}

inline Words read(const Path& file,U limit) {
  require(regular(file) && fs::hard_link_count(file)==1,"missing or shared control evidence");
  const auto bytes=fs::file_size(file);
  require(bytes && bytes<=limit && bytes%sizeof(U)==0,"control evidence size");
  Words data(bytes/sizeof(U));
  std::ifstream input(file,std::ios::binary);
  require(input.read(reinterpret_cast<char*>(data.data()),bytes) && input.peek()==EOF,
          "control evidence length");
  const U expected=data.back();
  data.pop_back();
  require(!data.empty() && Storage::stamp(data)==expected,"control evidence checksum");
  return data;
}

inline Words header(const Path& root,const Path& controller,const Scenario& s) {
  struct stat a{},b{};
  require(directory(root) && directory(controller) && !fs::equivalent(root,controller) &&
          !::lstat(root.c_str(),&a) && !::lstat(controller.c_str(),&b),"separate recovery directories");
  return {format,U(a.st_dev),U(a.st_ino),U(b.st_dev),U(b.st_ino),
          s.accounts,s.strategies,s.contracts,s.rounds,s.segments,s.slots,s.interval_us,
          s.day,s.next_day,s.depth,s.mixed,s.order_slots,s.budget_mib,s.overlap};
}

inline Words closing(U term,const Book& book,const Scenario& s) {
  require(term && book.accounts().size()==s.accounts,"closing account set");
  Words data{format,term,book.open_layers()};
  for (const auto& [id,x]:book.accounts()) {
    data.insert(data.end(),{id,U(x.opening_balance),U(x.realized),U(x.unrealized),
        U(x.commission),U(x.used_margin),U(x.frozen_margin),U(x.frozen_commission),
        U(x.balance),U(x.equity),U(x.available),x.opened_lots,x.closed_lots});
    for (U k=0;k<s.contracts;++k) data.push_back(U(book.position(id,7,99+k).value()));
  }
  return data;
}

inline Words encode(const Config& c,const R::Reconciliation& proof,const Seal& owner,U limit_words) {
  const auto& m=owner.manifest;
  const auto& g=c.group;
  const auto& f=owner.file;
  const auto& origin=proof.origin;
  require(m.scope==g && owner.cut.scope==g && origin.cut.scope==g &&
          !owner.cut.first_loss && !origin.cut.first_loss && m==origin.manifest &&
          origin.cut.attempted==owner.cut.attempted && f.length==f.file_size &&
          f.length==origin.file.length && f.crc32==origin.file.crc32 &&
          proof.receivers.size()==c.partitions.size(),"controller cutoff");
  // The immutable spans already tell us the exact wire length. Reserve
  // once, including the stamp appended by write(), within the same limit.
  const U header[]{format,g.tenant,g.partition,proof.generation,g.revision,proof.trading_day,
          m.domain,m.schema,m.code,m.configuration,m.initial,m.references,m.seed,m.experiment,
          owner.cut.attempted,f.device,f.inode,f.length,f.crc32,origin.file.device,origin.file.inode,
          proof.accounts.size(),proof.positions.size(),proof.orders.size(),proof.receivers.size()};
  using Size=__uint128_t;
  Size count=std::size(header)+Size(14)*proof.accounts.size()+Size(4)*proof.positions.size()
             +Size(18)*proof.orders.size()+Size(8)*proof.receivers.size();
  for (const auto& h:proof.receivers) count+=Size(MemoryRouteWordsV1{}.size())*h.facts().size();
  Words w;
  require(count<limit_words && count<w.max_size(),"control evidence budget");
  w.reserve(static_cast<std::size_t>(count)+1);
  w.insert(w.end(),std::begin(header),std::end(header));
  for (const auto& a:proof.accounts) {
    const auto& t=a.terms;
    const auto& b=a.cash;
    require(t.group==g && t.currency==c.partitions.front().reference.currency,"account currency");
    w.insert(w.end(),{t.account,t.opening_balance,t.margin_per_lot,t.fee_per_lot,
        b.archive_ordinal,b.filled_lots,b.working_lots,b.balance,b.available,b.used_margin,
        b.frozen_margin,b.commission,b.frozen_commission,a.available_lots});
  }
  for (const auto& p:proof.positions) w.insert(w.end(),{p.account,p.venue,p.instrument,U(p.lots)});
  for (const auto& o:proof.orders) {
    const auto& b=o.balance;
    w.insert(w.end(),{o.account,o.venue,o.instrument,o.order,o.reservation,o.intent,b.internal,
        b.external,b.reserved,b.notional_ticks,b.cancel_id,U(b.position),b.sent,b.accepted,
        b.cancelled,b.rejected,b.revoked,b.withdrawn});
  }
  U i=0;
  for (const auto& h:proof.receivers) {
    const auto& r=h.cut;
    require(!r.isolated && r.scope==c.partitions.at(i++).scope,"receiver identity");
    w.insert(w.end(),{r.term,r.last_quote,r.quote_barrier,r.receiver_ns,r.orders,
                      r.facts,U(r.position),r.reserved});
    for (const auto& fact:h.facts()) {
      const auto row=memory_route_words_v1(fact);
      w.insert(w.end(),row.begin(),row.end());
    }
  }
  require(w.size()==count,"control evidence length");
  return w;
}

struct Cursor {
  std::span<const U> words;
  U take() {
    require(!words.empty(),"short control evidence");
    const U value=words.front();
    words=words.subspan(1);
    return value;
  }
  bool flag() {
    const U n=take();
    require(n<=1,"control flag");
    return n!=0;
  }
  void expect(U n) { require(take()==n,"control evidence identity"); }
  Fact fact() {
    constexpr auto width=std::tuple_size_v<MemoryRouteWordsV1>;
    require(words.size()>=width,"short counter history");
    const auto f=memory_route_from_words_v1(words.first<width>());
    require(std::ranges::equal(memory_route_words_v1(f),words.first(width)),"noncanonical fact");
    words=words.subspan(width);
    return f;
  }
};

// Counts are checked against the parsed scenario before any history allocation.
// A revoked receiver is reconstructed from its own facts, never from the replay.
struct Evidence {
  Seal owner{};
  U origin_dev{},origin_ino{};
  std::vector<R::AccountCut> accounts;
  std::vector<R::PositionCut> positions;
  std::vector<R::OrderCut> orders;
  std::vector<std::unique_ptr<End>> venues;
  std::vector<End*> endpoints;
  std::vector<End::History> history;

  Evidence(const Config& c,const Scenario& s,U term,Cursor in) {
    const auto& g=c.group;
    for (U n:{format,g.tenant,g.partition,g.generation,g.revision,s.trading_day(term)}) in.expect(n);
    owner.manifest={g,in.take(),in.take(),in.take(),in.take(),in.take(),in.take(),in.take(),in.flag()};
    owner.cut={g,in.take(),0};
    owner.file={in.take(),in.take(),in.take(),in.take(),0};
    owner.file.file_size=owner.file.length;
    origin_dev=in.take();
    origin_ino=in.take();
    for (U n:{s.accounts,s.accounts*s.contracts,s.count(),s.routes()}) in.expect(n);
    for (const auto& t:balances(c,s)) {
      for (U n:{t.account,t.opening_balance,t.margin_per_lot,t.fee_per_lot}) in.expect(n);
      accounts.push_back({t,{in.take(),in.take(),in.take(),in.take(),in.take(),in.take(),
                             in.take(),in.take(),in.take()},in.take()});
    }
    for (U i=0;i<s.accounts*s.contracts;++i)
      positions.push_back({in.take(),in.take(),in.take(),std::bit_cast<I>(in.take())});
    orders.reserve(s.count());
    for (U i=0;i<s.count();++i)
      orders.push_back({in.take(),in.take(),in.take(),in.take(),in.take(),in.take(),
          {in.take(),in.take(),in.take(),in.take(),in.take(),std::bit_cast<I>(in.take()),
           in.flag(),in.flag(),in.flag(),in.flag(),in.flag(),in.take()}});
    for (const auto& p:c.partitions) {
      in.expect(term);
      const auto quote=in.take(),barrier=in.take(),clock=in.take(),count=in.take(),rows=in.take();
      const auto position=std::bit_cast<I>(in.take());
      const auto reserved=in.take();
      require(count==s.rounds && rows<=8*s.rounds && !reserved,"counter coverage");
      std::vector<Fact> facts;
      facts.reserve(rows);
      for (U i=0;i<rows;++i) facts.push_back(in.fact());
      auto end=End::inspect_archive(p.scope,p.limit,term,barrier,clock,facts);
      require(bool(end),"counter history");
      history.push_back(end->history().value());
      const auto& r=history.back().cut;
      require(r.last_quote==quote && r.orders==count && r.facts==rows &&
              r.position==position && r.reserved==reserved,"counter cutoff");
      endpoints.push_back(end.get());
      venues.push_back(std::move(end));
    }
    require(in.words.empty(),"control evidence tail");
  }
};
}
}
