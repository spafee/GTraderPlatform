#include <gtrader/runtime/simulated_etcd_gateway_txn_v1.hpp>

#include <cassert>
#include <optional>
#include <string>

using namespace gtrader::runtime;

int main() {
  std::string sent;
  EtcdGatewayTxnTransportV1 transport(
      [&](std::string_view path,std::string_view body) ->
          std::optional<std::string> {
        assert(path=="/v3/kv/txn");
        sent=body;
        return R"({"header":{"cluster_id":"5001","revision":"12"},"succeeded":true,"responses":[{"response_put":{"header":{"revision":"12"}}}]})";
      });
  const QuorumTxnRequestV1 request{
      {{QuorumTxnCompareV1::Target::Version,"key",0,{}}},
      {{QuorumTxnOpV1::Kind::Put,"key","value"}},
      {{QuorumTxnOpV1::Kind::Get,"key",{}}}};
  const auto reply=transport.transact(request);
  assert(reply && reply->cluster_id==5001 && reply->revision==12 &&
         reply->succeeded && reply->results.size()==1 &&
         reply->results[0].kind==QuorumTxnOpV1::Kind::Put);
  assert(sent.find("a2V5")!=std::string::npos &&
         sent.find("dmFsdWU=")!=std::string::npos);

  EtcdGatewayTxnTransportV1 empty_range(
      [](std::string_view path,std::string_view) ->
          std::optional<std::string> {
        assert(path=="/v3/kv/range");
        return R"({"header":{"cluster_id":"5001","revision":"12"}})";
      });
  const auto range=empty_range.range({"a","b",12,1});
  assert(range && range->count==0 && range->records.empty() &&
         range->revision==12);

  EtcdGatewayConfigV1 unsafe;
  unsafe.endpoint="http://example.com:2379";
  EtcdGatewayTxnTransportV1 rejected(unsafe);
  assert(!rejected.transact(request));
}
