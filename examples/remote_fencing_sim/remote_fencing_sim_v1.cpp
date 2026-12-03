#include "gtrader/runtime/simulated_epoch_fence_v1.hpp"

#include <array>
#include <charconv>
#include <cstdint>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>

namespace {

using gtrader::runtime::SimulatedEpochFenceV1;
using gtrader::runtime::SimulatedFenceGrantFailureV1;
using gtrader::runtime::SimulatedFenceOpenV1;
using gtrader::runtime::SimulatedFenceScopeV1;
using gtrader::runtime::SimulatedFenceSubmitV1;
using gtrader::runtime::SimulatedFenceTokenV1;

constexpr std::string_view kProtocol = "FENCE_SIM_V1";
constexpr std::size_t kMaximumPayload = 1024;

enum ExitStatus {
  success = 0,
  fenced = 3,
  conflict = 4,
  unavailable = 5,
  invalid_request = 6,
  term_mismatch = 7,
};

struct Request {
  SimulatedFenceScopeV1 scope;
  std::uint64_t term{};
  std::uint64_t operation_id{};
};

int reply(std::string_view message, ExitStatus status = success) {
  std::cout << message << '\n' << std::flush;
  return std::cout ? status : unavailable;
}

bool parse_number(std::string_view value, std::uint64_t& result) {
  const auto end = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), end, result);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool parse_scope(std::string_view tenant, std::string_view producer,
                 std::string_view partition, SimulatedFenceScopeV1& scope) {
  return parse_number(tenant, scope.tenant_id) && scope.tenant_id &&
         parse_number(producer, scope.producer_id) && scope.producer_id &&
         parse_number(partition, scope.partition_key) && scope.partition_key;
}

bool parse_operation(std::string_view term, std::string_view operation,
                     Request& request) {
  return parse_number(term, request.term) && request.term &&
         parse_number(operation, request.operation_id) && request.operation_id;
}

std::optional<Request> read_request_header() {
  // Five uint64 fields and the version fit comfortably in this fixed buffer.
  std::array<char, 128> header{};
  if (!std::cin.getline(header.data(), header.size()) || std::cin.eof()) {
    return std::nullopt;
  }
  const auto header_size = static_cast<std::size_t>(std::cin.gcount() - 1);
  std::istringstream fields{std::string(header.data(), header_size)};
  std::string version, tenant, producer, partition, term, operation, extra;
  Request request;
  if (!(fields >> version >> tenant >> producer >> partition >> term >> operation) ||
      version != kProtocol || (fields >> extra) ||
      !parse_scope(tenant, producer, partition, request.scope) ||
      !parse_operation(term, operation, request)) {
    return std::nullopt;
  }
  return request;
}

std::optional<std::string> read_payload() {
  std::array<char, kMaximumPayload + 1> payload{};
  std::cin.read(payload.data(), payload.size());
  const auto payload_size = static_cast<std::size_t>(std::cin.gcount());
  if (std::cin.bad() || !std::cin.eof() || payload_size == 0 ||
      payload_size > kMaximumPayload) {
    return std::nullopt;
  }
  return std::string(payload.data(), payload_size);
}

int encode_request(char* const* arguments) {
  Request request;
  if (!parse_scope(arguments[0], arguments[1], arguments[2], request.scope) ||
      !parse_operation(arguments[3], arguments[4], request)) {
    return invalid_request;
  }
  const auto payload = read_payload();
  if (!payload) return invalid_request;

  std::cout << kProtocol << ' ' << request.scope.tenant_id << ' '
            << request.scope.producer_id << ' ' << request.scope.partition_key
            << ' ' << request.term << ' ' << request.operation_id << '\n'
            << *payload << std::flush;
  return std::cout ? success : unavailable;
}

int receive(const char* path, SimulatedFenceScopeV1 scope,
            std::uint64_t bound_owner) {
  const auto request = read_request_header();
  if (!request) return reply("INVALID_REQUEST", invalid_request);
  const auto payload = read_payload();
  if (!payload) return reply("INVALID_REQUEST", invalid_request);

  SimulatedEpochFenceV1 authority(path, scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  const SimulatedFenceTokenV1 token{request->scope, request->term, bound_owner};
  switch (authority.submit(token, request->operation_id, *payload)) {
    case SimulatedFenceSubmitV1::Applied: return reply("APPLIED");
    case SimulatedFenceSubmitV1::Replay: return reply("REPLAY");
    case SimulatedFenceSubmitV1::Fenced: return reply("FENCED", fenced);
    case SimulatedFenceSubmitV1::Conflict: return reply("CONFLICT", conflict);
    case SimulatedFenceSubmitV1::Unavailable: return reply("UNAVAILABLE", unavailable);
  }
  return reply("UNAVAILABLE", unavailable);
}

int promote(const char* path, SimulatedFenceScopeV1 scope,
            std::uint64_t expected_term, std::uint64_t new_owner) {
  SimulatedEpochFenceV1 authority(path, scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  const auto result = authority.compare_and_grant(expected_term, new_owner);
  if (const auto* token = std::get_if<SimulatedFenceTokenV1>(&result)) {
    return reply("GRANTED " + std::to_string(token->term) + ' ' +
                 std::to_string(token->owner_id));
  }
  if (std::get<SimulatedFenceGrantFailureV1>(result) ==
      SimulatedFenceGrantFailureV1::TermMismatch) {
    return reply("TERM_MISMATCH", term_mismatch);
  }
  return reply("UNAVAILABLE", unavailable);
}

int usage() {
  std::cerr << "Offline simulation only. Commands:\n"
               "  request TENANT PRODUCER PARTITION TERM OPERATION_ID < PAYLOAD\n"
               "  receive LOG TENANT PRODUCER PARTITION BOUND_OWNER < REQUEST\n"
               "  init LOG TENANT PRODUCER PARTITION\n"
               "  state LOG TENANT PRODUCER PARTITION\n"
               "  promote LOG TENANT PRODUCER PARTITION EXPECTED_TERM NEW_OWNER\n";
  return invalid_request;
}

} // namespace

int main(int argc, char* argv[]) {
  if (argc < 2) return usage();
  const std::string_view command{argv[1]};
  if (command == "request") {
    return argc == 7 ? encode_request(argv + 2) : usage();
  }

  SimulatedFenceScopeV1 scope;
  if (argc < 6 || !parse_scope(argv[3], argv[4], argv[5], scope)) return usage();
  const char* path = argv[2];
  if (command == "receive" && argc == 7) {
    std::uint64_t bound_owner{};
    if (!parse_number(argv[6], bound_owner) || !bound_owner) return usage();
    return receive(path, scope, bound_owner);
  }
  if (command == "promote" && argc == 8) {
    std::uint64_t expected_term{}, new_owner{};
    if (!parse_number(argv[6], expected_term) ||
        !parse_number(argv[7], new_owner) || !new_owner) return usage();
    return promote(path, scope, expected_term, new_owner);
  }
  if (command == "init" && argc == 6) {
    SimulatedEpochFenceV1 authority(path, scope, SimulatedFenceOpenV1::CreateNew);
    return authority.healthy() ? reply("READY") : reply("UNAVAILABLE", unavailable);
  }
  if (command == "state" && argc == 6) {
    SimulatedEpochFenceV1 authority(path, scope,
        SimulatedFenceOpenV1::RecoverExistingDurably);
    if (const auto state = authority.snapshot()) {
      return reply("STATE " + std::to_string(state->term) + ' ' +
                   std::to_string(state->owner_id) + ' ' +
                   std::to_string(state->effect_count));
    }
    return reply("UNAVAILABLE", unavailable);
  }
  return usage();
}
