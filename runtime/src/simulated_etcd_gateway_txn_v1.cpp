#include <gtrader/runtime/simulated_etcd_gateway_txn_v1.hpp>

#include <nlohmann/json.hpp>
#include <curl/curl.h>

#include <charconv>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unistd.h>

namespace gtrader::runtime {
namespace {
using Json=nlohmann::json;
using Kind=QuorumTxnOpV1::Kind;

bool valid_endpoint(const EtcdGatewayConfigV1& config) {
  const auto& url=config.endpoint;
  const bool secure=url.rfind("https://",0)==0;
  const bool loopback=config.allow_insecure_loopback &&
      (url.rfind("http://127.0.0.1:",0)==0 ||
       url.rfind("http://localhost:",0)==0 ||
       url.rfind("http://[::1]:",0)==0);
  if (!secure && !loopback) return false;
  const auto host=url.substr(secure ? 8 : 7);
  if (host.empty() || host.find_first_of("/@?# \r\n\t")!=std::string::npos ||
      config.timeout_ms<100 || config.timeout_ms>30000 ||
      config.auth_token.size()>4096 ||
      config.auth_token.find_first_of("\r\n")!=std::string::npos)
    return false;
  if (config.client_cert_path.empty()!=config.client_key_path.empty())
    return false;
  return true;
}

std::size_t receive_bytes(char* data,std::size_t size,std::size_t count,
                          void* context) {
  auto& body=*static_cast<std::string*>(context);
  if (size && count>1048576/size) return 0;
  const auto bytes=size*count;
  if (bytes>1048576-body.size()) return 0;
  body.append(data,bytes);
  return bytes;
}

struct LoopbackConnection {
  std::mutex mutex;
  const pid_t owner{::getpid()};
  std::unique_ptr<CURL,decltype(&curl_easy_cleanup)> handle{nullptr,curl_easy_cleanup};
};

std::optional<std::string> post_curl(const EtcdGatewayConfigV1& config,
                                     LoopbackConnection* connection,
                                     std::string_view path,
                                     std::string_view request) {
  if (!valid_endpoint(config) || request.size()>65536) return std::nullopt;
  if (path!="/v3/kv/txn" && path!="/v3/kv/range") return std::nullopt;
  static std::once_flag initialized;
  static bool ready{};
  std::call_once(initialized,[] { ready=curl_global_init(CURL_GLOBAL_ALL)==CURLE_OK; });
  if (!ready) return std::nullopt;
  using Handle=std::unique_ptr<CURL,decltype(&curl_easy_cleanup)>;
  Handle local(nullptr,curl_easy_cleanup);
  std::unique_lock<std::mutex> lock;
  if (connection) {
    if (connection->owner!=::getpid()) return std::nullopt;
    lock=std::unique_lock(connection->mutex);
  }
  auto& handle=connection ? connection->handle : local;
  if (!handle) handle.reset(curl_easy_init());
  if (!handle) return std::nullopt;
  const auto url=config.endpoint+std::string(path);
  curl_slist* raw_headers=curl_slist_append(nullptr,"Content-Type: application/json");
  if (!raw_headers) return std::nullopt;
  using Headers=std::unique_ptr<curl_slist,decltype(&curl_slist_free_all)>;
  Headers headers(raw_headers,curl_slist_free_all);
  if (!config.auth_token.empty()) {
    const auto auth="Authorization: "+config.auth_token;
    raw_headers=curl_slist_append(headers.get(),auth.c_str());
    if (!raw_headers) return std::nullopt;
    headers.release();
    headers.reset(raw_headers);
  }
  std::string response;
  // Clear all per-request pointers before their owners go away. Reset
  // preserves the connection cache, never a response or an authority grant.
  struct Reset {
    CURL* handle;
    ~Reset() { curl_easy_reset(handle); }
  } reset{handle.get()};
  bool okay=true;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_URL,url.c_str())==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_HTTPHEADER,headers.get())==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_POST,1L)==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_POSTFIELDS,request.data())==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_POSTFIELDSIZE_LARGE,
                           static_cast<curl_off_t>(request.size()))==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_WRITEFUNCTION,
                           receive_bytes)==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_WRITEDATA,&response)==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_CONNECTTIMEOUT_MS,
                           config.timeout_ms)==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_TIMEOUT_MS,
                           config.timeout_ms)==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_NOSIGNAL,1L)==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_FOLLOWLOCATION,0L)==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_PROXY,"")==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_SSL_VERIFYPEER,1L)==CURLE_OK;
  okay &= curl_easy_setopt(handle.get(),CURLOPT_SSL_VERIFYHOST,2L)==CURLE_OK;
  if (!config.ca_bundle_path.empty())
    okay &= curl_easy_setopt(handle.get(),CURLOPT_CAINFO,
                             config.ca_bundle_path.c_str())==CURLE_OK;
  if (!config.client_cert_path.empty()) {
    okay &= curl_easy_setopt(handle.get(),CURLOPT_SSLCERT,
                             config.client_cert_path.c_str())==CURLE_OK;
    okay &= curl_easy_setopt(handle.get(),CURLOPT_SSLKEY,
                             config.client_key_path.c_str())==CURLE_OK;
  }
  if (!okay || curl_easy_perform(handle.get())!=CURLE_OK) return std::nullopt;
  long status{};
  if (curl_easy_getinfo(handle.get(),CURLINFO_RESPONSE_CODE,&status)!=CURLE_OK ||
      status!=200) return std::nullopt;
  return response;
}

