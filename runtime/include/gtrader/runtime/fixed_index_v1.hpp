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
// Storage is fixed at construction. AVL rotations change only index links,
// never the caller's slots. Lookup and insertion are worst-case logarithmic
// even for ordered or adversarial keys. No key or value is a sentinel.
template<std::size_t Words> class FixedIndexV1 {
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
  }

  [[nodiscard]] std::size_t capacity() const noexcept { return nodes_.size(); }
  [[nodiscard]] std::size_t size() const noexcept { return used_; }

  [[nodiscard]] std::optional<std::size_t> find(const Key& key) const noexcept {
    auto at=root_;
    while (at!=none) {
      const auto& node=nodes_[at];
      if (key==node.key) return node.value;
      at=key<node.key ? node.left : node.right;
    }
    return std::nullopt;
  }

  // A duplicate keeps its original slot. A full index never evicts evidence.
  [[nodiscard]] bool insert(const Key& key,std::size_t value) noexcept {
    if (used_==capacity()) return false;
    const auto before=used_;
    root_=add(root_,key,value);
    return used_!=before;
  }

private:
  static constexpr std::size_t none=SIZE_MAX;
  struct Node {
    Key key{};
    std::size_t value{},left{none},right{none};
    int height{1};
  };
  std::vector<Node> nodes_;
  std::size_t root_{none},used_{};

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

  std::size_t add(std::size_t at,const Key& key,std::size_t value) noexcept {
    if (at==none) {
      const auto slot=used_++;
      nodes_[slot]={key,value};
      return slot;
    }
    auto& n=nodes_[at];
    if (key==n.key) return at;
    if (key<n.key) n.left=add(n.left,key,value);
    else n.right=add(n.right,key,value);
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
