#include <gtrader/market_reference/durable_market_reference_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <string>
#include <type_traits>
#include <sys/file.h>
#include <unistd.h>

int main() {
  using namespace gtrader;
  namespace fs=std::filesystem;
  const auto dir=fs::temp_directory_path()/
      ("gtrader-market-reference-v1-test-"+std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const auto path=dir/"references.grf1";
  const contracts::MarketReferenceV1 first{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {3,4,5,1},{6,7,1,1,2,{1,2},{1,0},{100,0}}};
  static_assert(!std::is_constructible_v<
      market_reference::TrustedMarketReferenceCutV1,
      market_reference::MarketReferenceCutV1>);
  market_reference::TrustedMarketReferenceCutV1 first_cut;
  market_reference::TrustedMarketReferenceCutV1 second_cut;
  {
    market_reference::DurableMarketReferenceV1 writer(path);
    assert(writer.healthy());
    assert(writer.publish(1,first)==
           market_reference::ReferencePublishStatusV1::Published);
    const auto cut=writer.current();
    assert(cut && cut->evidence().publication_sequence==1 &&
           cut->evidence().reference.instrument.instrument_id==7);
    first_cut=*cut;
    auto second=first;
    second.instrument.revision=2;
    auto hidden_change=first;
    hidden_change.currency.revision=2;
    hidden_change.instrument.price_tick.coefficient=2;
    assert(writer.publish(2,hidden_change)==
           market_reference::ReferencePublishStatusV1::Invalid);
    assert(writer.publish(2,second)==
           market_reference::ReferencePublishStatusV1::Published);
    second_cut=*writer.current();
    assert(!market_reference::DurableMarketReferenceV1::verify_current(
        first_cut));
    assert(market_reference::DurableMarketReferenceV1::verify_historical(
        first_cut));
  }
  const auto head=market_reference::DurableMarketReferenceV1::recover_current(
      path);
  assert(head && head->publication_sequence==2 &&
         head->reference.instrument.revision==2);
  const auto historical=
      market_reference::DurableMarketReferenceV1::recover_historical(path,1);
  assert(historical && historical->publication_sequence==1 &&
         historical->reference.instrument.revision==1 &&
         historical->prefix_crc==first_cut.evidence().prefix_crc);
  assert(!market_reference::DurableMarketReferenceV1::recover_historical(path,0));
  assert(!market_reference::DurableMarketReferenceV1::recover_historical(path,3));
  assert(!market_reference::DurableMarketReferenceV1::recover_current(
      path,first_cut));
  assert(market_reference::DurableMarketReferenceV1::verify_historical(
      first_cut));
  assert(!market_reference::DurableMarketReferenceV1(path).healthy());
  const int held=::open(path.c_str(),O_RDONLY|O_CLOEXEC);
  assert(held>=0 && ::flock(held,LOCK_EX|LOCK_NB)==0);
  assert(!market_reference::DurableMarketReferenceV1::recover_trusted(path));
  ::close(held);
  const auto cold_recovered=
      market_reference::DurableMarketReferenceV1::recover_trusted(path);
  assert(cold_recovered &&
         cold_recovered->evidence().publication_sequence==2);
  const auto trusted_head=
      market_reference::DurableMarketReferenceV1::recover_current(
          path,second_cut);
  assert(trusted_head);
  market_reference::TrustedMarketReferenceCutV1 third_cut;
  {
    market_reference::DurableMarketReferenceV1 reopened(path,{},{},
        cold_recovered);
    assert(reopened.healthy());
    auto third=head->reference;
    third.instrument.revision=3;
    assert(reopened.publish(4,third)==
           market_reference::ReferencePublishStatusV1::Gap);
    auto regressed=third;
    regressed.calendar.revision=0;
    assert(reopened.publish(3,regressed)==
           market_reference::ReferencePublishStatusV1::Invalid);
    auto wrong_scope=third;
    wrong_scope.instrument.instrument_id=8;
    assert(reopened.publish(3,wrong_scope)==
           market_reference::ReferencePublishStatusV1::Invalid);
    assert(reopened.publish(3,third)==
           market_reference::ReferencePublishStatusV1::Published);
    auto positive_regression=third;
    positive_regression.instrument.revision=2;
    positive_regression.book.revision=2;
    assert(reopened.publish(4,positive_regression)==
           market_reference::ReferencePublishStatusV1::Invalid);
    assert(reopened.publish(3,third)==
           market_reference::ReferencePublishStatusV1::Replay);
    third.instrument.revision=4;
    assert(reopened.publish(3,third)==
           market_reference::ReferencePublishStatusV1::Conflict);
    assert(reopened.current()->evidence().publication_sequence==3);
    third_cut=*reopened.current();
  }
  assert(market_reference::DurableMarketReferenceV1::recover_current(
      path)->publication_sequence==3);
  auto invalid_cut=first_cut.evidence();
  invalid_cut.reference.currency.code=std::string(13,'A');
  assert(!market_reference::DurableMarketReferenceV1::verify_historical(
      invalid_cut));
  const auto latest=third_cut;
  const auto torn_later=dir/"torn-later.grf1";
  {
    market_reference::DurableMarketReferenceV1 torn_later_writer(torn_later);
    assert(torn_later_writer.publish(1,first)==
           market_reference::ReferencePublishStatusV1::Published);
  }
  { std::ofstream file(torn_later,std::ios::app|std::ios::binary); file.put('G'); }
  assert(!market_reference::DurableMarketReferenceV1::recover_current(
      torn_later));
  assert(!market_reference::DurableMarketReferenceV1::recover_historical(
      torn_later,1));
  const auto replacement=dir/"replacement.grf1";
  fs::copy_file(path,replacement);
  fs::rename(replacement,path);
  assert(!market_reference::DurableMarketReferenceV1::recover_current(
      path,latest));
  assert(!market_reference::DurableMarketReferenceV1::recover_trusted(path));
  assert(!market_reference::DurableMarketReferenceV1::recover_current(path));
  assert(!market_reference::DurableMarketReferenceV1::recover_historical(path,1));
  {
    std::fstream file(path,std::ios::in|std::ios::out|std::ios::binary);
    file.seekp(24);
    file.put('X');
  }
  assert(!market_reference::DurableMarketReferenceV1::recover_current(path));
  const auto torn=dir/"torn.grf1";
  { std::ofstream file(torn,std::ios::binary); file.put('G'); }
  assert(!market_reference::DurableMarketReferenceV1::recover_current(torn));
  market_reference::DurableMarketReferenceV1 torn_writer(torn);
  assert(!torn_writer.healthy());
  const auto failed=dir/"failed.grf1";
  market_reference::DurableMarketReferenceV1 unsynced(failed,
      [](int){ return -1; });
  assert(unsynced.healthy());
  assert(unsynced.publish(1,first)==
         market_reference::ReferencePublishStatusV1::IoError);
  assert(!unsynced.healthy() && !unsynced.current());
  const auto untrusted=market_reference::DurableMarketReferenceV1::recover_current(
      failed);
  assert(untrusted);
  const auto adopted_first=
      market_reference::DurableMarketReferenceV1::recover_trusted(failed);
  assert(adopted_first &&
         market_reference::DurableMarketReferenceV1::verify_current(
             *adopted_first));
  const auto uncertain_path=dir/"uncertain.grf1";
  market_reference::TrustedMarketReferenceCutV1 trusted_prior;
  int sync_calls{};
  {
    market_reference::DurableMarketReferenceV1 uncertain_writer(
        uncertain_path,[&](int fd) {
          if (++sync_calls==2) return -1;
          return ::fsync(fd);
        });
    assert(uncertain_writer.publish(1,first)==
           market_reference::ReferencePublishStatusV1::Published);
    trusted_prior=*uncertain_writer.current();
    auto next=first;
    next.book.revision=2;
    assert(uncertain_writer.publish(2,next)==
           market_reference::ReferencePublishStatusV1::IoError);
    assert(market_reference::DurableMarketReferenceV1::reconcile_uncertain(
        uncertain_path,trusted_prior));
  }
  assert(!market_reference::DurableMarketReferenceV1::recover_current(
      uncertain_path,trusted_prior));
  const auto inspected_uncertain=
      market_reference::DurableMarketReferenceV1::recover_current(
          uncertain_path);
  assert(inspected_uncertain);
  const auto reconciled=
      market_reference::DurableMarketReferenceV1::reconcile_uncertain(
          uncertain_path,trusted_prior);
  assert(reconciled && reconciled->evidence().publication_sequence==2 &&
         market_reference::DurableMarketReferenceV1::verify_current(
             *reconciled));
  market_reference::DurableMarketReferenceV1 resumed(
      uncertain_path,{},{},reconciled);
  assert(resumed.healthy());
  const auto short_path=dir/"short.grf1";
  int write_count{};
  market_reference::DurableMarketReferenceV1 short_writer(short_path,{},
      [&](int fd,const void* data,std::size_t size)->ssize_t {
        if (write_count++==0) return ::write(fd,data,1);
        errno=EIO;
        (void)size;
        return -1;
      });
  assert(short_writer.healthy());
  assert(short_writer.publish(1,first)==
         market_reference::ReferencePublishStatusV1::IoError);
  assert(!short_writer.healthy() && !short_writer.current());
  assert(!market_reference::DurableMarketReferenceV1::recover_current(
      short_path));
  const auto mutated=dir/"mutated.grf1";
  market_reference::DurableMarketReferenceV1 mutation_writer(mutated);
  assert(mutation_writer.publish(1,first)==
         market_reference::ReferencePublishStatusV1::Published);
  {
    std::fstream file(mutated,std::ios::in|std::ios::out|std::ios::binary);
    file.seekp(24);
    file.put('X');
  }
  assert(mutation_writer.publish(1,first)==
         market_reference::ReferencePublishStatusV1::Unavailable);
  const auto symlink=dir/"link.grf1";
  fs::create_symlink(torn,symlink);
  market_reference::DurableMarketReferenceV1 symlink_writer(symlink);
  assert(!symlink_writer.healthy());
  fs::remove_all(dir);
}