std::string base64(std::string_view bytes) {
  constexpr std::string_view alphabet=
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((bytes.size()+2)/3*4);
  for (std::size_t i=0;i<bytes.size();i+=3) {
    const auto a=static_cast<unsigned char>(bytes[i]);
    const auto b=i+1<bytes.size() ?
        static_cast<unsigned char>(bytes[i+1]) : 0U;
    const auto c=i+2<bytes.size() ?
        static_cast<unsigned char>(bytes[i+2]) : 0U;
    out.push_back(alphabet[a>>2]);
    out.push_back(alphabet[((a&3U)<<4)|(b>>4)]);
    out.push_back(i+1<bytes.size() ? alphabet[((b&15U)<<2)|(c>>6)] : '=');
    out.push_back(i+2<bytes.size() ? alphabet[c&63U] : '=');
  }
  return out;
}

std::optional<std::string> unbase64(std::string_view input) {
  constexpr std::string_view alphabet=
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (input.size()%4) return std::nullopt;
  std::string out;
  out.reserve(input.size()/4*3);
  for (std::size_t i=0;i<input.size();i+=4) {
    const bool last=i+4==input.size();
    const auto a=alphabet.find(input[i]),b=alphabet.find(input[i+1]);
    const bool pad2=input[i+2]=='=',pad3=input[i+3]=='=';
    const auto c=pad2 ? 0 : alphabet.find(input[i+2]);
    const auto d=pad3 ? 0 : alphabet.find(input[i+3]);
    if (a==std::string_view::npos || b==std::string_view::npos ||
        c==std::string_view::npos || d==std::string_view::npos ||
        (pad2 && !pad3) || (!last && (pad2 || pad3)) ||
        (pad2 && (b&15U)) || (pad3 && !pad2 && (c&3U)))
      return std::nullopt;
    out.push_back(static_cast<char>((a<<2)|(b>>4)));
    if (!pad2) out.push_back(static_cast<char>((b<<4)|(c>>2)));
    if (!pad3) out.push_back(static_cast<char>((c<<6)|d));
  }
  return out;
}

std::optional<std::uint64_t> decimal(const Json& value) {
  if (!value.is_string()) return std::nullopt;
  const auto& text=value.get_ref<const std::string&>();
  if (text.empty() || (text.size()>1 && text[0]=='0')) return std::nullopt;
  std::uint64_t number{};
  const auto result=std::from_chars(text.data(),text.data()+text.size(),number);
  if (result.ec!=std::errc{} || result.ptr!=text.data()+text.size())
    return std::nullopt;
  return number;
}

