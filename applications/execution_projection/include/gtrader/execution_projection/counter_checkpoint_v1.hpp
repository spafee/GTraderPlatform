#pragma once
#include <gtrader/execution_projection/counter_journal_v1.hpp>
#include <gtrader/execution_projection/counter_replay_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::execution_projection::counter {

// Cold, read-only recovery. A receipt must be retained outside the checkpoint
// file. Neither the receipt nor the returned audit state carries a send grant.
class CounterCheckpointV1 final {
  friend class CounterSnapshotV1;
  using Path=std::filesystem::path;
  using Domain=CounterReplayV1;
  using Risk=CounterPositionRiskV1;
  using Seal=runtime::ReplaySealV1;
  using File=runtime::VerifiedFileCutV1;
  using Bytes=std::vector<std::uint8_t>;
public:
  // Bound the logical live state separately from the historical input.
  // Includes pending receipt rows. This is not an allocator byte limit.
  struct Budget { U records,checkpoint_bytes,index_entries=checkpoint_bytes/8; };
  // Cold recovery progress is observational only. A cancelled recovery
  // discards its private state. Resume uses the last independent receipt.
  struct Progress {
    std::atomic<U> applied{},total{};
    std::atomic<bool> cancel{};
  };
  struct Receipt {
    U ordinal{};
    File checkpoint{};
  };
  struct Result {
    Domain::State state;
    U transitions{},peak_entries{},peak_orders{};
    runtime::ReplayDifferenceV1 difference{};
    bool complete{};
  };
private:
  struct Descriptor {
    int fd;
    ~Descriptor() { if (fd>=0) ::close(fd); }
    bool matches(const File& f) const {
      struct stat st{};
      return fd>=0 && !::fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size>=0 &&
          U(st.st_dev)==f.device && U(st.st_ino)==f.inode && U(st.st_size)==f.file_size;
    }
  };
  // Explicit, canonical big endian values. Do not persist object layouts,
  // handles, enum widths, padding or addresses. Every collection is bounded
  // by bytes remaining, and must have unique keys.
  // Internal images are bound to a growing prefix. They must never be
  // mistaken for GCC1, even when the prefix happens to end at the final row.
  struct ImageSource {
    runtime::ReplayManifestV1 manifest;
    U end;
    File file;
    bool staged;
    ImageSource(const Seal& seal):manifest(seal.manifest),end(seal.cut.attempted),
        file(seal.file),staged(false) {}
    ImageSource(runtime::ReplayManifestV1 m,U n,File prefix)
        :manifest(m),end(n),file(prefix),staged(true) {}
  };
  struct Invalid {};
  template<bool Read> struct Archive {
    Bytes& bytes;
    U budget,remaining_entries,pos{};
    void require(bool ok) const { if (!ok) throw Invalid{}; }
    U word(U value) {
      require(pos<=budget && budget-pos>=8);
      if constexpr (Read) {
        value=0;
        for (unsigned i=0;i<8;++i) value=(value<<8)|bytes[pos++];
      } else {
        for (unsigned i=0;i<8;++i) bytes.push_back(std::uint8_t(value>>(56-i*8)));
        pos+=8;
      }
      return value;
    }
    void pin(U expected) { require(word(expected)==expected); }
    template<class... T> void fields(T&... v) { (one(v),...); }
    template<class Value> void one(Value& x) {
      using T=std::remove_cv_t<Value>;
      if constexpr (std::is_same_v<T,__int128_t>) {
        if constexpr (Read) {
          const auto hi=__uint128_t(word(0))<<64;
          x=std::bit_cast<__int128_t>(hi|word(0));
        } else {
          word(U(__uint128_t(x)>>64));
          word(U(x));
        }
      } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
        if constexpr (Read) {
          const U n=word(0);
          x=static_cast<T>(n);
          require(U(x)==n);
        } else word(U(x));
      } else if constexpr (std::is_same_v<T,Id> || std::is_same_v<T,std::string>) {
        if constexpr (Read) {
          const auto n=word(0);
          require(n<=80 && n<=budget-pos);
          Text text(reinterpret_cast<const char*>(bytes.data()+pos),n);
          require(text.find('\0')==Text::npos);
          x=T(text);
          pos+=n;
        } else {
          Text text;
          if constexpr (std::is_same_v<T,Id>) text=x.view();
          else text=x;
          require(text.size()<=80 && text.find('\0')==Text::npos);
          word(text.size());
          require(text.size()<=budget-pos);
          bytes.insert(bytes.end(),text.begin(),text.end());
          pos+=text.size();
        }
      } else if constexpr (requires {typename T::key_type;}) {
        if constexpr (Read) {
          auto n=word(0);
          require(n<=(budget-pos)/8 && n<=remaining_entries);
          remaining_entries-=n;
          while (n--) {
            typename T::key_type k{};
            one(k);
            if (!x.empty()) require(x.key_comp()(key(*x.rbegin()),k));
            if constexpr (requires {typename T::mapped_type;}) {
              typename T::mapped_type v{};
              one(v);
              x.emplace_hint(x.end(),std::move(k),std::move(v));
            } else x.emplace_hint(x.end(),std::move(k));
          }
        } else {
          require(x.size()<=remaining_entries);
          remaining_entries-=x.size();
          word(x.size());
          for (const auto& e:x) one(e);
        }
      } else if constexpr (requires {std::tuple_size<T>::value;}) {
        std::apply([this](auto&... items){this->fields(items...);},x);
      } else if constexpr (std::is_same_v<T,Scope>) {
        fields(x.tenant_id,x.account_id,x.venue_id,x.instrument_id,x.venue_session_id,x.producer_id,
               x.partition_key,x.epoch,x.trading_day,x.book_id,x.feed_id,x.feed_partition,x.feed_epoch);
      } else if constexpr (std::is_same_v<T,Risk::Initial>) {
        fields(x.long_today,x.long_yesterday,x.short_today,x.short_yesterday,x.close_rule);
        require(U(x.close_rule)<=U(Risk::CloseRule::NetYesterdayFirst));
      } else if constexpr (std::is_same_v<T,Risk::Buckets>) {
        fields(x.today,x.yesterday,x.frozen_today,x.frozen_yesterday,x.pending_open);
      } else if constexpr (std::is_same_v<T,Risk::Finality>) {
        fields(x.last_event,x.filled,x.cut,x.absent,x.late_window_closed);
      } else if constexpr (std::is_same_v<T,CounterViewV1>) {
        fields(x.held,x.filled,x.commission,x.used_margin,x.frozen_margin,x.frozen_fees,
               x.available,x.position,x.longs,x.shorts);
      } else if constexpr (std::is_same_v<T,Domain::Wallet>) {
        fields(x.opening,x.margin,x.fee,x.admitted,x.filled,x.base);
      } else if constexpr (std::is_same_v<T,Domain::Totals>) {
        fields(x.quantity,x.notional,x.filled);
      } else if constexpr (std::is_same_v<T,Domain::Contract>) {
        fields(x.initial,x.longs,x.shorts,x.buys,x.sells);
        // Gross contracts retain their existing byte layout.
        if (x.initial.close_rule==Risk::CloseRule::NetYesterdayFirst)
          fields(x.day_buys,x.day_sells,x.pending_buys,x.pending_sells);
      } else if constexpr (std::is_same_v<T,Domain::Stream>) {
        fields(x.scope,x.vendor,x.producer,x.epoch,x.reports,x.last_event,x.changes,x.connection,x.disconnected);
      } else if constexpr (std::is_same_v<T,Domain::OrderNotices>) {
        fields(x.system,x.server,x.front,x.session,x.highest,x.cancelled_at,x.seen,x.accepted,x.rejected,x.cancelled);
      } else if constexpr (std::is_same_v<T,Domain::TradeNotices>) {
        fields(x.reference,x.system,x.server,x.side,x.offset,x.lots,x.cumulative,x.ticks,x.deliveries,x.booked);
      } else if constexpr (std::is_same_v<T,Domain::Order>) {
        fields(x.route,x.day,x.lots,x.today,x.filled,x.protected_end,x.notional_ticks,x.last_event,
               x.last_sequence,x.cancel,x.highest,x.cancelled_at,x.live_reference,x.pending_reference,
               x.native_system,x.live_lots,x.amend_revision,x.pending_amend,x.pending_lots,x.live_limit,
               x.pending_limit,x.uncertain,x.amend_allowed,x.amend_seen,x.raw,x.side,x.offset,x.limit,
               x.reference,x.system,x.server,x.prior_first,x.rejected,x.cancelled,x.was_full,x.proof,x.withdrawn,x.terminal);
      } else if constexpr (std::is_same_v<T,Domain::Fill>) {
        fields(x.order,x.execution,x.original,x.effective,x.revision,x.price,x.effective_price,x.limit);
      } else static_assert(sizeof(T)==0,"missing checkpoint field codec");
    }
    template<class T> static const auto& key(const T& x) {
      if constexpr (requires {x.first;}) return x.first;
      else return x;
    }
    template<class State> void image(const ImageSource& source,U ordinal,State& s,File& suffix) {
      const auto& m=source.manifest;
      const auto& f=source.file;
      pin(source.staged ? 0x47435031 : 0x47434331); // private GCP1 or finalized GCC1
      pin(1);
      for (U v:std::array<U,19>{m.scope.tenant,m.scope.partition,m.scope.generation,m.scope.revision,
          m.domain,m.schema,m.code,m.configuration,m.initial,m.references,m.seed,m.experiment,
          source.end,f.device,f.inode,f.file_size,f.length,f.crc32,ordinal}) pin(v);
      fields(suffix.device,suffix.inode,suffix.file_size,suffix.length,suffix.crc32);
      require(s.pending.empty());
      fields(s.day,s.segment,s.view,s.accounts,s.contracts,s.settled,s.routes,s.orders,s.fills,s.commands,
             s.events,s.actions,s.execution_routes,s.change_events,s.corrections,s.references,
             s.trades,s.reports,s.unresolved,s.unresolved_accounts,s.sources,s.native,
             s.retired_through,s.consumer);
      // Unfinalized includes full executions until Final or retirement.
      // Derive the count on load. Only active conversions need extra bytes.
      if constexpr (Read) {
        for (const auto& [k,o]:s.orders) {
          if (o.withdrawn || o.proof.late_window_closed) continue;
          const auto& route=s.routes.at({k[0],o.route});
          ++s.contracts.at(Domain::instrument(route.scope)).unfinalized;
        }
        while (pos<bytes.size()) {
          pin(0x54415031); // TAP1
          Domain::Key k{};
          fields(k);
          const auto& o=s.orders.at(k);
          const auto& route=s.routes.at({k[0],o.route});
          auto& c=s.contracts.at(Domain::instrument(route.scope));
          require(k[1] && route.vendor==Vendor::Tap && !o.withdrawn &&
                  !o.proof.late_window_closed && !c.conversion[1]);
          c.conversion=k;
        }
      } else {
        for (const auto& [instrument,c]:s.contracts) {
          if (!c.conversion[1]) continue;
          pin(0x54415031);
          fields(c.conversion);
        }
      }
    }
  };
  // Produce an optional compact recovery artifact from the original bytes.
  // The caller keeps the old audit archive. A new process needs only the
  // original seal, the checkpoint receipt, the image and this verified tail.
  static bool extract(const Path& log,const Seal& seal,U ordinal,const Path& tail,File& out) {
    const auto& f=seal.file;
    if (ordinal>=seal.cut.attempted || f.length%seal.cut.attempted ||
        tail.native().find('\0')!=std::string::npos || runtime::verified_file_cut_v1(log)!=f) return false;
    const U skip=(f.length/seal.cut.attempted)*ordinal;
    Descriptor from{::open(log.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY)};
    if (!from.matches(f)) return false;
    Descriptor to{::open(tail.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600)};
    if (to.fd<0) return false;
    runtime::JournalCrc32V1 source,copy;
    std::array<std::uint8_t,65536> buffer;
    for (U at=0;at<f.length;) {
      const auto bytes=std::span{buffer}.first(std::min<U>(buffer.size(),f.length-at));
      if (!runtime::journal_read_exact_v1(from.fd,at,bytes.data(),bytes.size())) return false;
      source.update(bytes);
      if (at+bytes.size()>skip) {
        const auto payload=bytes.subspan(at<skip ? skip-at : 0);
        if (!runtime::journal_write_exact_v1(to.fd,payload.data(),payload.size())) return false;
        copy.update(payload);
      }
      at+=bytes.size();
    }
    if (source.value()!=f.crc32 || !from.matches(f) || runtime::verified_file_cut_v1(log)!=f ||
        ::fsync(to.fd)) return false;
    const auto file=runtime::verified_file_cut_v1(tail);
    if (!file || !to.matches(*file) || file->length!=f.length-skip ||
        file->crc32!=copy.value() || ::close(std::exchange(to.fd,-1))) return false;
    out=*file;
    return true;
  }
  static bool save(const Path& path,const ImageSource& source,U n,const Domain::State& state,
                   Budget budget,Receipt& receipt,File suffix) {
    if (path.empty() || path.native().find('\0')!=std::string::npos) return false;
    Bytes bytes;
    Archive<false>{bytes,budget.checkpoint_bytes,budget.index_entries}.image(source,n,state,suffix);
    Descriptor file{::open(path.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600)};
    if (file.fd<0 || runtime::journal_commit_bytes_v1(file.fd,bytes)!=
        runtime::JournalCommitStatusV1::Durable) return false;
    const auto f=runtime::verified_file_cut_v1(path);
    if (!f || !file.matches(*f) || f->length!=bytes.size() ||
        f->crc32!=runtime::journal_crc32_v1(bytes) || ::close(std::exchange(file.fd,-1))) return false;
    receipt={n,*f};
    return true;
  }
  static bool load(const Path& path,const Receipt& receipt,const ImageSource& source,
                   Budget budget,Domain::State& state,File& suffix) {
    const auto& file=receipt.checkpoint;
    if (!receipt.ordinal || receipt.ordinal>source.end || !file.length ||
        file.length!=file.file_size || file.length>budget.checkpoint_bytes ||
        runtime::verified_file_cut_v1(path)!=file) return false;
    Descriptor input{::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY)};
    if (!input.matches(file)) return false;
    Bytes bytes(file.length);
    if (!runtime::journal_read_exact_v1(input.fd,0,bytes.data(),bytes.size()) ||
        runtime::journal_crc32_v1(bytes)!=file.crc32 || !input.matches(file) ||
        runtime::verified_file_cut_v1(path)!=file) return false;
    Archive<true>{bytes,file.length,budget.index_entries}.image(source,receipt.ordinal,state,suffix);
    return true;
  }
  static Result replay(const Path& log,runtime::ReplayManifestV1 requested,const Seal& seal,
                       Budget budget,U after,U until,Domain::State initial,U preceding=0,Progress* progress=nullptr) {
    return apply(requested,budget,after,until,std::move(initial),progress,
        [&](auto stage,auto& diagnostic) {
          return runtime::scan_ordinal_archive_v1<CounterEventV1,CounterViewV1>(
              log,requested,seal,CounterCodecV1{},budget.records,stage,diagnostic,preceding);
        });
  }
  template<class Scan>
  static Result apply(runtime::ReplayManifestV1 requested,Budget budget,U after,U until,
                      Domain::State initial,Progress* progress,Scan scan) {
    Result result;
    if (progress) {
      progress->total=until-after;
      progress->applied=0;
    }
    Domain domain(requested,std::move(initial));
    const auto within_budget=[&] {
      const auto& s=domain.state();
      U remaining=budget.index_entries;
      for (const auto count:{s.pending.size(),s.accounts.size(),s.contracts.size(),s.settled.size(),
           s.routes.size(),s.orders.size(),s.fills.size(),s.commands.size(),s.events.size(),
           s.actions.size(),s.execution_routes.size(),s.change_events.size(),s.corrections.size(),
           s.references.size(),s.trades.size(),s.reports.size(),s.unresolved_accounts.size(),
           s.sources.size(),s.native.size()}) {
        if (count>remaining) return false;
        remaining-=count;
      }
      result.peak_entries=std::max(result.peak_entries,budget.index_entries-remaining);
      result.peak_orders=std::max<U>(result.peak_orders,s.orders.size());
      return true;
    };
    if (!within_budget()) return result;
    runtime::ArchiveDiagnosticV1 diagnostic{};
    runtime::ReplayDifferenceV1 first{};
    U now=0;
    runtime::BusinessClockV1 clock{&now,[](const void* p) noexcept {return *static_cast<const U*>(p);}};
    const bool ok=scan([&](const auto& row) {
      const auto& e=row.event;
      if (e.producer_id!=requested.scope.generation || e.correlation_id!=row.input.order ||
          e.causation_id!=U(row.input.action) || row.source_ns!=row.owner_ns) return false;
      if (row.ordinal<=after || row.ordinal>until) return true;
      if (progress && progress->cancel.load(std::memory_order_relaxed)) {
        first={row.ordinal,"cancelled"};
        return false;
      }
      now=row.owner_ns;
      if (!domain.apply(e,row.input,clock)) return false;
      if (!within_budget()) { first={row.ordinal,"index_budget"};return false; }
      const auto field=domain.compare(row.expected);
      if (!field.empty()) { first={row.ordinal,field};return false; }
      ++result.transitions;
      if (progress) progress->applied.store(result.transitions,std::memory_order_relaxed);
      return true;
    },diagnostic);
    if (!ok || result.transitions!=until-after || !domain.state().pending.empty()) {
      result.difference=first ? first : diagnostic.first;
      if (!result.difference) result.difference={until,"incomplete_cut"};
      return result;
    }
    result.complete=true;
    result.state=std::move(domain.state_);
    return result;
  }
