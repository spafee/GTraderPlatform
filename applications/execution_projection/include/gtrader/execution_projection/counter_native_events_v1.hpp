#pragma once

#include <gtrader/execution_projection/counter_model_v1.hpp>
#include <gtrader/runtime/fixed_index_v1.hpp>
#include <vector>

namespace gtrader::execution_projection::counter {

// request_id is the platform's original Submit or CancelRequest event.
// native_id is a transport request/session ID; zero means an immediate
// failure before an ID was assigned. An error never proves cancellation.
struct NativeActionError {
  Vendor vendor{};
  Scope scope{};
  U connection{};
  Id account,reference;
  MemoryRouteKindV1 kind{};
  U request_id{};
  int error{};
  U native_id{};
  bool operator==(const NativeActionError&) const=default;
};

// Value retained alongside a successful request. No pointers into SDK
// buffers. Capture before issuing the next request on the same protocol.
struct NativeActionRequest {
  Vendor vendor{};
  Scope scope{};
  Id account,reference,system;
  MemoryRouteKindV1 kind{};
  U request_id{},native_id{};
  char server{};
  int front{},session{};
  Side side{};
  Offset offset{};
  U lots{};
  Amount limit_ticks{};

  static NativeActionRequest issued(const Binding& b,const Fact& f,Id ref,Offset offset,
                                    Id system={},char server=0,int front=0,int session=0,U id=0) {
    return {b.vendor,b.scope,b.investor,ref,system,f.kind,f.event_id,id,server,front,session,
            f.plan.side,offset,f.plan.lots,f.plan.limit_price_ticks};
  }
  std::optional<NativeActionError> failure(U connection,int code) const {
    if (!connection || !code || !request_id || !account || !reference ||
        (kind!=MemoryRouteKindV1::Submit && kind!=MemoryRouteKindV1::CancelRequest)) return {};
    return NativeActionError{vendor,scope,connection,account,reference,kind,request_id,code,native_id};
  }
};

// One offline driver, immutable binding and connection. Never recycle an ID
// within a session. A conflicting native ID poisons correlation instead of
// assigning a delayed response to the first or most recent request.
class NativeActionMapV1 {
  const Binding binding_;
  const U connection_;
  const bool valid_;
  runtime::FixedIndexV1<1> native_,platform_;
  std::vector<NativeActionRequest> records_;
public:
  NativeActionMapV1(const Binding& b,U connection,std::size_t capacity)
      :binding_(b),connection_(connection),valid_(connection && b.valid()),
       native_(capacity),platform_(capacity) { records_.reserve(capacity); }
  const Binding& binding() const { return binding_; }
  bool record(U connection,U native_id,const NativeActionRequest& r) {
    if (!valid_ || connection!=connection_ || r.scope!=binding_.scope ||
        r.vendor!=binding_.vendor || r.account!=binding_.investor ||
        !r.reference || !r.request_id || !native_id || native_id>UINT32_MAX ||
        (r.native_id && r.native_id!=native_id) ||
        (r.kind!=MemoryRouteKindV1::Submit && r.kind!=MemoryRouteKindV1::CancelRequest) ||
        (r.kind==MemoryRouteKindV1::CancelRequest)!=bool(r.system)) return false;
    const auto i=records_.size();
    if (const auto conflict=native_.find({native_id})) {
      records_[*conflict].native_id=0;
      return false;
    }
    if (platform_.find({r.request_id}) || i>=native_.capacity() || !native_.insert({native_id},i) ||
        !platform_.insert({r.request_id},i)) return false;
    records_.push_back(r);
    records_.back().native_id=native_id;
    return true;
  }
  const NativeActionRequest* find(U connection,U native_id) const {
    if (!valid_ || connection!=connection_) return nullptr;
    const auto i=native_.find({native_id});
    return i && records_[*i].native_id==native_id ? &records_[*i] : nullptr;
  }
};
}