std::optional<std::uint64_t> decimal_field(const Json& object,
                                            const char* name) {
  if (!object.is_object() || !object.contains(name)) return std::nullopt;
  return decimal(object.at(name));
}

std::optional<QuorumTxnRecordV1> record(const Json& value) {
  if (!value.is_object() || !value.contains("key") ||
      !value.at("key").is_string()) return std::nullopt;
  const auto key=unbase64(value.at("key").get_ref<const std::string&>());
  const auto version=decimal_field(value,"version");
  const auto created=decimal_field(value,"create_revision");
  const auto modified=decimal_field(value,"mod_revision");
  if (!key || key->empty() || !version || !*version || !created ||
      !*created || !modified || *modified<*created) return std::nullopt;
  std::string decoded_value;
  if (value.contains("value")) {
    if (!value.at("value").is_string()) return std::nullopt;
    const auto decoded=unbase64(value.at("value").get_ref<const std::string&>());
    if (!decoded) return std::nullopt;
    decoded_value=*decoded;
  }
  return QuorumTxnRecordV1{*key,std::move(decoded_value),*version,
                           *created,*modified};
}

Json operation(const QuorumTxnOpV1& op) {
  if (op.kind==Kind::Put)
    return Json{{"requestPut",{{"key",base64(op.key)},
                                {"value",base64(op.value)}}}};
  return Json{{"requestRange",{{"key",base64(op.key)}}}};
}

Json compare(const QuorumTxnCompareV1& compare) {
  Json result{{"key",base64(compare.key)},{"result","EQUAL"}};
  if (compare.target==QuorumTxnCompareV1::Target::Version) {
    result["target"]="VERSION";
    result["version"]=std::to_string(compare.number);
  } else if (compare.target==QuorumTxnCompareV1::Target::CreateRevision) {
    result["target"]="CREATE";
    result["createRevision"]=std::to_string(compare.number);
  } else {
    result["target"]="VALUE";
    result["value"]=base64(compare.value);
  }
  return result;
}
} // namespace

EtcdGatewayTxnTransportV1::EtcdGatewayTxnTransportV1(
    EtcdGatewayConfigV1 config)
{
  std::shared_ptr<LoopbackConnection> connection;
  if (config.reuse_loopback_connection && config.allow_insecure_loopback &&
      config.endpoint.starts_with("http://127.0.0.1:"))
    connection=std::make_shared<LoopbackConnection>();
  post_=[config=std::move(config),connection=std::move(connection)](
      std::string_view path,std::string_view body) {
    return post_curl(config,connection.get(),path,body);
  };
}