public:
  // Materialize only from a sealed, independently pinned source. Interior
  // settlement batches never produce a checkpoint. Non-final orders retain
  // their exact reservation and all native duplicate/correction keys.
  static std::optional<Receipt> create(const Path& log,runtime::ReplayManifestV1 requested,
      const Seal& seal,U ordinal,const Path& path,Budget budget,const Path& tail={}) noexcept try {
    if (runtime::HotPathIoScopeV1::active() || requested.experiment ||
        !ordinal || ordinal>seal.cut.attempted || !budget.checkpoint_bytes) return {};
    auto result=replay(log,requested,seal,budget,0,ordinal,{});
    Receipt receipt;
    File suffix{};
    if (!result.complete || (!tail.empty() && !extract(log,seal,ordinal,tail,suffix)) ||
        !save(path,seal,ordinal,result.state,budget,receipt,suffix)) return {};
    return receipt;
  } catch (...) { return {}; }

  // Revalidate file identity and physical coverage throughout. Only the
  // suffix executes domain transitions. Never publish partial state.
  static Result recover(const Path& log,runtime::ReplayManifestV1 requested,const Seal& seal,
      Budget budget,const Path& path={},const Receipt* receipt=nullptr,Progress* progress=nullptr) noexcept try {
    if (runtime::HotPathIoScopeV1::active() || requested.experiment ||
        requested!=seal.manifest || !requested.valid() || seal.cut.attempted>budget.records ||
        bool(receipt)==path.empty()) return {};
    Domain::State state;
    File suffix{};
    if (receipt && !load(path,*receipt,seal,budget,state,suffix)) return {};
    auto archive=seal;
    const U after=receipt ? receipt->ordinal : 0;
    if (suffix.length) archive.file=suffix;
    return replay(log,requested,archive,budget,after,seal.cut.attempted,
                  std::move(state),suffix.length ? after : 0,progress);
  } catch (...) { return {}; }
};
}
