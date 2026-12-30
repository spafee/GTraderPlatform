#include "trader_preferences.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::execution_projection::counter {
namespace {
using Mode=TapTraderModeV1::Mode;
struct File {
  int fd;
  ~File() { if (fd>=0) ::close(fd); }
};

// Preserve the exact ID bytes, even on a case-insensitive file system.
std::string key(U tenant,const Id& id) {
  constexpr char digits[]="0123456789abcdef";
  std::string value=std::to_string(tenant)+"-";
  for (unsigned char c:id.view()) {
    value+=digits[c>>4];
    value+=digits[c&15];
  }
  return value+".mode";
}

struct Record {
  U revision{};
  Mode mode{};
  std::string encode(const std::string& name) const {
    constexpr const char* modes[]{"follow","net","open-close"};
    return "TAP1 "+name+" "+std::to_string(revision)+" "+modes[U(mode)]+"\n";
  }
};

bool read_record(int dir,const std::string& name,Record& record) {
  File file{::openat(dir,name.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK)};
  if (file.fd<0) return errno==ENOENT;
  char buf[256];
  struct stat st{};
  if (::fstat(file.fd,&st)!=0 || !S_ISREG(st.st_mode) || st.st_nlink!=1 ||
      st.st_uid!=::geteuid() || (st.st_mode&0777)!=0600 ||
      st.st_size<=0 || st.st_size>=off_t(sizeof(buf))) return false;
  const auto n=::read(file.fd,buf,sizeof(buf));
  if (n!=st.st_size) return false;
  const Text bytes(buf,n);
  const auto prefix="TAP1 "+name+" ";
  if (!bytes.starts_with(prefix)) return false;
  const auto parsed=std::from_chars(buf+prefix.size(),buf+n,record.revision);
  if (parsed.ec!=std::errc{} || !record.revision) return false;
  for (auto mode:{Mode::FollowProduct,Mode::Net,Mode::OpenClose}) {
    record.mode=mode;
    if (bytes==record.encode(name)) return true;
  }
  return false;
}

// Same-directory publication keeps the previous record intact through all
// failures before rename. A failed directory flush requires a fresh load.
bool publish(int dir,const std::string& name,const std::string& bytes) {
  const auto tmp=name+".tmp";
  if (::unlinkat(dir,tmp.c_str(),0)!=0 && errno!=ENOENT) return false;
  File file{::openat(dir,tmp.c_str(),O_WRONLY|O_CLOEXEC|O_CREAT|O_EXCL,0600)};
  if (file.fd<0) return false;
  if (::fchmod(file.fd,0600)!=0 || ::write(file.fd,bytes.data(),bytes.size())!=ssize_t(bytes.size()) ||
      ::fsync(file.fd)!=0 || ::renameat(dir,tmp.c_str(),dir,name.c_str())!=0) {
    ::unlinkat(dir,tmp.c_str(),0);
    return false;
  }
  return ::fsync(dir)==0;
}
}

TapTraderPreferencesV1::TapTraderPreferencesV1(std::filesystem::path root,U tenant,Id trader)
    :root_(std::move(root)),tenant_(tenant),choice_(std::make_shared<TapTraderModeV1>(tenant,trader)) {}

std::string TapTraderPreferencesV1::error() const {
  std::lock_guard guard(mutex_);
  return error_;
}

bool TapTraderPreferencesV1::access(std::optional<Mode> requested) {
  if (runtime::HotPathIoScopeV1::active()) return false;
  std::lock_guard guard(mutex_);
  const auto fail=[&](const char* text){ error_=text; return false; };
  if (!tenant_ || !choice_->id()) return fail("缺少租户或交易员身份");
  if (requested && (!revision_ || *requested>Mode::OpenClose)) return fail("未加载偏好或模式无效");
  if (root_.empty() || root_.native().find('\0')!=std::string::npos ||
      !root_.has_filename() || root_.filename()=="." || root_.filename()=="..")
    return fail("偏好目录路径无效");
  if (!requested && ::mkdir(root_.c_str(),0700)!=0 && errno!=EEXIST)
    return fail("无法创建偏好目录");
  File dir{::open(root_.c_str(),O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW)};
  struct stat st{};
  if (dir.fd<0 || ::fstat(dir.fd,&st)!=0 || st.st_uid!=::geteuid() || (st.st_mode&0777)!=0700)
    return fail("偏好目录必须属于当前用户且权限为 0700");
  if (::flock(dir.fd,requested ? LOCK_EX : LOCK_SH)!=0) return fail("无法锁定偏好目录");
  const auto name=key(tenant_,choice_->id());
  Record record{};
  if (!read_record(dir.fd,name,record) || (!record.revision && revision_.value_or(0)))
    return fail("偏好记录缺失、损坏、身份不符或权限异常");
  if (revision_ && (record.revision<*revision_ ||
                    (record.revision==*revision_ && record.mode!=choice_->mode())))
    return fail("偏好版本倒退或同版本内容冲突，请核对偏好记录");
  if (requested) {
    if (*revision_!=record.revision)
      return fail("其他终端已修改偏好，请重新加载");
    if (record.revision==UINT64_MAX) return fail("偏好版本号已用尽");
    record={record.revision+1,*requested};
    if (!publish(dir.fd,name,record.encode(name))) return fail("偏好写入未确认，请重新加载");
  }
  revision_=record.revision;
  error_.clear();
  return choice_->select(tenant_,choice_->id(),record.mode);
}
}