std::optional<QuorumTxnReplyV1> EtcdGatewayTxnTransportV1::transact(
    const QuorumTxnRequestV1& request) {
  if (!post_ || request.compares.size()>16 || request.success.size()>16 ||
      request.failure.size()>16) return std::nullopt;
  try {
    Json body{{"compare",Json::array()},
              {"success",Json::array()},
              {"failure",Json::array()}};
    for (const auto& item:request.compares) {
      if (item.key.empty() || item.key.size()>256) return std::nullopt;
      body["compare"].push_back(compare(item));
    }
    for (const auto& item:request.success) {
      if (item.key.empty() || item.key.size()>256 || item.value.size()>2048)
        return std::nullopt;
      body["success"].push_back(operation(item));
    }
    for (const auto& item:request.failure) {
      if (item.key.empty() || item.key.size()>256 || item.value.size()>2048)
        return std::nullopt;
      body["failure"].push_back(operation(item));
    }
    const auto text=body.dump();
    if (text.size()>65536) return std::nullopt;
    const auto response=post_("/v3/kv/txn",text);
    if (!response || response->size()>1048576) return std::nullopt;
    const auto json=Json::parse(*response);
    if (!json.is_object() || !json.contains("header") ||
        !json.at("header").is_object() ||
        !json.contains("responses") || !json.at("responses").is_array())
      return std::nullopt;
    const auto cluster=decimal_field(json.at("header"),"cluster_id");
    const auto revision=decimal_field(json.at("header"),"revision");
    if (!cluster || !*cluster || !revision || !*revision) return std::nullopt;
    bool succeeded=false;
    if (json.contains("succeeded")) {
      if (!json.at("succeeded").is_boolean()) return std::nullopt;
      succeeded=json.at("succeeded").get<bool>();
    }
    const auto& operations=succeeded ? request.success : request.failure;
    const auto& responses=json.at("responses");
    if (responses.size()!=operations.size()) return std::nullopt;
    QuorumTxnReplyV1 reply{*cluster,*revision,succeeded,{}};
    for (std::size_t i=0;i<operations.size();++i) {
      const auto& current=responses[i];
      if (!current.is_object()) return std::nullopt;
      if (operations[i].kind==Kind::Put) {
        if (!current.contains("response_put") ||
            !current.at("response_put").is_object() ||
            !current.at("response_put").contains("header"))
          return std::nullopt;
        const auto put_revision=decimal_field(
            current.at("response_put").at("header"),"revision");
        if (!put_revision || *put_revision!=*revision) return std::nullopt;
        reply.results.push_back({Kind::Put,std::nullopt});
      } else {
        if (!current.contains("response_range") ||
            !current.at("response_range").is_object()) return std::nullopt;
        const auto& range=current.at("response_range");
        std::size_t count{};
        if (range.contains("count")) {
          const auto parsed=decimal(range.at("count"));
          if (!parsed || *parsed>1) return std::nullopt;
          count=static_cast<std::size_t>(*parsed);
        }
        const auto kvs=range.contains("kvs") ? range.at("kvs") : Json::array();
        if (!kvs.is_array() || kvs.size()!=count) return std::nullopt;
        if (!count) reply.results.push_back({Kind::Get,std::nullopt});
        else {
          const auto parsed=record(kvs[0]);
          if (!parsed || parsed->key!=operations[i].key) return std::nullopt;
          reply.results.push_back({Kind::Get,*parsed});
        }
      }
    }
    return reply;
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<QuorumRangeReplyV1> EtcdGatewayTxnTransportV1::range(
    const QuorumRangeRequestV1& request) {
  if (!post_ || request.begin.empty() || request.begin.size()>256 ||
      request.end<=request.begin || request.end.size()>256 ||
      !request.limit || request.limit>512) return std::nullopt;
  try {
    Json body{{"key",base64(request.begin)},
              {"range_end",base64(request.end)},
              {"limit",std::to_string(request.limit)}};
    if (request.revision) body["revision"]=std::to_string(request.revision);
    const auto response=post_("/v3/kv/range",body.dump());
    if (!response || response->size()>1048576) return std::nullopt;
    const auto json=Json::parse(*response);
    if (!json.is_object() || !json.contains("header") ||
        !json.at("header").is_object()) return std::nullopt;
    const auto cluster=decimal_field(json.at("header"),"cluster_id");
    const auto revision=decimal_field(json.at("header"),"revision");
    const auto count=json.contains("count") ? decimal_field(json,"count") :
        std::optional<std::uint64_t>{0};
    if (!cluster || !*cluster || !revision || !*revision || !count)
      return std::nullopt;
    bool more{};
    if (json.contains("more")) {
      if (!json.at("more").is_boolean()) return std::nullopt;
      more=json.at("more").get<bool>();
    }
    const auto kvs=json.contains("kvs") ? json.at("kvs") : Json::array();
    if (!kvs.is_array() || kvs.size()>request.limit || kvs.size()>*count ||
        (more && kvs.size()!=request.limit)) return std::nullopt;
    QuorumRangeReplyV1 reply{*cluster,*revision,*count,more,{}};
    for (const auto& item:kvs) {
      const auto parsed=record(item);
      if (!parsed || parsed->key<request.begin || parsed->key>=request.end ||
          (request.revision && parsed->mod_revision>request.revision) ||
          (!reply.records.empty() &&
           reply.records.back().key>=parsed->key)) return std::nullopt;
      reply.records.push_back(*parsed);
    }
    return reply;
  } catch (...) {
    return std::nullopt;
  }
}

} // namespace gtrader::runtime
