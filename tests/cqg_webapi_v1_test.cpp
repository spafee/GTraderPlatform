#ifdef NDEBUG
#undef NDEBUG
#endif
#include "cqg_protocol_fixture_v1.hpp"
#include <gtrader/execution_projection/cqg_server_v1.hpp>
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/dynamic_message.h>
#include <google/protobuf/text_format.h>
#include <google/protobuf/util/message_differencer.h>
#include <fstream>
#include <memory>

using namespace gtrader::execution_projection::counter;
using Fixture=CqgFixture;
namespace cqg_pb=google::protobuf;

// Independent verification against CQG's descriptor, without vendoring
// protocol files or linking a vendor client. Parse expected values by
// field name and compare all fields, including any unexpected wire data.
int main(int argc,char** argv) {
  assert(argc==2);
  std::ifstream in(argv[1],std::ios::binary);
  cqg_pb::FileDescriptorSet schema;
  assert(schema.ParseFromIstream(&in));
  cqg_pb::DescriptorPool pool;
  for (const auto& file:schema.file()) assert(pool.BuildFile(file));
  // The wire format uses uint32 for several enum and field references.
  // Parsing alone would accept arbitrary values there.
  auto value=[&](const char* name,int expected) {
    auto v=pool.FindEnumValueByName(name);
    assert(v && v->number()==expected);
  };
  value("WebAPI_2.PROTOCOL_VERSION_MAJOR",2);
  value("WebAPI_2.PROTOCOL_VERSION_MINOR",303);
  value("market_data_2.MarketDataSubscription.LEVEL_TRADES_BBA_VOLUMES",3);
  value("trade_routing_2.TradeSubscription.SUBSCRIPTION_SCOPE_ORDERS",1);
  value("trade_routing_2.TradeSubscription.SUBSCRIPTION_SCOPE_POSITIONS",2);
  value("trade_routing_2.TradeSubscription.SUBSCRIPTION_SCOPE_ACCOUNT_SUMMARY",4);
  value("order_2.Order.ORDER_TYPE_LMT",2);
  value("order_2.Order.DURATION_DAY",1);
  value("order_2.Order.OPEN_CLOSE_INSTRUCTION_OPEN",1);
  value("shared_1.TransactionStatus.IN_MODIFY",8);
  value("shared_1.TransactionStatus.ACK_MODIFY",9);
  value("shared_1.TransactionStatus.REJECT_MODIFY",10);
  value("shared_1.TransactionStatus.FILL",11);
  value("shared_1.OrderStatus.IN_TRANSIT",1);
  value("shared_1.OrderStatus.REJECTED",2);
  value("shared_1.OrderStatus.WORKING",3);
  value("shared_1.OrderStatus.IN_CANCEL",5);
  value("shared_1.OrderStatus.IN_MODIFY",6);
  value("shared_1.OrderStatus.CANCELLED",7);
  value("shared_1.OrderStatus.FILLED",8);
  auto summary=pool.FindMessageTypeByName("trade_routing_2.AccountSummaryStatus");
  assert(summary);
  auto field=[](const cqg_pb::Descriptor* message,const char* name) {
    auto f=message->FindFieldByName(name);
    assert(f);
    return f;
  };
  assert(field(summary,"position_margin")->number()==7 &&
         field(summary,"purchasing_power")->number()==8 &&
         field(summary,"current_balance")->number()==15);
  auto type=pool.FindMessageTypeByName("WebAPI_2.ClientMsg");
  assert(type);
  cqg_pb::DynamicMessageFactory factory(&pool);
  auto proto=factory.GetPrototype(type);
  assert(proto);
  const auto b=Fixture::binding();
  CqgProtocol p;
  assert(p.login(b,Fixture::login()));
  auto check=[&](const char* expected) {
    std::unique_ptr<cqg_pb::Message> actual(proto->New()),want(proto->New());
    const auto bytes=p.outgoing.data();
    assert(!bytes.empty() && actual->ParseFromArray(bytes.data(),static_cast<int>(bytes.size())));
    assert(cqg_pb::TextFormat::ParseFromString(expected,want.get()));
    assert(cqg_pb::util::MessageDifferencer::Equals(*want,*actual));
  };
  assert(p.request(b,{Query::Instrument,11,1}));
  check(R"(information_requests { id:1 subscribe:true
    symbol_resolution_request { symbol:"F.US.EPZ24" preferred_types:"F" } })");
  assert(p.request(b,{Query::Funds,11,2}));
  check(R"(trade_subscriptions { id:2 subscription_scopes:4 publication_type:1 account_ids:17
    subscribe:true account_summary_parameters { requested_fields:[7,8,15] } })");
  assert(p.request(b,{Query::Position,11,3}));
  check(R"(trade_subscriptions { id:3 subscription_scopes:2 publication_type:1 account_ids:17 subscribe:true })");
  assert(p.request(b,{Query::Order,11,4}));
  check(R"(trade_subscriptions { id:4 subscription_scopes:1 publication_type:1 account_ids:17 subscribe:true })");
  assert(p.request(b,{Query::Trade,11,5}));
  check(R"(trade_subscriptions { id:5 subscription_scopes:1 publication_type:1 account_ids:17 subscribe:true })");
  assert(p.subscription(b,true));
  check(R"(market_data_subscriptions { contract_id:42 level:3 })");
  assert(p.subscription(b,false));
  check(R"(market_data_subscriptions { contract_id:42 level:0 })");
  assert(p.insert(b,Fixture::command()));
  check(R"(order_requests { request_id:1 is_automated:true new_order { order {
    account_id:17 contract_id:42 cl_order_id:"000001" order_type:2 duration:1 side:1
    scaled_limit_price:2500 when_utc_timestamp { seconds:1732800600 }
    open_close_instruction:1 qty { significand:4 } } } })");
  auto row=p.decode(b,Fixture::order("000001","1001",State::Working,0));
  assert(row && p.amend(b,{{7,902,9},*row,301,1,3,99,Id("000002")}));
  check(R"(order_requests { request_id:2 is_automated:true modify_order {
    order_id:"1001" account_id:17 orig_cl_order_id:"000001" cl_order_id:"000002"
    scaled_limit_price:2475 when_utc_timestamp { seconds:1732800600 }
    qty { significand:3 } } })");
  auto modified=Fixture::order("000002","1001",State::Working,0);
  modified.orig_cl_order_id=Id("000001");
  modified.order_id=Id("2001");
  modified.qty={3,0};
  modified.scaled_limit_price=2475;
  auto changed_order=p.decode(b,modified);
  assert(changed_order && changed_order->system==Id("1001") &&
         changed_order->native_system==Id("2001"));
  assert(p.amend(b,{{7,902,9},*changed_order,302,2,3,101,Id("000003")}));
  check(R"(order_requests { request_id:3 is_automated:true modify_order {
    order_id:"2001" account_id:17 orig_cl_order_id:"000002" cl_order_id:"000003"
    scaled_limit_price:2525 when_utc_timestamp { seconds:1732800600 } } })");
  // Simulate a rejection of the second change. Cancel the last accepted version.
  assert(p.withdraw(b,Fixture::cancellation(),*changed_order));
  check(R"(order_requests { request_id:4 is_automated:true cancel_order {
    order_id:"2001" account_id:17 orig_cl_order_id:"000002" cl_order_id:"C-000002"
    when_utc_timestamp { seconds:1732800600 } } })");

  // Independent synthetic ServerMsg. Consume a complete account status
  // before handling completion from the very same frame.
  const auto server_type=pool.FindMessageTypeByName("WebAPI_2.ServerMsg");
  assert(server_type);
  const auto server=factory.GetPrototype(server_type);
  assert(server);
  auto encode=[&](const std::string& text) {
    std::unique_ptr<cqg_pb::Message> sample(server->New());
    assert(cqg_pb::TextFormat::ParseFromString(text,sample.get()) && sample->IsInitialized());
    return sample->SerializeAsString();
  };
  const std::string status=R"(account_summary_statuses {
      subscription_ids:2 is_snapshot:true account_id:17 currency:"USD"
      current_balance:1000 purchasing_power:900 position_margin:100 })";
  const std::string finish="trade_snapshot_completions { subscription_id:2 subscription_scopes:4 }";
  const auto bytes=encode(status+finish);
  const Request funds{Query::Funds,11,2},positions{Query::Position,11,3};
  CqgServerV1 reader(pool);
  auto parse=[&](Text packet){return reader.decode(p,b,funds,11,packet);};
  auto snapshot=parse(bytes);
  assert(snapshot && snapshot->end.request==funds && snapshot->end.last && !snapshot->end.error);
  auto cash=p.decode(b,std::get<CqgProtocol::NativeFunds>(snapshot->row));
  assert(cash && cash->balance==100000 && cash->margin==10000 &&
         cash->purchasing_power==90000 && !cash->available);
  const auto changed=[&](std::string text,Text from,Text to) {
    auto at=text.find(from);
    assert(at!=std::string::npos);
    text.replace(at,from.size(),to);
    return encode(text);
  };
  auto no_margin=parse(changed(status+finish,"position_margin:100",""));
  assert(no_margin && !std::get<CqgProtocol::NativeFunds>(no_margin->row).position_margin);
  assert(!parse({}) && !parse(std::string(16385,'x')) && !parse(Text(bytes).substr(0,bytes.size()-1)));
  // A second account_id would silently replace its predecessor under
  // standard protobuf merge semantics. No ambiguous account is accepted.
  auto duplicate=bytes;
  const auto header=duplicate.find("\xc2\x01"); // field 24, length-delimited
  assert(header!=std::string::npos && header+3<duplicate.size() &&
         static_cast<unsigned char>(duplicate[header+2])<126);
  duplicate[header+2]+=2;
  duplicate.insert(header+3,"\x18\x24"); // field 3, sint32 account 18
  assert(!parse(duplicate));
  assert(!parse(bytes+"\xa0\x1f\x01")); // unrelated unknown tag 500
  assert(!parse(encode(status)) && !parse(encode(finish)) && !parse(encode(status+finish+finish)));
  assert(!parse(encode(status+status+finish)) && !parse(encode(status+finish+"ping { ping_utc_time:1 }")));
  assert(!reader.decode(p,b,funds,12,bytes) && !reader.decode(p,b,positions,11,bytes));
  assert(!reader.decode(CqgProtocol{},b,funds,11,bytes));
  cqg_pb::DescriptorPool missing;
  assert(!CqgServerV1(missing).decode(p,b,funds,11,bytes));
  for (const auto& field:{"current_balance:1000","purchasing_power:900","is_snapshot:true",
                         "account_id:17","subscription_ids:2"})
    assert(!parse(changed(status+finish,field,"")));
  for (const auto& field:{"failed_fields:8","cleared_fields:15","deleted:true","subscription_ids:3"})
    assert(!parse(changed(status+finish,"position_margin:100",field)));
  assert(!parse(changed(status+finish,"subscription_id:2","subscription_id:3")));
  assert(!parse(changed(status+finish,"subscription_scopes:4","subscription_scopes:1")));
  assert(!parse(changed(status+finish,"subscription_ids:2","subscription_ids:3")));
  assert(!parse(changed(status+finish,"account_id:17","account_id:18")));
  assert(!parse(changed(status+finish,"USD","EUR")));
  assert(!parse(changed(status+finish,"purchasing_power:900","purchasing_power:nan")));

  const std::string position=R"(position_statuses {
    account_id:17 contract_id:42 subscription_ids:3 is_snapshot:true is_short_open_position:true
    open_positions { id:12 qty { significand:20 exponent:-1 } price_correct:24.75
      trade_date:0 statement_date:0 is_aggregated:false is_short:true is_yesterday:false }}
    trade_snapshot_completions { subscription_id:3 subscription_scopes:2 })";
  auto detail=[&](Text packet){return reader.decode(p,b,positions,11,packet);};
  auto frame=detail(encode(position));
  assert(frame && frame->end.request==positions && frame->end.last);
  auto open=p.decode(b,std::get<CqgProtocol::NativePosition>(frame->row));
  assert(open && open->direction==Direction::Short && open->lots==2 && open->today==2 &&
         open->detail.view()=="12");
  auto undated=detail(changed(position,"is_yesterday:false",""));
  assert(undated && !std::get<CqgProtocol::NativePosition>(undated->row).is_yesterday);
  assert(!detail(changed(position,"contract_id:42","contract_id:41")));
  assert(!detail(changed(position,"significand:20","significand:0")));
  assert(!detail(changed(position,"significand:20","significand:15")));
  assert(!detail(changed(position,"is_yesterday:false","position_execution_type:1")));
  assert(!detail(changed(position,"subscription_scopes:2","subscription_scopes:[2,4]")));
}
