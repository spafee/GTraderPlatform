#include <gtrader/market_reference/durable_market_reference_v1.hpp>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gtrader::market_reference {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::uint32_t kCommit=0x434f4d54;
#ifdef GTRADER_MARKET_REFERENCE_TEST_MAX_BYTES
constexpr std::size_t kMaximumFile=GTRADER_MARKET_REFERENCE_TEST_MAX_BYTES;
#else
constexpr std::size_t kMaximumFile=16U*1024U*1024U;
#endif
constexpr std::size_t kFrameSize=254;

void put(Bytes& out,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& in,std::size_t& at,int width) {
  std::uint64_t result{};
  for (int i=0;i<width;++i)
    result=(result<<8)|in[at++];
  return result;
}
std::uint32_t crc_update(std::uint32_t result,
                         const std::uint8_t* data,std::size_t size) {
  for (std::size_t i=0;i<size;++i) {
    result^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(result&1U);
      result=(result>>1U)^(0xedb88320U&mask);
    }
  }
  return result;
}
std::uint32_t crc(const std::uint8_t* data,std::size_t size) {
  return ~crc_update(0xffffffffU,data,size);
}
void put_text(Bytes& out,const std::string& text,std::size_t maximum) {
  put(out,text.size(),1);
  out.insert(out.end(),text.begin(),text.end());
  out.insert(out.end(),maximum-text.size(),0);
}
bool get_text(const Bytes& in,std::size_t& at,std::size_t maximum,
              std::string& text) {
  const auto size=get(in,at,1);
  if (size>maximum) return false;
  text.assign(reinterpret_cast<const char*>(in.data()+at),
              static_cast<std::size_t>(size));
  for (std::size_t i=static_cast<std::size_t>(size);i<maximum;++i)
    if (in[at+i]!=0) return false;
  at+=maximum;
  return true;
}
Bytes encode(std::uint64_t sequence,const contracts::MarketReferenceV1& r,
             std::uint64_t device,std::uint64_t inode) {
  Bytes out{'G','R','F','1'};
  put(out,0,4); put(out,1,2); put(out,0,2); put(out,sequence,8);
  put(out,device,8); put(out,inode,8);
  put(out,r.currency.id,8); put(out,r.currency.revision,8);
  put_text(out,r.currency.code,12); put(out,r.currency.minor_units,1);
  put(out,r.calendar.id,8); put(out,r.calendar.revision,8);
  put_text(out,r.calendar.zone_label,64);
  put(out,r.book.tenant_id,8); put(out,r.book.account_id,8);
  put(out,r.book.book_id,8); put(out,r.book.revision,8);
  put(out,r.instrument.venue_id,8); put(out,r.instrument.instrument_id,8);
  put(out,r.instrument.revision,8);
  put(out,r.instrument.quote_currency_id,8); put(out,r.instrument.calendar_id,8);
  for (const auto value:{r.instrument.price_tick,r.instrument.lot_size,
                         r.instrument.contract_multiplier}) {
    put(out,std::bit_cast<std::uint64_t>(value.coefficient),8);
    put(out,value.scale,1);
  }
  const auto length=out.size()+8;
  for (int i=0;i<4;++i)
    out[4+static_cast<std::size_t>(i)]=
        static_cast<std::uint8_t>(length>>((3-i)*8));
  put(out,crc(out.data(),out.size()),4); put(out,kCommit,4);
  return out;
}
bool decode(const Bytes& frame,std::uint64_t& sequence,
            std::uint64_t& device,std::uint64_t& inode,
            contracts::MarketReferenceV1& r) {
  if (frame.size()!=kFrameSize ||
      frame[0]!='G' || frame[1]!='R' || frame[2]!='F' || frame[3]!='1')
    return false;
  std::size_t at=4;
  if (get(frame,at,4)!=frame.size() || get(frame,at,2)!=1 ||
      get(frame,at,2)!=0 ||
      crc(frame.data(),frame.size()-8)!=
          [&] { auto p=frame.size()-8; return get(frame,p,4); }() ||
      [&] { auto p=frame.size()-4; return get(frame,p,4); }()!=kCommit)
    return false;
  sequence=get(frame,at,8);
  device=get(frame,at,8); inode=get(frame,at,8);
  r.currency.id=get(frame,at,8); r.currency.revision=get(frame,at,8);
  if (!get_text(frame,at,12,r.currency.code)) return false;
  r.currency.minor_units=static_cast<std::uint8_t>(get(frame,at,1));
  r.calendar.id=get(frame,at,8); r.calendar.revision=get(frame,at,8);
  if (!get_text(frame,at,64,r.calendar.zone_label)) return false;
  r.book.tenant_id=get(frame,at,8); r.book.account_id=get(frame,at,8);
  r.book.book_id=get(frame,at,8); r.book.revision=get(frame,at,8);
  r.instrument.venue_id=get(frame,at,8);
  r.instrument.instrument_id=get(frame,at,8);
  r.instrument.revision=get(frame,at,8);
  r.instrument.quote_currency_id=get(frame,at,8);
  r.instrument.calendar_id=get(frame,at,8);
  auto decimal=[&](contracts::DecimalV1& d) {
    d.coefficient=std::bit_cast<std::int64_t>(get(frame,at,8));
    d.scale=static_cast<std::uint8_t>(get(frame,at,1));
  };
  decimal(r.instrument.price_tick);
  decimal(r.instrument.lot_size);
  decimal(r.instrument.contract_multiplier);
  return at==frame.size()-8 && sequence && r.valid();
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
         ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0;
  ::close(fd);
  return ok;
}
bool read_all(int fd,Bytes& out) {
  struct stat st{};
  if (::fstat(fd,&st)!=0 || st.st_size<=0 ||
      static_cast<std::uint64_t>(st.st_size)>kMaximumFile)
    return false;
  out.resize(static_cast<std::size_t>(st.st_size));
  std::size_t at{};
  while (at<out.size()) {
    const auto count=::pread(fd,out.data()+at,out.size()-at,
                              static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  struct stat after{};
  return ::fstat(fd,&after)==0 && after.st_size==st.st_size;
}
bool same_scope(const contracts::MarketReferenceV1& a,
                const contracts::MarketReferenceV1& b) {
  return a.currency.id==b.currency.id && a.calendar.id==b.calendar.id &&
      a.book.tenant_id==b.book.tenant_id &&
      a.book.account_id==b.book.account_id &&
      a.book.book_id==b.book.book_id &&
      a.instrument.venue_id==b.instrument.venue_id &&
      a.instrument.instrument_id==b.instrument.instrument_id &&
      a.instrument.quote_currency_id==b.instrument.quote_currency_id &&
      a.instrument.calendar_id==b.instrument.calendar_id;
}
bool next_revision(const contracts::MarketReferenceV1& a,
                   const contracts::MarketReferenceV1& b) {
  if (!same_scope(a,b)) return false;
  const bool monotone=b.currency.revision>=a.currency.revision &&
      b.calendar.revision>=a.calendar.revision &&
      b.book.revision>=a.book.revision &&
      b.instrument.revision>=a.instrument.revision;
  const bool changed=b.currency.revision>a.currency.revision ||
      b.calendar.revision>a.calendar.revision ||
      b.book.revision>a.book.revision ||
      b.instrument.revision>a.instrument.revision;
  const auto same_decimal=[](const contracts::DecimalV1& x,
                             const contracts::DecimalV1& y) {
    return x.coefficient==y.coefficient && x.scale==y.scale;
  };
  const bool unchanged_versions_preserve_values=
      (b.currency.revision!=a.currency.revision ||
       (b.currency.code==a.currency.code &&
        b.currency.minor_units==a.currency.minor_units)) &&
      (b.calendar.revision!=a.calendar.revision ||
       b.calendar.zone_label==a.calendar.zone_label) &&
      (b.instrument.revision!=a.instrument.revision ||
       (same_decimal(b.instrument.price_tick,a.instrument.price_tick) &&
        same_decimal(b.instrument.lot_size,a.instrument.lot_size) &&
        same_decimal(b.instrument.contract_multiplier,
                     a.instrument.contract_multiplier)));
  return monotone && changed && unchanged_versions_preserve_values;
}
std::optional<std::vector<MarketReferenceCutV1>> read_cuts_fd(
    int fd,const std::filesystem::path& path) {
  struct stat st{};
  const bool valid_identity=same_file(fd,path) && ::fstat(fd,&st)==0;
  Bytes bytes;
  const bool read_ok=valid_identity && read_all(fd,bytes) &&
                     same_file(fd,path);
  if (!read_ok) return std::nullopt;
  std::vector<MarketReferenceCutV1> cuts;
  std::size_t at{};
  std::uint32_t prefix_crc_state=0xffffffffU;
  while (at<bytes.size()) {
    if (bytes.size()-at<8) return std::nullopt;
    std::size_t length_at=at+4;
    const auto length=get(bytes,length_at,4);
    if (length!=kFrameSize || length>bytes.size()-at)
      return std::nullopt;
    const auto end=at+static_cast<std::size_t>(length);
    Bytes frame(bytes.begin()+static_cast<std::ptrdiff_t>(at),
                bytes.begin()+static_cast<std::ptrdiff_t>(end));
    contracts::MarketReferenceV1 reference;
    std::uint64_t sequence{},device{},inode{};
    if (!decode(frame,sequence,device,inode,reference) ||
        device!=static_cast<std::uint64_t>(st.st_dev) ||
        inode!=static_cast<std::uint64_t>(st.st_ino) ||
        sequence!=static_cast<std::uint64_t>(cuts.size())+1 ||
        (!cuts.empty() && !next_revision(cuts.back().reference,reference)))
      return std::nullopt;
    prefix_crc_state=crc_update(prefix_crc_state,bytes.data()+at,end-at);
    cuts.push_back({path,static_cast<std::uint64_t>(st.st_dev),
                    static_cast<std::uint64_t>(st.st_ino),end,
                    ~prefix_crc_state,sequence,std::move(reference)});
    at=end;
  }
  return cuts.empty() ? std::nullopt
                      : std::optional<std::vector<MarketReferenceCutV1>>(
                            std::move(cuts));
}
std::optional<std::vector<MarketReferenceCutV1>> read_cuts(
    const std::filesystem::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  if (fd<0) return std::nullopt;
  auto cuts=read_cuts_fd(fd,path);
  ::close(fd);
  return cuts;
}
bool cut_matches(const MarketReferenceCutV1& a,
                 const MarketReferenceCutV1& b) {
  if (!a.reference.valid() || !b.reference.valid()) return false;
  return a.path==b.path && a.device==b.device && a.inode==b.inode &&
      a.byte_length==b.byte_length && a.prefix_crc==b.prefix_crc &&
      a.publication_sequence==b.publication_sequence &&
      encode(a.publication_sequence,a.reference,a.device,a.inode)==
          encode(b.publication_sequence,b.reference,b.device,b.inode);
}
} // namespace

DurableMarketReferenceV1::DurableMarketReferenceV1(
    std::filesystem::path path,std::function<int(int)> sync,
    std::function<ssize_t(int,const void*,std::size_t)> write,
    std::optional<TrustedMarketReferenceCutV1> expected)
    :path_(std::move(path)),sync_(std::move(sync)),write_(std::move(write)) {
  if (!sync_) sync_=[](int fd){ return ::fsync(fd); };
  if (!write_) write_=[](int fd,const void* data,std::size_t size){
    return ::write(fd,data,size);
  };
  bool created=false;
  descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,
                     0600);
  if (descriptor_>=0) created=true;
  else if (errno==EEXIST)
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0 || ::flock(descriptor_,LOCK_EX|LOCK_NB)!=0 ||
      !same_file(descriptor_,path_)) {
    fail();
    return;
  }
  if (created) {
    healthy_=!expected && sync_parent(path_);
  } else {
    if (!expected) {
      fail();
      return;
    }
    const auto anchored=recover_current(path_,*expected);
    if (anchored) current_=anchored->evidence();
    struct stat st{};
    healthy_=current_ && ::fstat(descriptor_,&st)==0 &&
        current_->device==static_cast<std::uint64_t>(st.st_dev) &&
        current_->inode==static_cast<std::uint64_t>(st.st_ino);
  }
  if (!healthy_) fail();
}
DurableMarketReferenceV1::~DurableMarketReferenceV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurableMarketReferenceV1::fail() noexcept {
  healthy_=false;
  current_.reset();
  if (descriptor_>=0) {
    ::close(descriptor_);
    descriptor_=-1;
  }
}
bool DurableMarketReferenceV1::healthy() const noexcept {
  return healthy_ && same_file(descriptor_,path_);
}
ReferencePublishStatusV1 DurableMarketReferenceV1::publish(
    std::uint64_t sequence,const contracts::MarketReferenceV1& reference) {
  if (!healthy()) return ReferencePublishStatusV1::Unavailable;
  if (current_ && !verify_current(TrustedMarketReferenceCutV1(*current_))) {
    fail();
    return ReferencePublishStatusV1::Unavailable;
  }
  if (!reference.valid() || !sequence)
    return ReferencePublishStatusV1::Invalid;
  struct stat st{};
  if (::fstat(descriptor_,&st)!=0 || st.st_size<0) {
    fail();
    return ReferencePublishStatusV1::Unavailable;
  }
  const auto previous=current_ ? current_->publication_sequence : 0;
  if (sequence<=previous)
    return sequence==previous &&
           encode(sequence,reference,static_cast<std::uint64_t>(st.st_dev),
                  static_cast<std::uint64_t>(st.st_ino))==
               encode(sequence,current_->reference,current_->device,
                      current_->inode)
        ? ReferencePublishStatusV1::Replay
        : ReferencePublishStatusV1::Conflict;
  if (previous==std::numeric_limits<std::uint64_t>::max() ||
      sequence!=previous+1)
    return ReferencePublishStatusV1::Gap;
  if (current_ && !next_revision(current_->reference,reference))
    return ReferencePublishStatusV1::Invalid;
  const auto frame=encode(sequence,reference,
                          static_cast<std::uint64_t>(st.st_dev),
                          static_cast<std::uint64_t>(st.st_ino));
  if ((current_ && static_cast<std::uint64_t>(st.st_size)!=
                       current_->byte_length) ||
      (!current_ && st.st_size!=0) ||
      static_cast<std::uint64_t>(st.st_size)>kMaximumFile-frame.size()) {
    fail();
    return ReferencePublishStatusV1::Unavailable;
  }
  if (::lseek(descriptor_,0,SEEK_END)!=st.st_size) {
    fail();
    return ReferencePublishStatusV1::IoError;
  }
  std::size_t at{};
  while (at<frame.size()) {
    const auto count=write_(descriptor_,frame.data()+at,frame.size()-at);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) {
      fail();
      return ReferencePublishStatusV1::IoError;
    }
    at+=static_cast<std::size_t>(count);
  }
  if (sync_(descriptor_)!=0 || !sync_parent(path_) ||
      !same_file(descriptor_,path_)) {
    fail();
    return ReferencePublishStatusV1::IoError;
  }
  auto recovered=recover_current(path_);
  if (!recovered || recovered->publication_sequence!=sequence ||
      encode(sequence,recovered->reference,recovered->device,
             recovered->inode)!=frame) {
    fail();
    return ReferencePublishStatusV1::Unavailable;
  }
  current_=std::move(recovered);
  return ReferencePublishStatusV1::Published;
}
std::optional<TrustedMarketReferenceCutV1>
DurableMarketReferenceV1::current() const {
  if (!healthy() || !current_ ||
      !verify_current(TrustedMarketReferenceCutV1(*current_)))
    return std::nullopt;
  return TrustedMarketReferenceCutV1(*current_);
}
std::optional<MarketReferenceCutV1>
DurableMarketReferenceV1::recover_current(
    const std::filesystem::path& path) {
  const auto cuts=read_cuts(path);
  if (!cuts) return std::nullopt;
  return cuts->back();
}
std::optional<MarketReferenceCutV1>
DurableMarketReferenceV1::recover_historical(
    const std::filesystem::path& path,std::uint64_t publication_sequence) {
  if (!publication_sequence) return std::nullopt;
  const auto cuts=read_cuts(path);
  if (!cuts || publication_sequence>cuts->size()) return std::nullopt;
  return (*cuts)[static_cast<std::size_t>(publication_sequence-1)];
}
std::optional<TrustedMarketReferenceCutV1>
DurableMarketReferenceV1::recover_current(
    const std::filesystem::path& path,
    const TrustedMarketReferenceCutV1& expected) {
  const auto head=recover_current(path);
  if (!head || !cut_matches(*head,expected.evidence()))
    return std::nullopt;
  return TrustedMarketReferenceCutV1(*head);
}
std::optional<TrustedMarketReferenceCutV1>
DurableMarketReferenceV1::recover_trusted(
    const std::filesystem::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  const bool locked=::flock(fd,LOCK_EX|LOCK_NB)==0;
  const auto before=locked ? read_cuts_fd(fd,path) : std::nullopt;
  const bool synced=before && ::fsync(fd)==0 && sync_parent(path) &&
                    same_file(fd,path);
  const auto after=synced ? read_cuts_fd(fd,path) : std::nullopt;
  const bool same_head=after && before &&
                       cut_matches(before->back(),after->back()) &&
                       same_file(fd,path);
  const auto result=same_head
      ? std::optional<TrustedMarketReferenceCutV1>(
            TrustedMarketReferenceCutV1(after->back()))
      : std::nullopt;
  ::close(fd);
  return result;
}
bool DurableMarketReferenceV1::verify_current(
    const TrustedMarketReferenceCutV1& cut) {
  return recover_current(cut.evidence().path,cut).has_value();
}
bool DurableMarketReferenceV1::verify_historical(
    const MarketReferenceCutV1& cut) {
  const auto cuts=read_cuts(cut.path);
  if (!cuts) return false;
  const auto it=std::find_if(cuts->begin(),cuts->end(),
      [&](const auto& candidate){
        return candidate.publication_sequence==cut.publication_sequence;
      });
  return it!=cuts->end() && cut_matches(*it,cut);
}
std::optional<TrustedMarketReferenceCutV1>
DurableMarketReferenceV1::reconcile_uncertain(
    const std::filesystem::path& path,
    const TrustedMarketReferenceCutV1& trusted_prior) {
  const auto& prior=trusted_prior.evidence();
  if (path!=prior.path) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  const bool locked=::flock(fd,LOCK_EX|LOCK_NB)==0;
  const auto before=locked ? read_cuts_fd(fd,path) : std::nullopt;
  const bool matching_prior=before && prior.publication_sequence>0 &&
      before->size()==prior.publication_sequence+1 &&
      cut_matches((*before)[static_cast<std::size_t>(
          prior.publication_sequence-1)],prior);
  const bool synced=matching_prior && ::fsync(fd)==0 &&
                    sync_parent(path) && same_file(fd,path);
  const auto after=synced ? read_cuts_fd(fd,path) : std::nullopt;
  const bool same_head=after && before &&
      after->size()==before->size() &&
      cut_matches(after->back(),before->back()) &&
      cut_matches((*after)[static_cast<std::size_t>(
          prior.publication_sequence-1)],prior) && same_file(fd,path);
  const auto result=same_head
      ? std::optional<TrustedMarketReferenceCutV1>(
            TrustedMarketReferenceCutV1(after->back()))
      : std::nullopt;
  ::close(fd);
  return result;
}
} // namespace gtrader::market_reference
