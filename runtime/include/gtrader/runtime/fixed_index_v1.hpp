#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace gtrader::runtime {

// Append-only, single-owner map from a complete tuple of words to a slot.
// Storage is reserved at construction. The caller-supplied first key
// can be unrelated to generated IDs. Starting at the second key, a run
// with equal leading words uses direct addressing. The default step is one.
// Strided indexes allow varying leading words and infer a positive step
// from the final words of keys two and three. The first
// break freezes the range. Later keys use a disjoint AVL tree, so switching
// modes never rebuilds the prefix. AVL rotations change only index links,
// never the caller's slots. Lookup and insertion are worst-case logarithmic
// even for ordered or adversarial keys. No key or value is a sentinel.
template<std::size_t Words,bool Strided=false> class FixedIndexV1 {
  static_assert(Words>0);
public:
  using Key=std::array<std::uint64_t,Words>;

  explicit FixedIndexV1(std::size_t capacity=0):nodes_(capacity) {}
  FixedIndexV1(const FixedIndexV1&)=default;
  // The root and size belong to the storage. Leave a moved-from owner with
  // a valid zero-capacity index, even when a partially filled book is moved.
  FixedIndexV1(FixedIndexV1&& other) noexcept { swap(*this,other); }
  FixedIndexV1& operator=(FixedIndexV1 other) noexcept {
    swap(*this,other);
    return *this;
  }
  friend void swap(FixedIndexV1& a,FixedIndexV1& b) noexcept {
    a.nodes_.swap(b.nodes_);
    std::swap(a.root_,b.root_);
    std::swap(a.used_,b.used_);
    std::swap(a.dense_,b.dense_);
  }

  // Maximum representable node count, before attempting any allocation.
  [[nodiscard]] static std::size_t max_capacity() noexcept { return std::vector<Node>{}.max_size(); }
  [[nodiscard]] std::size_t capacity() const noexcept { return nodes_.size(); }
  [[nodiscard]] std::size_t size() const noexcept { return used_; }

  // Single-owner idle hint. Touch a preallocated node without changing it.
  void warm_next() noexcept {
    if (size()==capacity()) return;
    const auto touch=[&](std::size_t i) {
      (void)*static_cast<const volatile std::uint64_t*>(&nodes_[i].key.back());
    };
    if (dense_) touch(0);
    if (dense_>1) touch(1);
    if constexpr (Strided) if (dense_>2) touch(2);
    if (dense_>2) touch(dense_-1);
    touch(used_);
    (void)*static_cast<volatile int*>(&nodes_[used_].height);
  }

  [[nodiscard]] std::optional<std::size_t> find(const Key& key) const noexcept {
    if (const auto slot=direct(key)) return nodes_[*slot].value;
    auto at=root_;
    while (at!=none) {
      const auto& node=nodes_[at];
      if (key==node.key) return node.value;
      at=key<node.key ? node.left : node.right;
    }
    return std::nullopt;
  }

  // For a lookup immediately following insertion, even when interleaved
  // sequences have left the dense prefix. Rotations never move the nodes.
  [[nodiscard]] std::optional<std::size_t> find_recent(const Key& key) const noexcept {
    if (used_ && nodes_[used_-1].key==key) return nodes_[used_-1].value;
    return find(key);
  }

  // A duplicate keeps its original slot. A full index never evicts evidence.
  [[nodiscard]] bool insert(const Key& key,std::size_t value) noexcept {
    return insert_if(key,value,[]() noexcept { return true; });
  }

  // Single-owner commit hook. Called exactly once for a vacant slot, never
  // for a duplicate or a full index. It must not reenter this index.
  template<class Commit>
  [[nodiscard]] bool insert_if(const Key& key,std::size_t value,Commit commit) noexcept {
    static_assert(noexcept(commit()));
    if (size()==capacity() || direct(key)) return false;
    const auto before=size();
    if (before<2 || (before==dense_ && key.back()>nodes_[before-1].key.back() &&
        ((Strided && before==2) || key.back()-nodes_[before-1].key.back()==step()) &&
        (Strided || std::equal(key.begin(),key.end()-1,nodes_[before-1].key.begin())))) {
      if (!commit()) return false;
      nodes_[used_++]={key,value};
      ++dense_;
    } else {
      root_=add(root_,key,value,commit);
    }
    return size()!=before;
  }

private:
  static constexpr std::size_t none=SIZE_MAX;
  struct Node {
    Key key{};
    std::size_t value{},left{none},right{none};
    int height{1};
  };
  std::vector<Node> nodes_;
  std::size_t root_{none},used_{},dense_{};

  std::uint64_t step() const noexcept {
    // Both endpoints are immutable. A third direct key is admitted only
    // after a strict increase, so the divisor cannot be zero.
    if constexpr (Strided)
      if (dense_>2) return nodes_[2].key.back()-nodes_[1].key.back();
    return 1;
  }

  std::optional<std::size_t> direct(const Key& key) const noexcept {
    if (!dense_) return std::nullopt;
    if (nodes_[0].key==key) return 0;
    if (dense_<2 || key.back()<nodes_[1].key.back()) return std::nullopt;
    auto distance=key.back()-nodes_[1].key.back();
    if constexpr (Strided) {
      if (key.back()>nodes_[dense_-1].key.back()) return std::nullopt;
      const auto stride=step();
      if (stride!=1) distance/=stride;
    }
    // A quotient only selects a candidate. Compare the entire original
    // key, including any remainder, before using that slot.
    if (distance<dense_-1 && nodes_[1+distance].key==key) return 1+distance;
    return std::nullopt;
  }

  int height(std::size_t at) const noexcept {
    return at==none ? 0 : nodes_[at].height;
  }
  void update(std::size_t at) noexcept {
    auto& n=nodes_[at];
    n.height=1+std::max(height(n.left),height(n.right));
  }
  std::size_t left_rotate(std::size_t at) noexcept {
    const auto pivot=nodes_[at].right;
    nodes_[at].right=nodes_[pivot].left;
    nodes_[pivot].left=at;
    update(at);
    update(pivot);
    return pivot;
  }
  std::size_t right_rotate(std::size_t at) noexcept {
    const auto pivot=nodes_[at].left;
    nodes_[at].left=nodes_[pivot].right;
    nodes_[pivot].right=at;
    update(at);
    update(pivot);
    return pivot;
  }

  template<class Commit>
  std::size_t add(std::size_t at,const Key& key,std::size_t value,Commit& commit) noexcept {
    if (at==none) {
      if (!commit()) return none;
      const auto slot=size();
      nodes_[used_++]={key,value};
      return slot;
    }
    auto& n=nodes_[at];
    if (key==n.key) return at;
    if (key<n.key) n.left=add(n.left,key,value,commit);
    else n.right=add(n.right,key,value,commit);
    update(at);
    const int balance=height(n.left)-height(n.right);
    if (balance>1) {
      if (key>nodes_[n.left].key) n.left=left_rotate(n.left);
      return right_rotate(at);
    }
    if (balance<-1) {
      if (key<nodes_[n.right].key) n.right=right_rotate(n.right);
      return left_rotate(at);
    }
    return at;
  }
};

} // namespace gtrader::runtime
