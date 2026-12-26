#pragma once

#include <gtrader/execution_projection/cqg_protocol_v1.hpp>
#include <google/protobuf/dynamic_message.h>
#include <memory>
#include <string>
#include <vector>

namespace gtrader::execution_projection::counter {

// Optional cold-path reader. The caller owns the official descriptor pool
// and must keep it alive. Accept only a self-contained, single-query frame.
class CqgServerV1 {
  using Message=google::protobuf::Message;
  using Field=google::protobuf::FieldDescriptor;
  using Number=CqgProtocol::Number;
  using P=CqgProtocol;

  struct Record {
    const Message& m;
    const google::protobuf::Reflection* r=m.GetReflection();
    const Field* field(int n) const { return m.GetDescriptor()->FindFieldByNumber(n); }
    bool has(int n) const { return r->HasField(m,field(n)); }
    int size(int n) const { return r->FieldSize(m,field(n)); }
    Record child(int n,int index=0) const { return {r->GetRepeatedMessage(m,field(n),index)}; }
    Number first(int n) const { return r->GetRepeatedUInt32(m,field(n),0); }
    Number number(int n) const { return r->GetUInt32(m,field(n)); }
    int integer(int n) const { return r->GetInt32(m,field(n)); }
    double real(int n) const { return r->GetDouble(m,field(n)); }
    bool flag(int n) const { return r->GetBool(m,field(n)); }

    // Check names/types before using reflection. Do not silently discard
    // sibling updates, failed or cleared fields, or unknown wire fields.
    struct Spec { int n; const char* name; Field::Type type; bool repeated=false; };
    bool matches(std::initializer_list<Spec> spec) const {
      if (!r->GetUnknownFields(m).empty()) return false;
      std::vector<const Field*> present;
      r->ListFields(m,&present);
      for (auto f:present)
        if (std::none_of(spec.begin(),spec.end(),[&](auto s){ return s.n==f->number(); })) return false;
      for (auto s:spec) {
        auto f=field(s.n);
        if (!f || f->name()!=s.name || f->type()!=s.type || f->is_repeated()!=s.repeated) return false;
      }
      return true;
    }
  };

  google::protobuf::DynamicMessageFactory factory_;
  const Message* prototype_{};

  static std::optional<P::NativeFunds> funds(Record s,Request q) {
    if (!s.matches({{1,"subscription_ids",Field::TYPE_UINT32,true},{2,"is_snapshot",Field::TYPE_BOOL},
                    {3,"account_id",Field::TYPE_SINT32},{4,"currency",Field::TYPE_STRING},
                    {7,"position_margin",Field::TYPE_DOUBLE},{8,"purchasing_power",Field::TYPE_DOUBLE},
                    {15,"current_balance",Field::TYPE_DOUBLE},{31,"deleted",Field::TYPE_BOOL}}) ||
        s.size(1)!=1 || s.first(1)!=q.id || !s.flag(2) || s.integer(3)<=0 || !s.has(4) ||
        !s.has(8) || !s.has(15) || s.flag(31)) return {};
    P::NativeFunds f{Number(s.integer(3)),Id(s.r->GetString(s.m,s.field(4))),
                     s.real(15),s.real(8),{},true};
    if (s.has(7)) f.position_margin=s.real(7);
    return f;
  }

  static std::optional<P::NativePosition> position(Record s,Request q) {
    if (!s.matches({{1,"subscription_ids",Field::TYPE_UINT32,true},{2,"is_snapshot",Field::TYPE_BOOL},
                    {3,"account_id",Field::TYPE_SINT32},{4,"contract_id",Field::TYPE_UINT32},
                    {5,"is_short_open_position",Field::TYPE_BOOL},{6,"open_positions",Field::TYPE_MESSAGE,true}}) ||
        s.size(1)!=1 || s.first(1)!=q.id || !s.flag(2) || s.integer(3)<=0 || s.size(6)!=1) return {};
    auto p=s.child(6);
    if (!p.matches({{1,"id",Field::TYPE_SINT32},{3,"price_correct",Field::TYPE_DOUBLE},
                    {4,"trade_date",Field::TYPE_SINT64},{5,"statement_date",Field::TYPE_SINT64},
                    {7,"is_aggregated",Field::TYPE_BOOL},{9,"is_short",Field::TYPE_BOOL},
                    {10,"is_yesterday",Field::TYPE_BOOL},{12,"qty",Field::TYPE_MESSAGE},
                    {13,"position_execution_type",Field::TYPE_UINT32}}) ||
        !p.has(12) || p.number(13)!=0 || !std::isfinite(p.real(3))) return {};
    Record qty{p.r->GetMessage(p.m,p.field(12))};
    if (!qty.matches({{1,"significand",Field::TYPE_SINT64},{2,"exponent",Field::TYPE_SINT32}}) ||
        !qty.has(1)) return {};
    P::NativePosition row{Number(s.integer(3)),s.number(4),Id(std::to_string(p.integer(1))),
                          {qty.r->GetInt64(qty.m,qty.field(1)),qty.integer(2)},p.flag(9),{}};
    if (p.has(10)) row.is_yesterday=p.flag(10);
    return row;
  }
public:
  struct Snapshot {
    std::variant<P::NativeFunds,P::NativePosition> row;
    Page end;
  };

  explicit CqgServerV1(const google::protobuf::DescriptorPool& pool):factory_(&pool) {
    auto major=pool.FindEnumValueByName("WebAPI_2.PROTOCOL_VERSION_MAJOR");
    auto minor=pool.FindEnumValueByName("WebAPI_2.PROTOCOL_VERSION_MINOR");
    auto type=pool.FindMessageTypeByName("WebAPI_2.ServerMsg");
    if (major && major->number()==2 && minor && minor->number()==303 && type)
      prototype_=factory_.GetPrototype(type);
  }

  std::optional<Snapshot> decode(const P& protocol,const Binding& b,Request q,
                                 U source_connection,Text bytes) const {
    if (!prototype_ || bytes.empty() || bytes.size()>16384 || !source_connection ||
        q.connection!=source_connection || (q.kind!=Query::Funds && q.kind!=Query::Position)) return {};
    std::unique_ptr<Message> msg(prototype_->New());
    // Proto2 merges repeated occurrences of singular fields. Reject the
    // resulting wire-size change, without requiring any field ordering.
    if (!msg->ParseFromArray(bytes.data(),static_cast<int>(bytes.size())) ||
        msg->ByteSizeLong()!=bytes.size()) return {};
    Record frame{*msg};
    const bool cash=q.kind==Query::Funds;
    const int field=cash ? 24 : 6;
    if (!frame.matches({{4,"trade_snapshot_completions",Field::TYPE_MESSAGE,true},
                        {6,"position_statuses",Field::TYPE_MESSAGE,true},
                        {24,"account_summary_statuses",Field::TYPE_MESSAGE,true}}) ||
        frame.size(4)!=1 || frame.size(field)!=1 || frame.size(cash ? 6 : 24)) return {};
    const auto complete=frame.child(4);
    if (!complete.matches({{1,"subscription_id",Field::TYPE_UINT32},
                           {2,"subscription_scopes",Field::TYPE_UINT32,true}}) || complete.size(2)!=1) return {};
    const Number scopes[]={complete.first(2)};
    auto end=P::snapshot_end(q,complete.number(1),scopes);
    if (!end) return {};
    auto checked=[&](auto row)->std::optional<Snapshot> {
      if (!row || !protocol.decode(b,*row)) return {};
      return Snapshot{*row,*end};
    };
    auto status=frame.child(field);
    return cash ? checked(funds(status,q)) : checked(position(status,q));
  }
};
}
