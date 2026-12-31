#pragma once
#include "control_evidence_v2.hpp"
#include "timing_v2.hpp"
#include <functional>

namespace {
// Offline, quiescent directories only. The input to inspection has no owner,
// gateway, grant, or writer. The summary is deliberately not a restart token.
class RecoveryV2 final {
  using Book=RollingAccountsV1;
  using Words=control_v2::Words;
public:
  struct Report {
    // A missing settlement ACK never changes the verified working exposure.
    U segments{},warm{},cold{},orders{},fills{},confirmed{},lookups{},submits{},
      interleaved{},accounts{},positions{},frozen_lots{},unsettled_lots{},replayed_rows{},
      conflicts{},unknown{};
    bool frozen{};
  };

  static Path control(Path dir) {
    if (dir.filename().empty()) dir=dir.parent_path();
    require(!dir.filename().empty(),"run directory name");
    dir+=".control";
    return dir;
  }

  static void begin(const Path& dir,const Scenario& s) {
    using namespace control_v2;
    require(!runtime::HotPathIoScopeV1::active(),"cold control only");
    const auto root=control(dir);
    require(fs::create_directory(root),"new controller directory required");
    control_v2::write(root/"start",header(dir,root,s));
    sync_directory(root.parent_path().empty() ? Path(".") : root.parent_path());
  }

  // Called after independent receiver reconciliation and before any attempt
  // at settlement. Read the published owner directly, not the local archive.
  // Optional monotonic boundaries on the cold worker, never on the order path.
  struct RetainTimes {
    U checked{},encoded{},published{};
    control_v2::WriteTimes publication{};
  };
  static void retain(const Path& segment,const Scenario& s,const Config& c,
                     const R::Reconciliation& proof,const S::Source& src,
                     std::optional<runtime::ReplaySealV1> seal={},RetainTimes* times=nullptr) {
    using namespace control_v2;
    require(!runtime::HotPathIoScopeV1::active() && !proof.receivers.empty(),"control evidence");
    const auto root=control(segment.parent_path());
    const auto term=proof.receivers.front().cut.term;
    const auto key=std::to_string(term);
    require(segment.filename()==key && proof.trading_day==s.trading_day(term) &&
            directory(root),"control segment");
    const auto owner=root/(key+".owner");
    if (seal) {
      require(seal->manifest==proof.origin.manifest && seal->file.crc32==proof.origin.file.crc32 &&
              seal->file.length==proof.origin.file.length &&
              runtime::verified_file_cut_v1(owner)==seal->file,"changed independent owner cutoff");
    } else seal=src.copy(owner);
    require(seal && seal->cut.attempted==src.progress().published,"independent owner cutoff");
    if (times) times->checked=elapsed_ns();
    auto data=encode(c,proof,*seal,s.budget()/8/sizeof(U));
    if (times) times->encoded=elapsed_ns();
    control_v2::write(root/(key+".proof"),std::move(data),times ? &times->publication : nullptr);
    if (times) times->published=elapsed_ns();
  }

  static void finish(const Path& dir,const Scenario& s,U term,const Book& book) {
    require(!runtime::HotPathIoScopeV1::active(),"cold close only");
    control_v2::write(control(dir)/"closed",control_v2::closing(term,book,s));
  }

