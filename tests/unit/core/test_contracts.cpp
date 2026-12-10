#include <algorithm>
#include <cassert>
#include <chrono>
#include <iostream>
#include <set>
#include <string>

#include "dibyt/core/contracts.hpp"
#include "mini_json.hpp"

using namespace dibyt::core;
using namespace dibyt::core::contract;

namespace {

constexpr TransferState kAllTransfer[] = {
    TransferState::kQueued, TransferState::kConnecting, TransferState::kTransferring,
    TransferState::kVerifying, TransferState::kPaused, TransferState::kCompleted,
    TransferState::kFailed, TransferState::kCanceled};
constexpr CommandState kAllCommandStates[] = {
    CommandState::kPending, CommandState::kDelivered, CommandState::kAcknowledged,
    CommandState::kCompleted, CommandState::kFailed, CommandState::kRejected,
    CommandState::kExpired};
constexpr CommandType kAllCommandTypes[] = {
    CommandType::kPause, CommandType::kResume, CommandType::kCancel, CommandType::kRetry};

bool contains(const std::vector<std::string>& list, std::string_view value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

// The C++ implementation must match contracts/v1/contract.json exactly.
void test_matches_shared_contract(const dibyt::test::JsonValue& c) {
    assert(c.at("contract_version").number == static_cast<int64_t>(kContractVersion));
    assert(c.at("api_base_path").string == kApiBasePath);
    assert(c.at("pagination").at("default_limit").number == static_cast<int64_t>(kDefaultPageLimit));
    assert(c.at("pagination").at("max_limit").number == static_cast<int64_t>(kMaxPageLimit));
    assert(c.at("command_default_ttl_seconds").number == static_cast<int64_t>(kDefaultCommandTtlSeconds));

    const auto& prefixes = c.at("id").at("prefixes");
    assert(prefixes.at("account").string == id_prefix(IdKind::kAccount));
    assert(prefixes.at("device").string == id_prefix(IdKind::kDevice));
    assert(prefixes.at("collection").string == id_prefix(IdKind::kCollection));
    assert(prefixes.at("manifest").string == id_prefix(IdKind::kManifest));
    assert(prefixes.at("share").string == id_prefix(IdKind::kShare));
    assert(prefixes.at("transfer").string == id_prefix(IdKind::kTransfer));
    assert(prefixes.at("event").string == id_prefix(IdKind::kEvent));
    assert(prefixes.at("command").string == id_prefix(IdKind::kCommand));
    assert(prefixes.keys.size() == 8);

    // Transfer states and transitions
    const auto states = c.at("transfer_states").strings();
    assert(states.size() == std::size(kAllTransfer));
    const auto terminal = c.at("transfer_terminal_states").strings();
    const auto& transitions = c.at("transfer_transitions");
    for (TransferState from : kAllTransfer) {
        assert(contains(states, to_string(from)));
        assert(transfer_state_from_string(to_string(from)) == from);
        assert(is_terminal(from) == contains(terminal, to_string(from)));
        const auto allowed = transitions.at(to_string(from)).strings();
        for (TransferState to : kAllTransfer) {
            assert(can_transition(from, to) == contains(allowed, to_string(to)));
        }
    }

    // Command types, applicability, target states
    const auto types = c.at("command_types").strings();
    assert(types.size() == std::size(kAllCommandTypes));
    for (CommandType type : kAllCommandTypes) {
        assert(contains(types, to_string(type)));
        assert(command_type_from_string(to_string(type)) == type);
        assert(c.at("command_target_state").at(to_string(type)).string ==
               to_string(command_target_state(type)));
        const auto applies = c.at("command_applies_to").at(to_string(type)).strings();
        for (TransferState s : kAllTransfer) {
            assert(command_applies(type, s) == contains(applies, to_string(s)));
            // Executing an applicable command must be a legal transfer transition.
            if (command_applies(type, s)) {
                assert(can_transition(s, command_target_state(type)));
            }
        }
    }

    // Command lifecycle
    const auto cstates = c.at("command_states").strings();
    assert(cstates.size() == std::size(kAllCommandStates));
    const auto cterminal = c.at("command_terminal_states").strings();
    const auto& ctransitions = c.at("command_transitions");
    for (CommandState from : kAllCommandStates) {
        assert(contains(cstates, to_string(from)));
        assert(command_state_from_string(to_string(from)) == from);
        assert(is_terminal(from) == contains(cterminal, to_string(from)));
        const auto allowed = ctransitions.at(to_string(from)).strings();
        for (CommandState to : kAllCommandStates) {
            assert(can_transition(from, to) == contains(allowed, to_string(to)));
        }
    }

    // Every core error maps to a documented wire code
    const auto wire = c.at("error_codes").strings();
    for (int i = static_cast<int>(ErrorCode::kInvalidArgument);
         i <= static_cast<int>(ErrorCode::kInternalError); ++i) {
        assert(contains(wire, error_code_to_wire(static_cast<ErrorCode>(i))));
    }
    assert(error_code_to_wire(ErrorCode::kOk).empty());
}

void test_ids() {
    std::set<std::string> seen;
    for (int i = 0; i < 1000; ++i) {
        const std::string id = generate_id(IdKind::kTransfer);
        assert(is_valid_id(IdKind::kTransfer, id));
        assert(!is_valid_id(IdKind::kCommand, id));
        assert(seen.insert(id).second);
    }
    const std::string ulid = "01JF" + std::string(22, '0');
    assert(ulid.size() == kUlidLength);
    assert(is_valid_id(IdKind::kDevice, "dev_" + ulid));
    assert(!is_valid_id(IdKind::kDevice, "dev_" + ulid.substr(1)));          // too short
    assert(!is_valid_id(IdKind::kDevice, "dev_" + ulid.substr(1) + "I"));    // excluded letter
    assert(!is_valid_id(IdKind::kDevice, "dev_8" + ulid.substr(1)));         // >128 bits
    assert(!is_valid_id(IdKind::kDevice, "dev-" + ulid));
    assert(!is_valid_id(IdKind::kShare, "dev_" + ulid));
    assert(!is_valid_id(IdKind::kDevice, "../etc/passwd"));
    assert(!is_valid_id(IdKind::kDevice, ""));

    // IDs generated later sort after earlier ones (millisecond time prefix).
    const std::string a = generate_id(IdKind::kEvent);
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(3);
    while (std::chrono::steady_clock::now() < until) {
    }
    const std::string b = generate_id(IdKind::kEvent);
    assert(a < b);
}

void test_timestamps() {
    using namespace std::chrono;
    const sys_days day = year{2026} / December / 10;
    const auto tp = day + hours{8} + minutes{30} + seconds{5} + milliseconds{42};
    assert(format_timestamp(system_clock::time_point{tp}) == "2026-12-10T08:30:05.042Z");
    assert(format_timestamp(system_clock::time_point{sys_days{year{1970} / January / 1}}) ==
           "1970-01-01T00:00:00.000Z");

    assert(is_valid_timestamp("2026-12-10T08:30:05.042Z"));
    assert(is_valid_timestamp(format_timestamp(system_clock::now())));
    assert(!is_valid_timestamp("2026-02-30T00:00:00.000Z"));
    assert(!is_valid_timestamp("2026-12-10T24:00:00.000Z"));
    assert(!is_valid_timestamp("2026-12-10T08:30:05Z"));
    assert(!is_valid_timestamp("2026-12-10 08:30:05.042Z"));
    assert(!is_valid_timestamp("2026-12-10T08:30:05.042+01:00"));
}

} // namespace

int main() {
    const auto contract = dibyt::test::load_json_file(DIBYT_CONTRACT_JSON);
    test_matches_shared_contract(contract);
    test_ids();
    test_timestamps();
    std::cout << "[TEST_PASSED] Contract v1 matches contracts/v1/contract.json.\n";
    return 0;
}
