#pragma once

#include <gtrader/execution_projection/in_memory_execution_v1.hpp>

#include <memory>
#include <string>

namespace gtrader::execution_projection {

// Strategy type, running instance and immutable configuration revision.
struct CounterStrategyInstanceV1 {
  std::uint64_t strategy{},instance{},revision{};
  bool operator==(const CounterStrategyInstanceV1&) const=default;
};

// Supplied by the trusted strategy entry point before quote evaluation.
struct CounterStrategyInputV1 {
  std::size_t index{};
  CounterStrategyInstanceV1 instance{};
};

// One pre-issued directory per original session and reference range. Its
// entries never change while any covered order or fill can be queried.
class CounterStrategyDirectoryV1 {
  using Word=std::uint64_t;
  using Entry=CounterStrategyInstanceV1;
  CounterReferenceRangeV1 range_;
  Word front_,session_;
  std::vector<Entry> entries_;
  CounterStrategyDirectoryV1(CounterReferenceRangeV1,Word,Word,std::span<const Entry>);
public:
  CounterStrategyDirectoryV1(const CounterStrategyDirectoryV1&)=delete;
  CounterStrategyDirectoryV1& operator=(const CounterStrategyDirectoryV1&)=delete;
  bool operator==(const CounterStrategyDirectoryV1&) const=default;
  // Cold installation. Keep the independently issued directory unchanged.
  [[nodiscard]] static std::shared_ptr<const CounterStrategyDirectoryV1> make(
      const CounterReferenceRangeV1&,Word front,Word session,
      std::span<const Entry>,std::span<const InMemoryExecutionSlotV1> layout);
  [[nodiscard]] const CounterReferenceRangeV1& range() const noexcept { return range_; }
  [[nodiscard]] bool session(Word front,Word session) const noexcept {
    return front==front_ && session==session_;
  }
  // A canonical exact binding for the cold authority. No hash truncation.
  [[nodiscard]] std::string binding() const;
  [[nodiscard]] bool contains(Entry entry) const noexcept;
  [[nodiscard]] bool accepts(const CounterStrategyInputV1& input) const noexcept {
    return input.index<entries_.size() && entries_[input.index]==input.instance;
  }
  // Single dispatch sequencer. The trusted strategy input is bound to an
  // entry at initialization. Never derive it from price, lots or timing.
  [[nodiscard]] std::optional<Word> reference(const MemoryRouteFactV1& order,
      std::size_t index,Entry expected) const noexcept;
  // The gateway transmits the frozen reference, never a second strategy choice.
  [[nodiscard]] bool matches(const MemoryRouteFactV1& command,Word ref,
      const CounterParentAllocationV1* parents=nullptr) const noexcept;
  [[nodiscard]] std::optional<Entry> lookup(Word front,Word session,Word ref) const noexcept;
};

} // namespace gtrader::execution_projection