  // Borrow each projection only during the callback. Stage the whole readout
  // until inspect returns successfully and preserve the report's frozen state.
  using Observer=std::function<void(U,const R::Projection&,D::Status)>;
  using DifferenceObserver=std::function<void(U,const MemoryBusinessGroupV1::CutDifference&)>;
  static Report inspect(const Path& dir,const Path& root,const Scenario& s,
                        const Observer& observe={},const DifferenceObserver& difference={}) {
    using namespace control_v2;
    require(!runtime::HotPathIoScopeV1::active(),"cold inspection only");
    const auto expected=header(dir,root,s);
    require(control_v2::read(root/"start",4096)==expected,"independent run identity");
    const bool closed=!absent(root/"closed");
    Words final;
    if (closed) final=control_v2::read(root/"closed",s.budget());
    U terms=0,owners=0;
    for (const auto& entry:fs::directory_iterator(root)) {
      const auto name=entry.path().filename();
      if (name=="start" || name=="closed") continue;
      if (name.extension()==".proof") ++terms;
      else if (name.extension()==".owner") ++owners;
      else require(false,"unexpected control evidence");
    }
    require(terms && owners==terms && (!s.segments || terms<=s.segments) &&
            (!closed || (final.size()>=3 && final[0]==format && final[1]==terms)),"control extent");
    Report out{};
    out.frozen=!closed;
    check_tiers(dir,out,terms,closed);
    auto c=layout(s);
    std::vector<Book::Mark> marks;
    for (U k=0;k<s.contracts;++k) marks.push_back({c.partitions.at(k).reference.instrument,99});
    Book book(s.accounts*s.contracts);
    R::BudgetPool pool(s.memory());
    std::vector<Batch> batch;
    U next=1;
    for (U term=1;term<=terms;++term) {
      const auto name=std::to_string(term);
      const auto path=term<=out.cold ? dir/"cold"/name :
                      term<=out.cold+out.warm ? dir/"warm"/name : dir/name;
      require(directory(path),"recovery segment");
      batch.push_back(load(path,root,c,s,term,closed,pool,out,difference));
      ++out.segments;
      if (!s.overlap || batch.size()==2 || term==terms) {
        apply(book,batch,marks,next,out,s,term);
        if (observe) {
          U segment=term-batch.size();
          for (const auto& item:batch)
            observe(++segment,*item.delivery->projection(),item.delivery->status());
        }
        batch.clear();
      }
      if (term<terms) c=S::successor(c,s.trading_day(term+1)).value();
    }
    out.accounts=book.accounts().size();
    out.positions=out.accounts*s.contracts;
    require(!out.submits && out.lookups==terms && control_v2::read(root/"start",4096)==expected &&
            (!closed || (final==closing(terms,book,s) &&
                        control_v2::read(root/"closed",s.budget())==final)),"control closing cut");
    return out;
  }

private:
  // There is no delegation to Sink::submit, even on a missing ACK.
  struct Lookup final:D::Consumer {
    Report& out;
    const Path& path;
    Sink sink;
    Lookup(Report& r,const Path& dir,U limit):out(r),path(dir),sink(dir,limit) {}
    D::Attempt submit(const D::Receipt&,const D::Receipt*) override {
      ++out.submits;
      return D::Attempt::Rejected;
    }
    std::optional<D::Receipt> lookup(const D::Key& key) override {
      ++out.lookups;
      if (!control_v2::regular(path/"committed")) return {};
      return sink.lookup(key);
    }
  };
  struct Batch {
    std::unique_ptr<D> delivery;
    Words sequence;
  };

  static void check_tiers(const Path& dir,Report& out,U terms,bool closed) {
    using namespace control_v2;
    const auto count=[](const Path& path) {
      require(directory(path),"tier directory");
      return U(std::distance(fs::directory_iterator(path),fs::directory_iterator{}));
    };
    out.cold=count(dir/"cold");
    out.warm=count(dir/"warm");
    U hot=0;
    for (const auto& entry:fs::directory_iterator(dir)) {
      const auto name=entry.path().filename().string();
      if (!name.empty() && name.find_first_not_of("0123456789")==std::string::npos) ++hot;
    }
    require(out.cold+out.warm+hot==terms && out.warm<=2 &&
            (!closed || (!hot && out.warm==std::min<U>(2,terms))),"incomplete or duplicate tier");
  }

  static void same(const Path& a,const Path& b) {
    using namespace control_v2;
    require(regular(a) && regular(b) && fs::hard_link_count(a)==1 && fs::hard_link_count(b)==1 &&
            !fs::equivalent(a,b) && fs::file_size(a)==fs::file_size(b),"independent archive extent");
    std::ifstream x(a,std::ios::binary),y(b,std::ios::binary);
    std::array<char,32768> left,right;
    for (U n=fs::file_size(a);n;) {
      const auto block=std::min<U>(left.size(),n);
      require(x.read(left.data(),block) && y.read(right.data(),block) &&
              std::equal(left.begin(),left.begin()+block,right.begin()),"archive bytes");
      n-=block;
    }
  }

