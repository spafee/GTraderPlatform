#include <gtrader/runtime/plugin_approval_record_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>

namespace gtrader::runtime {
namespace {
using Bytes=std::vector<std::uint8_t>;
void put(Bytes& bytes,std::uint64_t value,unsigned width) {
  for (int shift=static_cast<int>((width-1)*8);shift>=0;shift-=8)
    bytes.push_back(static_cast<std::uint8_t>(value>>shift));
}
std::uint64_t get(std::span<const std::uint8_t> bytes,std::size_t& offset,
    unsigned width) noexcept {
  std::uint64_t value{};
  for (unsigned i=0;i<width;++i) value=(value<<8U)|bytes[offset++];
  return value;
}
void append(Bytes& bytes,const std::array<std::uint8_t,32>& digest) {
  bytes.insert(bytes.end(),digest.begin(),digest.end());
}
void read_digest(std::span<const std::uint8_t> bytes,std::size_t& offset,
    std::array<std::uint8_t,32>& digest) noexcept {
  std::copy_n(bytes.begin()+static_cast<std::ptrdiff_t>(offset),digest.size(),
      digest.begin());
  offset+=digest.size();
}
bool zero(const std::array<std::uint8_t,32>& digest) noexcept {
  return std::all_of(digest.begin(),digest.end(),
      [](std::uint8_t byte) { return byte==0; });
}
}

std::vector<std::uint8_t> encode_plugin_approval_record_v1(
    const PluginApprovalRecordV1& record) {
  const auto& m=record.manifest;
  Bytes bytes{'G','P','A','2'};
  put(bytes,kPluginApprovalRecordSizeV1,4);
  put(bytes,1,2);
  put(bytes,1,2);
  put(bytes,m.generation,8);
  put(bytes,m.effective_sequence,8);
  put(bytes,static_cast<std::uint32_t>(m.stage),4);
  put(bytes,0,4);
  put(bytes,m.capability.high,8);
  put(bytes,m.capability.low,8);
  put(bytes,m.abi_version,4);
  put(bytes,m.input_schema_version,4);
  put(bytes,m.output_schema_version,4);
  put(bytes,m.input_bytes,4);
  put(bytes,m.output_bytes,4);
  put(bytes,0,4);
  append(bytes,m.scope_digest);
  append(bytes,m.module_digest);
  append(bytes,m.helper_digest);
  append(bytes,m.configuration_digest);
  put(bytes,m.first_sequence,8);
  put(bytes,m.last_sequence,8);
  put(bytes,m.every_nth,8);
  append(bytes,record.prior_approval_digest);
  put(bytes,journal_crc32_v1(bytes),4);
  put(bytes,kJournalCommitMarkerV1,4);
  return bytes;
}

std::optional<PluginApprovalRecordV1> decode_plugin_approval_record_v1(
    std::span<const std::uint8_t> bytes) noexcept {
  if (bytes.size()!=kPluginApprovalRecordSizeV1 ||
      !std::equal(bytes.begin(),bytes.begin()+4,"GPA2")) return {};
  std::size_t offset=4;
  if (get(bytes,offset,4)!=kPluginApprovalRecordSizeV1 ||
      get(bytes,offset,2)!=1 || get(bytes,offset,2)!=1) return {};
  PluginApprovalRecordV1 record;
  auto& m=record.manifest;
  m.generation=get(bytes,offset,8);
  m.effective_sequence=get(bytes,offset,8);
  m.stage=static_cast<PluginRolloutStageV1>(get(bytes,offset,4));
  if (get(bytes,offset,4)!=0) return {};
  m.capability.high=get(bytes,offset,8);
  m.capability.low=get(bytes,offset,8);
  m.abi_version=static_cast<std::uint32_t>(get(bytes,offset,4));
  m.input_schema_version=static_cast<std::uint32_t>(get(bytes,offset,4));
  m.output_schema_version=static_cast<std::uint32_t>(get(bytes,offset,4));
  m.input_bytes=static_cast<std::uint32_t>(get(bytes,offset,4));
  m.output_bytes=static_cast<std::uint32_t>(get(bytes,offset,4));
  if (get(bytes,offset,4)!=0) return {};
  read_digest(bytes,offset,m.scope_digest);
  read_digest(bytes,offset,m.module_digest);
  read_digest(bytes,offset,m.helper_digest);
  read_digest(bytes,offset,m.configuration_digest);
  m.first_sequence=get(bytes,offset,8);
  m.last_sequence=get(bytes,offset,8);
  m.every_nth=get(bytes,offset,8);
  read_digest(bytes,offset,record.prior_approval_digest);
  if (get(bytes,offset,4)!=journal_crc32_v1(bytes.first(bytes.size()-8)) ||
      get(bytes,offset,4)!=kJournalCommitMarkerV1 || offset!=bytes.size() ||
      !m.generation || !m.effective_sequence ||
      m.stage<PluginRolloutStageV1::Shadow ||
      m.stage>PluginRolloutStageV1::Rollback ||
      (m.generation==1 && !zero(record.prior_approval_digest)) ||
      (m.generation>1 && zero(record.prior_approval_digest))) return {};
  return record;
}

} // namespace gtrader::runtime
