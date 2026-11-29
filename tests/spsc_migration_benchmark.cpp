#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace {
bool number(const char* value,unsigned long long& result) {
  if (!value || !*value || *value=='-') return false;
  char* end=nullptr;
  errno=0;
  result=std::strtoull(value,&end,10);
  return !errno && end && !*end;
}

bool run_fixture(const std::filesystem::path& binary,std::string& output) {
  int descriptors[2];
  if (::pipe(descriptors)!=0) return false;
  const auto child=::fork();
  if (child<0) {
    ::close(descriptors[0]); ::close(descriptors[1]);
    return false;
  }
  if (child==0) {
    ::close(descriptors[0]);
    if (::dup2(descriptors[1],STDERR_FILENO)<0) ::_exit(127);
    ::close(descriptors[1]);
    if (::setenv("GTRADER_SPSC_BENCHMARK_SAMPLE","1",1)!=0) ::_exit(127);
    const auto name=binary.string();
    ::execl(name.c_str(),name.c_str(),static_cast<char*>(nullptr));
    ::_exit(127);
  }
  ::close(descriptors[1]);
  char buffer[4096];
  for (;;) {
    const auto count=::read(descriptors[0],buffer,sizeof buffer);
    if (count>0) output.append(buffer,static_cast<std::size_t>(count));
    else if (count==0) break;
    else if (errno!=EINTR) break;
  }
  ::close(descriptors[0]);
  int status{};
  while (::waitpid(child,&status,0)<0) {
    if (errno!=EINTR) return false;
  }
  return WIFEXITED(status) && WEXITSTATUS(status)==0;
}

struct Sample {
  unsigned long long transport{},durable{},gateway{},allocations{};
};
bool parse_sample(std::string_view scenario,const std::string& output,
                  Sample& sample) {
  const auto start=output.find("{\"scenario\":");
  if (start==std::string::npos ||
      output.find("{\"scenario\":",start+1)!=std::string::npos)
    return false;
  const auto line=output.substr(start);
  int consumed{};
  int fields{};
  if (scenario=="bridge") {
    fields=std::sscanf(line.c_str(),
        "{\"scenario\":\"bridge\",\"capacity\":2,\"iterations\":1,"
        "\"transport_ns\":%llu,\"durable_ns\":0,\"gateway_ns\":0,"
        "\"allocations\":%llu}%n",
        &sample.transport,&sample.allocations,&consumed);
    if (fields!=2) return false;
  } else {
    fields=std::sscanf(line.c_str(),
        "{\"scenario\":\"grc1_claim\",\"capacity\":1,\"iterations\":1,"
        "\"transport_ns\":%llu,\"durable_ns\":%llu,"
        "\"gateway_ns\":%llu,\"allocations\":null}%n",
        &sample.transport,&sample.durable,&sample.gateway,&consumed);
    if (fields!=3 || sample.transport!=sample.durable+sample.gateway)
      return false;
  }
  return consumed>0 &&
      line.find_first_not_of("\r\n \t",static_cast<std::size_t>(consumed))==
          std::string::npos;
}
}

int main(int argc,char** argv) {
  std::string_view scenario;
  unsigned long long capacity{},iterations{};
  if (argc!=7) return 2;
  for (int index=1;index<argc;index+=2) {
    const std::string_view flag(argv[index]);
    if (flag=="--scenario") scenario=argv[index+1];
    else if (flag=="--capacity") {
      if (!number(argv[index+1],capacity)) return 2;
    } else if (flag=="--iterations") {
      if (!number(argv[index+1],iterations)) return 2;
    } else return 2;
  }
  if (!iterations || iterations>10000 ||
      !((scenario=="bridge" && capacity==2) ||
        (scenario=="grc1_claim" && capacity==1))) {
    std::fprintf(stderr,"unsupported fixture scenario or capacity\n");
    return 2;
  }
  const auto sibling=std::filesystem::path(argv[0]).parent_path()/
      (scenario=="bridge" ? "gtrader_owned_ingress_bridge_v1_test" :
                            "gtrader_durable_grc1_route_outbox_v1_test");
  Sample aggregate;
  for (unsigned long long index=0;index<iterations;++index) {
    std::string output;
    if (!run_fixture(sibling,output)) {
      std::fprintf(stderr,"fixture failed: %s\n",output.c_str());
      return 1;
    }
    Sample sample;
    if (!parse_sample(scenario,output,sample)) {
      std::fprintf(stderr,"malformed fixture sample: %s\n",output.c_str());
      return 1;
    }
    aggregate.transport+=sample.transport;
    aggregate.durable+=sample.durable;
    aggregate.gateway+=sample.gateway;
    aggregate.allocations+=sample.allocations;
  }
  if (scenario=="bridge")
    std::printf("{\"scenario\":\"bridge\",\"capacity\":2,"
        "\"iterations\":%llu,\"transport_ns\":%llu,"
        "\"durable_ns\":0,\"gateway_ns\":0,\"allocations\":%llu}\n",
        iterations,aggregate.transport,aggregate.allocations);
  else
    std::printf("{\"scenario\":\"grc1_claim\",\"capacity\":1,"
        "\"iterations\":%llu,\"transport_ns\":%llu,"
        "\"durable_ns\":%llu,\"gateway_ns\":%llu,"
        "\"allocations\":null}\n",
        iterations,aggregate.transport,aggregate.durable,aggregate.gateway);
}
