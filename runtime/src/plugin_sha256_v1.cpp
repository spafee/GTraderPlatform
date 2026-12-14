#include <gtrader/runtime/plugin_sha256_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <limits>
#include <new>
#include <sys/stat.h>
#include <unistd.h>

#ifdef GTRADER_RUNTIME_PLUGIN_SHA256_AVAILABLE
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/evp.h>
#endif
#endif

namespace gtrader::runtime {

struct Sha256PrefixV1::State {
  std::uint64_t size{};
#ifdef GTRADER_RUNTIME_PLUGIN_SHA256_AVAILABLE
#ifdef __APPLE__
  CC_SHA256_CTX context{};
#else
  EVP_MD_CTX* context{EVP_MD_CTX_new()};
  ~State() { EVP_MD_CTX_free(context); }
#endif
#endif
};

Sha256PrefixV1::Sha256PrefixV1() noexcept {
#ifdef GTRADER_RUNTIME_PLUGIN_SHA256_AVAILABLE
  state_.reset(new (std::nothrow) State{});
  if (!state_) return;
#ifdef __APPLE__
  if (CC_SHA256_Init(&state_->context)!=1) state_.reset();
#else
  if (!state_->context || EVP_DigestInit_ex(state_->context,EVP_sha256(),nullptr)!=1)
    state_.reset();
#endif
#endif
}

Sha256PrefixV1::~Sha256PrefixV1()=default;
Sha256PrefixV1::Sha256PrefixV1(Sha256PrefixV1&&) noexcept=default;

std::uint64_t Sha256PrefixV1::size() const noexcept {
  return state_ ? state_->size : 0;
}

bool Sha256PrefixV1::append(std::span<const std::uint8_t> bytes) noexcept {
#ifndef GTRADER_RUNTIME_PLUGIN_SHA256_AVAILABLE
  (void)bytes;
  return false;
#else
  if (!state_) return false;
  // SHA-256 encodes the input length in bits in one 64-bit word.
  constexpr auto max_bytes=std::numeric_limits<std::uint64_t>::max()/8;
  if (bytes.size()>max_bytes-state_->size) {
    state_.reset();
    return false;
  }
  while (!bytes.empty()) {
    constexpr std::size_t limit=1024*1024;
    const auto chunk=bytes.first(std::min(bytes.size(),limit));
#ifdef __APPLE__
    const bool okay=CC_SHA256_Update(&state_->context,chunk.data(),
                                    static_cast<CC_LONG>(chunk.size()))==1;
#else
    const bool okay=EVP_DigestUpdate(state_->context,chunk.data(),chunk.size())==1;
#endif
    if (!okay) {
      state_.reset();
      return false;
    }
    state_->size+=chunk.size();
    bytes=bytes.subspan(chunk.size());
  }
  return true;
#endif
}

bool Sha256PrefixV1::snapshot(std::uint64_t expected_size,
    std::array<std::uint8_t,32>& digest) const noexcept {
  digest.fill(0);
  if (!state_ || !expected_size || expected_size!=state_->size) return false;
#ifndef GTRADER_RUNTIME_PLUGIN_SHA256_AVAILABLE
  return false;
#else
  std::array<std::uint8_t,32> result{};
#ifdef __APPLE__
  // CommonCrypto exposes the complete value state as fixed-size arrays.
  auto copy=state_->context;
  if (CC_SHA256_Final(result.data(),&copy)!=1) return false;
#else
  EVP_MD_CTX* copy=EVP_MD_CTX_new();
  if (!copy) return false;
  unsigned int size{};
  const bool okay=EVP_MD_CTX_copy_ex(copy,state_->context)==1 &&
      EVP_DigestFinal_ex(copy,result.data(),&size)==1 && size==result.size();
  EVP_MD_CTX_free(copy);
  if (!okay) return false;
#endif
  digest=result;
  return true;
#endif
}

bool plugin_sha256_bytes_v1(std::span<const std::uint8_t> bytes,
    std::array<std::uint8_t,32>& digest) noexcept {
  digest.fill(0);
  if (bytes.empty()) return false;
#ifndef GTRADER_RUNTIME_PLUGIN_SHA256_AVAILABLE
  return false;
#elif defined(__APPLE__)
  bool okay;
  if (bytes.size()<=std::numeric_limits<CC_LONG>::max()) {
    okay=CC_SHA256(bytes.data(),static_cast<CC_LONG>(bytes.size()),digest.data())!=nullptr;
  } else {
    constexpr std::size_t chunk_limit=1024*1024;
    CC_SHA256_CTX context{};
    okay=CC_SHA256_Init(&context)==1;
    while (okay && !bytes.empty()) {
      const auto chunk=bytes.first(std::min(bytes.size(),chunk_limit));
      okay=CC_SHA256_Update(
          &context,chunk.data(),static_cast<CC_LONG>(chunk.size()))==1;
      bytes=bytes.subspan(chunk.size());
    }
    okay=okay && CC_SHA256_Final(digest.data(),&context)==1;
  }
  if (!okay) digest.fill(0);
  return okay;
#else
  unsigned int size{};
  const bool okay=EVP_Digest(bytes.data(),bytes.size(),digest.data(),&size,
      EVP_sha256(),nullptr)==1 && size==digest.size();
  if (!okay) digest.fill(0);
  return okay;
#endif
}

bool plugin_sha256_fd_v1(
    int descriptor,std::array<std::uint8_t,32>& digest) noexcept {
#ifndef GTRADER_RUNTIME_PLUGIN_SHA256_AVAILABLE
  (void)descriptor;
  digest.fill(0);
  return false;
#else
  struct stat before{},after{};
  if (::fstat(descriptor,&before)!=0 || !S_ISREG(before.st_mode) ||
      before.st_size<=0) return false;
#ifdef __APPLE__
  CC_SHA256_CTX context{};
  if (CC_SHA256_Init(&context)!=1) return false;
#else
  EVP_MD_CTX* context=EVP_MD_CTX_new();
  if (!context) return false;
  if (EVP_DigestInit_ex(context,EVP_sha256(),nullptr)!=1) {
    EVP_MD_CTX_free(context);
    return false;
  }
#endif
  std::array<std::uint8_t,65536> chunk{};
  off_t offset{};
  bool okay=true;
  while (offset<before.st_size) {
    const auto requested=static_cast<std::size_t>(
        std::min<off_t>(static_cast<off_t>(chunk.size()),before.st_size-offset));
    const auto count=::pread(descriptor,chunk.data(),requested,offset);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) { okay=false; break; }
#ifdef __APPLE__
    if (CC_SHA256_Update(&context,chunk.data(),static_cast<CC_LONG>(count))!=1)
      okay=false;
#else
    if (EVP_DigestUpdate(context,chunk.data(),static_cast<std::size_t>(count))!=1)
      okay=false;
#endif
    if (!okay) break;
    offset+=static_cast<off_t>(count);
  }
#ifdef __APPLE__
  okay=okay && CC_SHA256_Final(digest.data(),&context)==1;
#else
  unsigned int length{};
  okay=okay && EVP_DigestFinal_ex(context,digest.data(),&length)==1 &&
      length==digest.size();
  EVP_MD_CTX_free(context);
#endif
  if (::fstat(descriptor,&after)!=0 || before.st_dev!=after.st_dev ||
      before.st_ino!=after.st_ino || before.st_size!=after.st_size)
    return false;
#ifdef __APPLE__
  if (before.st_mtimespec.tv_sec!=after.st_mtimespec.tv_sec ||
      before.st_mtimespec.tv_nsec!=after.st_mtimespec.tv_nsec ||
      before.st_ctimespec.tv_sec!=after.st_ctimespec.tv_sec ||
      before.st_ctimespec.tv_nsec!=after.st_ctimespec.tv_nsec) return false;
#else
  if (before.st_mtim.tv_sec!=after.st_mtim.tv_sec ||
      before.st_mtim.tv_nsec!=after.st_mtim.tv_nsec ||
      before.st_ctim.tv_sec!=after.st_ctim.tv_sec ||
      before.st_ctim.tv_nsec!=after.st_ctim.tv_nsec) return false;
#endif
  return okay;
#endif
}

} // namespace gtrader::runtime
