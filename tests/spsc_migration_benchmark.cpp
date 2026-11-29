#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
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

bool run_fixture(const std::filesystem::path& binary,
                 unsigned long long iterations,std::string& output) {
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
    const auto count=std::to_string(iterations);
    if (::setenv("GTRADER_SPSC_BENCHMARK_ITERATIONS",count.c_str(),1)!=0)
      ::_exit(127);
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
  unsigned long long iterations{},transport{},durable{},gateway{},
      gateway_side{},allocations{},
      publish{},take_apply{},batch_elapsed{};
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
        "{\"scenario\":\"bridge\",\"capacity\":2,\"iterations\":%llu,"
        "\"transport_ns\":%llu,\"durable_ns\":0,\"gateway_ns\":0,"
        "\"gateway_side_ns\":0,"
        "\"allocations\":%llu,\"publish_ns\":%llu,"
        "\"take_apply_ns\":%llu,\"batch_elapsed_ns\":%llu}%n",
        &sample.iterations,&sample.transport,&sample.allocations,
        &sample.publish,&sample.take_apply,&sample.batch_elapsed,&consumed);
    if (fields!=6 || sample.transport!=sample.publish+sample.take_apply ||
        !sample.batch_elapsed) return false;
  } else {
    fields=std::sscanf(line.c_str(),
        "{\"scenario\":\"grc1_claim\",\"capacity\":1,\"iterations\":%llu,"
        "\"transport_ns\":%llu,\"durable_ns\":%llu,"
        "\"gateway_ns\":%llu,\"gateway_side_ns\":%llu,"
        "\"allocations\":null,"
        "\"publish_ns\":null,\"take_apply_ns\":null,"
        "\"batch_elapsed_ns\":null}%n",
        &sample.iterations,&sample.transport,&sample.durable,
        &sample.gateway,&sample.gateway_side,&consumed);
    if (fields!=5 || !sample.gateway_side ||
        sample.transport!=sample.durable+sample.gateway)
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
        (scenario=="grc1_claim" && capacity==1 && iterations==1))) {
    std::fprintf(stderr,"unsupported fixture scenario or capacity\n");
    return 2;
  }
  const auto sibling=std::filesystem::path(argv[0]).parent_path()/
      (scenario=="bridge" ? "gtrader_owned_ingress_bridge_v1_test" :
                            "gtrader_durable_grc1_route_outbox_v1_test");
  std::string output;
  if (!run_fixture(sibling,iterations,output)) {
    std::fprintf(stderr,"fixture failed: %s\n",output.c_str());
    return 1;
  }
  Sample sample;
  if (!parse_sample(scenario,output,sample) || sample.iterations!=iterations) {
    std::fprintf(stderr,"malformed fixture sample: %s\n",output.c_str());
    return 1;
  }
  if (scenario=="bridge")
    std::printf("{\"scenario\":\"bridge\",\"capacity\":2,"
        "\"iterations\":%llu,\"transport_ns\":%llu,"
        "\"durable_ns\":0,\"gateway_ns\":0,"
        "\"gateway_side_ns\":0,\"allocations\":%llu,"
        "\"publish_ns\":%llu,\"take_apply_ns\":%llu,"
        "\"batch_elapsed_ns\":%llu}\n",
        iterations,sample.transport,sample.allocations,sample.publish,
        sample.take_apply,sample.batch_elapsed);
  else
    std::printf("{\"scenario\":\"grc1_claim\",\"capacity\":1,"
        "\"iterations\":%llu,\"transport_ns\":%llu,"
        "\"durable_ns\":%llu,\"gateway_ns\":%llu,"
        "\"gateway_side_ns\":%llu,"
        "\"allocations\":null,\"publish_ns\":null,"
        "\"take_apply_ns\":null,\"batch_elapsed_ns\":null}\n",
        iterations,sample.transport,sample.durable,sample.gateway,
        sample.gateway_side);
}