  static Batch load(const Path& dir,const Path& root,const Config& c,const Scenario& s,U term,
                    bool closed,const R::BudgetPool& pool,Report& out,
                    const DifferenceObserver& difference) {
    using namespace control_v2;
    const auto key=std::to_string(term);
    const auto owner=root/(key+".owner");
    Evidence e(c,s,term,{control_v2::read(root/(key+".proof"),s.budget()/8)});
    require(runtime::verified_file_cut_v1(owner)==e.owner.file,"controller owner file");
    const auto local=dir/"local";
    same(owner,local);
    const auto origin=dir/"origin";
    auto independent=e.owner.file;
    independent.device=e.origin_dev;
    independent.inode=e.origin_ino;
    require(runtime::verified_file_cut_v1(origin)==independent,"retained origin");
    const bool primary=!absent(dir/"primary"),standby=!absent(dir/"standby");
    if (closed || primary || standby) {
      require(primary!=standby,"missing or ambiguous retained archive");
      same(local,dir/(primary ? "primary" : "standby"));
    }
    auto seal=e.owner;
    seal.file=runtime::verified_file_cut_v1(local).value();
    auto replay=R::open(c,local,seal,&pool);
    require(bool(replay),"reopen owner history");
    replay->advance(UINT64_MAX);
    auto sequence=replay->execution_sequence();
    R::Reconciliation proof{e.owner,c.group.generation,s.trading_day(term),
                             e.accounts,e.positions,e.orders,e.history};
    const auto limit=s.budget()/8;
    auto item=D::prepare_lookup(*replay,18,local,proof,e.endpoints,pool,limit);
    // Leave the normal projection and activation path unchanged. On a
    // rejection, narrow it to a verified economic discrepancy if possible.
    if (!item && difference) {
      const auto comparison=replay->reconcile(proof);
      if (comparison.first) difference(term,comparison.first);
    }
    require(sequence && item && item->status()==D::Status::Unknown && item->projection() &&
            item->projection()->cut->lines.size()==sequence->size(),"restart reconciliation");
    Lookup lookup(out,dir,limit+6*sizeof(U));
    const auto status=item->resolve(lookup);
    const auto& cut=*item->projection()->cut;
    if (status==D::Status::Confirmed) {
      require(Storage::verify_receipt(dir,lookup.sink.stamp),"intent or receipt conflict");
      ++out.confirmed;
    } else {
      same(local,origin);
      require(status==D::Status::Conflict || status==D::Status::Unknown,"unexpected lookup result");
      if (difference) difference(term,{cut.origin.cut,cut.trading_day,0,0,0,0,0,
          status==D::Status::Conflict ? "settlement.conflict" : "settlement.unknown"});
      ++(status==D::Status::Conflict ? out.conflicts : out.unknown);
      out.frozen=true;
      for (const auto& a:cut.accounts) out.unsettled_lots+=a.cash.filled_lots;
    }
    for (const auto& a:cut.accounts) out.frozen_lots+=a.cash.working_lots;
    out.orders+=cut.orders.size();
    out.fills+=cut.lines.size();
    out.replayed_rows+=e.owner.cut.attempted;
    return {std::move(item),std::move(*sequence)};
  }

  // A batch has at most two overlapping cuts. Account for every original
  // line, including corrections, once in the continuous owner's exact order.
  static void apply(Book& book,const std::vector<Batch>& batch,std::span<const Book::Mark> marks,
                    U& next,Report& out,const Scenario& s,U term) {
    std::vector<const R::Projection*> cuts;
    std::vector<std::pair<U,U>> order;
    for (U i=0;i<batch.size();++i) {
      cuts.push_back(batch[i].delivery->projection());
      for (U j=0;j<batch[i].sequence.size();++j) order.emplace_back(i,j);
    }
    const auto id=[&](auto p){return batch[p.first].sequence[p.second];};
    std::ranges::sort(order,{},id);
    U last=0;
    for (auto p:order) {
      require(id(p)==next++,"execution gap or duplicate");
      if (p.first<last) ++out.interleaved;
      last=p.first;
    }
    // A private diagnostic book only, including when lookup was unresolved.
    require(book.apply_ordered(cuts,marks,order),"restart carry");
    const U per=s.strategies*s.rounds*(s.mixed ? 2 : 1);
    require(term<=(capital/102)/per/s.contracts,"cumulative funding");
    const U lots=term*per,all=lots*s.contracts;
    const auto balance=control_v2::I(capital-2*all);
    const Book::Account expected{control_v2::I(capital),0,0,control_v2::I(2*all),
        control_v2::I(100*all),0,0,balance,balance,control_v2::I(capital-102*all),all,0};
    for (U a=0;a<s.accounts;++a) {
      require(book.accounts().at(10+a)==expected,"cumulative cash, margin or fees");
      for (U k=0;k<s.contracts;++k)
        require(book.position(10+a,7,99+k)==control_v2::I(lots),"cumulative holdings");
    }
  }
};
}
