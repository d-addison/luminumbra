// Native recovery controller: the host side of one bounded file exchange with an
// owner-provided lab controller, for each recovery case and interruption mechanism.
//
// Built only with LUMINUMBRA_RECOVERY_LAB on Linux without ASan and never discovered
// automatically: each RecoveryQualification.<case>.<mechanism> CTest selects exactly one of
// the eighteen cells below. A cell runs only against an explicit external binding: the file
// named by LUMINUMBRA_RECOVERY_LAB_BINDING, of class "lab". Without one every cell fails
// closed as blocked. There is no fallback to simulation.
//
// The exchange for one cell lives in <exchange>/<case>.<mechanism>/, which must not exist
// beforehand:
//
//   request.json        host: one fresh request binding plan, lane, nonce, case, mechanism,
//                       candidate, host and guest executable hashes, guest, volume and
//                       storage fingerprint
//   receipts/1-ready.json, 2-cut_acknowledged.json, 3-interruption_observed.json,
//   4-inspection.json, 5-retry.json
//                       controller: each echoes the nonce and the request digest and chains
//                       the digest of the receipt before it, so the order is fixed
//   controller.log      controller: its external log, abrupt_vm_reset only
//   trace/              controller: the guest's external trace and images, published before
//                       the retry receipt
//   host-verdict.json   host: pass (lab), diagnostic (synthetic) or blocked, with reasons
//
// The host never kills, resets or simulates anything itself. It follows the exchange in four
// phases, each its own process, gtest and CTest with its own deadline, so a real reset and
// reboot never has to fit one budget:
//
//   cut           writes the request, then waits for the cut acknowledgement
//   interruption  waits for the interruption receipt (for a VM reset: the reset, until the
//                 new boot is known)
//   inspection    waits for the inspection receipt (for a VM reset: the guest boots again and
//                 inspects)
//   verdict       waits for the retry receipt, checks the whole exchange and writes the verdict
//
// Only the cut phase mints a nonce. The later phases reload the request and refuse one that
// this host binary, in this boot, would not have written for the cell. A phase that runs out
// of time writes a blocked verdict naming itself (phase-timeout:<phase>), and every phase
// after it refuses the concluded cell as blocked. The verdict phase keeps the cell's
// selector, CTest name and job id. The synthetic exchange in NativeRecoveryController.* drives
// the fixture in this process and can only ever be diagnostic.
//
// The host is Linux; the guest is the Linux model or a disposable Windows guest (binding lanes
// windows-msvc and windows-ucrt64). A Windows cell also needs its red control: the same cut on
// the same guest with a deliberately broken commit point, refused, before a request is written.
// The self-tests cover both with synthetic guests; only a lab run is evidence.

#include "native_recovery_fixture.h"

#include "authoring/PrefabDigest.h"
#include "persistence/SaveTransaction.h"

#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <optional>
#include <ostream>
#include <random>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace Fixture = Luminumbra::Test::NativeRecovery;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Reasons = std::vector<std::string>;

constexpr const char* kBindingVariable = "LUMINUMBRA_RECOVERY_LAB_BINDING";
constexpr std::string_view kBindingSchema = "luminumbra.recovery_lab_binding.v1";
constexpr std::string_view kRequestSchema = "luminumbra.recovery_lab_request.v1";
constexpr std::string_view kReceiptSchema = "luminumbra.recovery_lab_receipt.v1";
constexpr std::string_view kRedControlSchema = "luminumbra.recovery_lab_red_control.v1";
constexpr std::string_view kVerdictSchema = "luminumbra.recovery_lab_host_verdict.v1";

// Parse bounds shared with the evidence reader.
constexpr std::uintmax_t kMaxJsonBytes = 64 * 1024;
constexpr std::uintmax_t kMaxFileBytes = 1024 * 1024;
constexpr std::uintmax_t kMaxTraceBytes = 64ull * 1024 * 1024;
constexpr std::size_t kMaxTraceFiles = 512;
constexpr std::size_t kMaxFieldLength = 200;
// Each phase gets its own deadline, measured from the start of that phase and inside the 60 s
// CTest timeout of that phase's test. No budget covers the whole exchange.
constexpr auto kPhaseDeadline = std::chrono::seconds(50);
static_assert(kPhaseDeadline < std::chrono::seconds(60));
constexpr auto kPollInterval = std::chrono::milliseconds(100);

enum class Mechanism : std::uint8_t {
    InjectedFault,
    ProcessTermination,
    AbruptVmReset
};

constexpr std::array<Mechanism, 3> kAllMechanisms{
    Mechanism::InjectedFault, Mechanism::ProcessTermination, Mechanism::AbruptVmReset};

std::string_view MechanismName(Mechanism mechanism) {
    constexpr std::array<std::string_view, 3> names{
        "injected_fault", "process_termination", "abrupt_vm_reset"};
    return names[static_cast<std::size_t>(mechanism)];
}

constexpr std::array<std::string_view, 5> kStages{
    "ready", "cut_acknowledged", "interruption_observed", "inspection", "retry"};
constexpr std::size_t kReady = 0;
constexpr std::size_t kCut = 1;
constexpr std::size_t kInterruption = 2;
constexpr std::size_t kInspection = 3;
constexpr std::size_t kRetry = 4;

std::string ReceiptName(std::size_t index) {
    return std::to_string(index + 1) + "-" + std::string(kStages[index]) + ".json";
}

// A host phase ends when the controller publishes its receipt, or any later one: a controller
// that moved past a phase without its receipt is judged by the verdict, as before.
struct HostPhase {
    std::string_view name;
    std::size_t receipt;
};

constexpr std::array<HostPhase, 4> kPhases{{{"cut", kCut},
                                            {"interruption", kInterruption},
                                            {"inspection", kInspection},
                                            {"verdict", kRetry}}};

std::optional<std::size_t> PhaseIndex(std::string_view name) {
    for (std::size_t index = 0; index < kPhases.size(); ++index) {
        if (kPhases[index].name == name)
            return index;
    }
    return std::nullopt;
}

struct Cell {
    Fixture::Case id = Fixture::Case::MatchingRestore;
    Mechanism mechanism = Mechanism::InjectedFault;
};

std::string CellName(const Cell& cell) {
    return std::string(Fixture::CaseName(cell.id)) + "." +
           std::string(MechanismName(cell.mechanism));
}

void AddReason(Reasons& reasons, std::string reason) {
    if (std::find(reasons.begin(), reasons.end(), reason) == reasons.end())
        reasons.push_back(std::move(reason));
}

std::string Sha256Hex(std::string_view bytes) {
    return Luminumbra::Authoring::Detail::Sha256(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

bool IsHex(std::string_view text, std::size_t length) {
    return text.size() == length && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

bool IsField(std::string_view text) {
    return !text.empty() && text.size() <= kMaxFieldLength &&
           std::none_of(text.begin(), text.end(), [](char c) { return c < ' '; });
}

// A regular file (never a link) no larger than limit, read whole.
std::optional<std::string> ReadBounded(const fs::path& path, std::uintmax_t limit) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec || !fs::is_regular_file(status))
        return std::nullopt;
    const auto size = fs::file_size(path, ec);
    if (ec || size > limit)
        return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return std::nullopt;
    std::string bytes(static_cast<std::size_t>(size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(size));
    if (in.gcount() != static_cast<std::streamsize>(size) ||
        in.peek() != std::ifstream::traits_type::eof())
        return std::nullopt;
    return bytes;
}

// JSON with no duplicate key at any depth.
std::optional<Json> ParseStrict(const std::string& text) {
    bool duplicate = false;
    std::vector<std::set<std::string>> keys;
    const Json::parser_callback_t callback =
        [&](int /*depth*/, Json::parse_event_t event, Json& parsed) {
            if (event == Json::parse_event_t::object_start) {
                keys.emplace_back();
            } else if (event == Json::parse_event_t::object_end) {
                if (!keys.empty())
                    keys.pop_back();
            } else if (event == Json::parse_event_t::key && !keys.empty() && parsed.is_string() &&
                       !keys.back().insert(parsed.get<std::string>()).second) {
                duplicate = true;
            }
            return true;
        };
    auto parsed = Json::parse(text, callback, false);
    if (duplicate || parsed.is_discarded())
        return std::nullopt;
    return parsed;
}

bool HasExactKeys(const Json& document, const std::vector<std::string>& keys) {
    return document.is_object() && document.size() == keys.size() &&
           std::all_of(keys.begin(), keys.end(), [&](const std::string& key) {
               return document.contains(key);
           });
}

std::string Text(const Json& document, const char* key) {
    const auto found = document.find(key);
    return found != document.end() && found->is_string() ? found->get<std::string>()
                                                         : std::string();
}

bool IntegerEquals(const Json& document, const char* key, std::int64_t expected) {
    const auto found = document.find(key);
    return found != document.end() && found->is_number_integer() &&
           found->get<std::int64_t>() == expected;
}

bool AtomicWrite(const fs::path& path, const std::string& bytes) {
    const auto staging = path.string() + ".partial";
    {
        std::ofstream out(staging, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out.good())
            return false;
    }
    std::error_code ec;
    fs::rename(staging, path, ec);
    return !ec;
}

std::string Canonical(const Json& document) {
    return document.dump() + "\n";
}

// ---------------------------------------------------------------------------------------
// Binding, host identity and request
// ---------------------------------------------------------------------------------------

// The host always runs on Linux; the lane names the toolchain of the guest it drives.
bool IsWindowsLane(std::string_view lane) {
    return lane == "windows-msvc" || lane == "windows-ucrt64";
}

struct Binding {
    std::string binding_class; // "lab" or "synthetic"
    std::string plan_digest;
    std::string lane;
    std::string candidate;
    std::string guest_id;
    std::string guest_executable_sha256;
    std::string volume_id;
    std::string storage_fingerprint;
    std::string controller_id;
    fs::path exchange;
    // Windows lanes only: where the red controls are, and the digest of this cell's record.
    fs::path red_control;
    std::string red_control_sha256;
};

std::optional<Binding> LoadBinding(const fs::path& file, std::string& reason) {
    const auto bytes = ReadBounded(file, kMaxJsonBytes);
    const auto document = bytes ? ParseStrict(*bytes) : std::nullopt;
    const bool windows =
        document && document->is_object() && IsWindowsLane(Text(*document, "lane"));
    std::vector<std::string> keys{"schema",
                                  "class",
                                  "plan_digest",
                                  "lane",
                                  "candidate",
                                  "exchange",
                                  "guest_id",
                                  "guest_executable_sha256",
                                  "volume_id",
                                  "storage_fingerprint",
                                  "controller_id"};
    if (windows)
        keys.emplace_back("red_control");
    if (!document || !HasExactKeys(*document, keys) ||
        Text(*document, "schema") != kBindingSchema) {
        reason = "malformed-binding";
        return std::nullopt;
    }
    Binding binding;
    binding.binding_class = Text(*document, "class");
    binding.plan_digest = Text(*document, "plan_digest");
    binding.lane = Text(*document, "lane");
    binding.candidate = Text(*document, "candidate");
    binding.guest_id = Text(*document, "guest_id");
    binding.guest_executable_sha256 = Text(*document, "guest_executable_sha256");
    binding.volume_id = Text(*document, "volume_id");
    binding.storage_fingerprint = Text(*document, "storage_fingerprint");
    binding.controller_id = Text(*document, "controller_id");
    const auto exchange = Text(*document, "exchange");
    if ((binding.binding_class != "lab" && binding.binding_class != "synthetic") ||
        !IsHex(binding.plan_digest, 64) || !IsHex(binding.candidate, 40) ||
        !IsHex(binding.guest_executable_sha256, 64) || !IsField(binding.lane) ||
        !IsField(binding.guest_id) || !IsField(binding.volume_id) ||
        !IsField(binding.storage_fingerprint) || !IsField(binding.controller_id) ||
        exchange.empty()) {
        reason = "malformed-binding";
        return std::nullopt;
    }
    std::error_code ec;
    binding.exchange =
        fs::path(exchange).is_absolute() ? fs::path(exchange) : fs::current_path(ec) / exchange;
    if (ec) {
        reason = "malformed-binding";
        return std::nullopt;
    }
    if (windows) {
        binding.red_control = fs::path(Text(*document, "red_control"));
        if (!binding.red_control.is_absolute()) {
            reason = "malformed-binding";
            return std::nullopt;
        }
        // As the guest's --identify reports it: "ntfs:" and the volume GUID.
        if (!binding.volume_id.starts_with("ntfs:") || !IsHex(binding.volume_id.substr(5), 32)) {
            reason = "volume-not-ntfs";
            return std::nullopt;
        }
    }
    return binding;
}

struct HostIdentity {
    std::string executable_sha256;
    std::string boot_id;
};

std::optional<HostIdentity> ReadHostIdentity(std::string& reason) {
#if defined(_WIN32)
    // Windows guests are driven from a Linux host; a Windows host is not supported.
    reason = "windows-guest-seam";
    return std::nullopt;
#else
    HostIdentity host;
    std::ifstream executable("/proc/self/exe", std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(executable)),
                            std::istreambuf_iterator<char>());
    std::ifstream boot("/proc/sys/kernel/random/boot_id");
    std::getline(boot, host.boot_id);
    if (bytes.empty() || !IsField(host.boot_id)) {
        reason = "host-identity-unreadable";
        return std::nullopt;
    }
    host.executable_sha256 = Sha256Hex(bytes);
    return host;
#endif
}

std::string FreshNonce() {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::random_device device;
    std::string nonce;
    for (int word = 0; word < 4; ++word) {
        const auto value = static_cast<std::uint32_t>(device());
        for (int shift = 28; shift >= 0; shift -= 4)
            nonce.push_back(kDigits[(value >> shift) & 0xFU]);
    }
    return nonce;
}

struct Request {
    std::string nonce;
    std::string bytes;
    std::string sha256;
};

std::string RequestBytes(const Binding& binding,
                         const HostIdentity& host,
                         const Cell& cell,
                         const std::string& nonce) {
    Json document{{"schema", kRequestSchema},
                  {"binding_class", binding.binding_class},
                  {"plan_digest", binding.plan_digest},
                  {"lane", binding.lane},
                  {"nonce", nonce},
                  {"case", Fixture::CaseName(cell.id)},
                  {"mechanism", MechanismName(cell.mechanism)},
                  {"cut_step", Fixture::Definition(cell.id).cut_step},
                  {"candidate", binding.candidate},
                  {"controller_id", binding.controller_id},
                  {"host_executable_sha256", host.executable_sha256},
                  {"host_boot_id", host.boot_id},
                  {"guest_executable_sha256", binding.guest_executable_sha256},
                  {"guest_id", binding.guest_id},
                  {"volume_id", binding.volume_id},
                  {"storage_fingerprint", binding.storage_fingerprint}};
    if (IsWindowsLane(binding.lane))
        document["red_control_sha256"] = binding.red_control_sha256;
    return Canonical(document);
}

// The cell directory must be new: an existing one could hold receipts of an earlier cut.
std::optional<Request> WriteRequest(const Binding& binding,
                                    const HostIdentity& host,
                                    const Cell& cell,
                                    const fs::path& directory,
                                    std::string& reason) {
    std::error_code ec;
    if (fs::exists(fs::symlink_status(directory, ec))) {
        reason = "stale-cell";
        return std::nullopt;
    }
    fs::create_directories(directory / "receipts", ec);
    if (ec) {
        reason = "exchange-unwritable";
        return std::nullopt;
    }
    Request request;
    request.nonce = FreshNonce();
    request.bytes = RequestBytes(binding, host, cell, request.nonce);
    request.sha256 = Sha256Hex(request.bytes);
    if (!AtomicWrite(directory / "request.json", request.bytes)) {
        reason = "exchange-unwritable";
        return std::nullopt;
    }
    return request;
}

// A later phase never mints a nonce: it reloads the request of the cut phase and accepts it
// only byte for byte as this host binary, in this boot, would have written it for this cell.
std::optional<Request> LoadRequest(const Binding& binding,
                                   const HostIdentity& host,
                                   const Cell& cell,
                                   const fs::path& directory,
                                   std::string& reason) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(directory / "request.json", ec))) {
        reason = "missing-request";
        return std::nullopt;
    }
    const auto bytes = ReadBounded(directory / "request.json", kMaxJsonBytes);
    const auto document = bytes ? ParseStrict(*bytes) : std::nullopt;
    const auto nonce = document && document->is_object() ? Text(*document, "nonce") : std::string();
    if (!bytes.has_value() || !IsHex(nonce, 32) ||
        *bytes != RequestBytes(binding, host, cell, nonce)) {
        reason = "request-mismatch";
        return std::nullopt;
    }
    return Request{nonce, *bytes, Sha256Hex(*bytes)};
}

// ---------------------------------------------------------------------------------------
// Receipts
// ---------------------------------------------------------------------------------------

std::vector<std::string>
ReceiptKeys(std::size_t index, Mechanism mechanism, std::string_view lane) {
    std::vector<std::string> keys{"schema",
                                  "stage",
                                  "seq",
                                  "nonce",
                                  "request_sha256",
                                  "previous_sha256",
                                  "guest_id",
                                  "boot_id",
                                  "volume_id",
                                  "storage_fingerprint"};
    const auto add = [&](std::initializer_list<const char*> more) {
        keys.insert(keys.end(), more.begin(), more.end());
    };
    switch (index) {
        case kReady:
            add({"guest_executable_sha256", "prepare_exit"});
            if (IsWindowsLane(lane))
                add({"guest_toolchain"});
            break;
        case kCut:
            add({"cut_step", "guest_pid", "hold"});
            break;
        case kInterruption:
            add({"mechanism"});
            if (mechanism == Mechanism::InjectedFault)
                add({"failed_barrier", "arm_exit"});
            else if (mechanism == Mechanism::ProcessTermination)
                add({"terminated_pid", "terminated_by"});
            else
                add({"reset_from_boot", "graceful_shutdown", "controller_log"});
            break;
        case kInspection:
            add({"inspect_exit", "recovery_pending"});
            break;
        default:
            add({"retry_exit"});
            break;
    }
    return keys;
}

struct Exchange {
    const Binding& binding;
    const HostIdentity& host;
    const Cell& cell;
    const Request& request;
    fs::path directory;
};

void CheckControllerLog(const Exchange& exchange, const Json& reference, Reasons& reasons) {
    if (!HasExactKeys(reference, {"path", "length", "sha256"}) ||
        Text(reference, "path") != "controller.log") {
        AddReason(reasons, "missing-controller-log");
        return;
    }
    const auto log = ReadBounded(exchange.directory / "controller.log", kMaxFileBytes);
    if (!log) {
        AddReason(reasons, "missing-controller-log");
        return;
    }
    if (!IntegerEquals(reference, "length", static_cast<std::int64_t>(log->size())) ||
        Text(reference, "sha256") != Sha256Hex(*log)) {
        AddReason(reasons, "controller-log-digest");
        return;
    }
    if (log->find(exchange.request.nonce) == std::string::npos)
        AddReason(reasons, "controller-log-unbound");
    // Windows itself records at the next boot that it went down without a shutdown.
    if (IsWindowsLane(exchange.binding.lane) &&
        log->find("Kernel-Power 41 record ") == std::string::npos)
        AddReason(reasons, "unexpected-shutdown-unproven");
}

void CheckStage(const Exchange& exchange,
                std::size_t index,
                const Json& receipt,
                const std::array<std::optional<Json>, 5>& receipts,
                Reasons& reasons) {
    const auto mechanism = exchange.cell.mechanism;
    const auto cut_step = std::string(Fixture::Definition(exchange.cell.id).cut_step);
    const std::string stage(kStages[index]);
    switch (index) {
        case kReady:
            if (Text(receipt, "guest_executable_sha256") !=
                exchange.binding.guest_executable_sha256)
                AddReason(reasons, "guest-executable-mismatch");
            if (!IntegerEquals(receipt, "prepare_exit", 0))
                AddReason(reasons, "nonzero-exit:" + stage);
            if (IsWindowsLane(exchange.binding.lane) &&
                Text(receipt, "guest_toolchain") != exchange.binding.lane)
                AddReason(reasons, "wrong-guest-toolchain");
            break;
        case kCut: {
            const auto pid = receipt.find("guest_pid");
            if (Text(receipt, "cut_step") != cut_step)
                AddReason(reasons, "wrong-cut-step");
            if (!pid->is_number_integer() || pid->get<std::int64_t>() < 1)
                AddReason(reasons, "malformed-receipt:" + stage);
            // Kill and reset need a guest held at the cut; a fault needs none.
            const auto hold = receipt.find("hold");
            if (!hold->is_boolean() || hold->get<bool>() != (mechanism != Mechanism::InjectedFault))
                AddReason(reasons, "hold-mismatch");
            break;
        }
        case kInterruption:
            if (Text(receipt, "mechanism") != MechanismName(mechanism)) {
                AddReason(reasons, "wrong-mechanism");
            } else if (mechanism == Mechanism::InjectedFault) {
                if (Text(receipt, "failed_barrier") != cut_step)
                    AddReason(reasons, "wrong-barrier");
                if (!IntegerEquals(receipt, "arm_exit", 0))
                    AddReason(reasons, "nonzero-exit:" + stage);
            } else if (mechanism == Mechanism::ProcessTermination) {
                const auto& cut = receipts[kCut];
                if (!cut || receipt["terminated_pid"] != (*cut)["guest_pid"])
                    AddReason(reasons, "wrong-terminated-pid");
                if (Text(receipt, "terminated_by") != "controller")
                    AddReason(reasons, "termination-not-controller");
            } else {
                const auto graceful = receipt.find("graceful_shutdown");
                if (!graceful->is_boolean() || graceful->get<bool>())
                    AddReason(reasons, "graceful-shutdown");
                CheckControllerLog(exchange, receipt["controller_log"], reasons);
            }
            break;
        case kInspection: {
            if (!IntegerEquals(receipt, "inspect_exit", 0))
                AddReason(reasons, "nonzero-exit:" + stage);
            const auto pending = receipt.find("recovery_pending");
            if (!pending->is_boolean() || !pending->get<bool>())
                AddReason(reasons, "recovery-not-pending");
            break;
        }
        default:
            if (!IntegerEquals(receipt, "retry_exit", 0))
                AddReason(reasons, "nonzero-exit:" + stage);
            break;
    }
}

// Fault and kill stay within one guest boot. A reset starts a new boot of the same guest on
// the same persistent volume; inspection and retry run in that new boot.
void CheckBoots(const Exchange& exchange,
                const std::array<std::optional<Json>, 5>& receipts,
                Reasons& reasons) {
    if (!std::all_of(receipts.begin(), receipts.end(), [](const auto& r) { return r.has_value(); }))
        return;
    std::array<std::string, 5> boots;
    for (std::size_t i = 0; i < boots.size(); ++i)
        boots[i] = Text(*receipts[i], "boot_id");
    const auto mechanism = exchange.cell.mechanism;
    if (mechanism != Mechanism::AbruptVmReset) {
        if (std::any_of(boots.begin(), boots.end(), [&](const auto& b) { return b != boots[0]; }))
            AddReason(reasons,
                      mechanism == Mechanism::ProcessTermination ? "kill-crossed-boot"
                                                                 : "fault-crossed-boot");
        return;
    }
    if (boots[kReady] != boots[kCut])
        AddReason(reasons, "boot-changed-before-cut");
    if (Text(*receipts[kInterruption], "reset_from_boot") != boots[kCut])
        AddReason(reasons, "reset-from-wrong-boot");
    if (boots[kInterruption] == boots[kCut])
        AddReason(reasons, "reset-same-boot");
    if (boots[kInspection] != boots[kInterruption] || boots[kRetry] != boots[kInterruption])
        AddReason(reasons, "boot-changed-after-reset");
}

void CheckReceipts(const Exchange& exchange, Reasons& reasons) {
    const auto receipt_dir = exchange.directory / "receipts";
    std::set<std::string> expected;
    for (std::size_t i = 0; i < kStages.size(); ++i)
        expected.insert(ReceiptName(i));
    std::error_code ec;
    std::size_t listed = 0;
    for (fs::directory_iterator it(receipt_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (++listed > 2 * kStages.size() || !expected.contains(it->path().filename().string()))
            AddReason(reasons, "unexpected-receipt");
    }
    if (ec)
        AddReason(reasons, "unexpected-receipt");

    std::array<std::optional<Json>, 5> receipts;
    std::string previous = exchange.request.sha256;
    for (std::size_t index = 0; index < kStages.size(); ++index) {
        const std::string stage(kStages[index]);
        const auto path = receipt_dir / ReceiptName(index);
        std::error_code missing;
        if (!fs::exists(fs::symlink_status(path, missing))) {
            AddReason(reasons,
                      index == kCut ? std::string("missing-acknowledgement")
                                    : "missing-receipt:" + stage);
            continue;
        }
        const auto bytes = ReadBounded(path, kMaxJsonBytes);
        auto document = bytes ? ParseStrict(*bytes) : std::nullopt;
        if (!document ||
            !HasExactKeys(*document,
                          ReceiptKeys(index, exchange.cell.mechanism, exchange.binding.lane)) ||
            Text(*document, "schema") != kReceiptSchema || !IsField(Text(*document, "boot_id"))) {
            AddReason(reasons, "malformed-receipt:" + stage);
            continue;
        }
        const auto& receipt = *document;
        if (Text(receipt, "stage") != stage ||
            !IntegerEquals(receipt, "seq", static_cast<std::int64_t>(index + 1)) ||
            Text(receipt, "previous_sha256") != previous)
            AddReason(reasons, "out-of-order");
        previous = Sha256Hex(*bytes);
        if (Text(receipt, "nonce") != exchange.request.nonce)
            AddReason(reasons, "stale-nonce");
        if (Text(receipt, "request_sha256") != exchange.request.sha256)
            AddReason(reasons, "request-digest-mismatch");
        if (Text(receipt, "guest_id") != exchange.binding.guest_id)
            AddReason(reasons, "foreign-guest");
        if (Text(receipt, "volume_id") != exchange.binding.volume_id ||
            Text(receipt, "storage_fingerprint") != exchange.binding.storage_fingerprint)
            AddReason(reasons, "cross-volume");
        if (Text(receipt, "boot_id") == exchange.host.boot_id)
            AddReason(reasons, "guest-is-host");
        CheckStage(exchange, index, receipt, receipts, reasons);
        receipts[index] = std::move(document);
    }
    CheckBoots(exchange, receipts, reasons);
}

// ---------------------------------------------------------------------------------------
// The guest's external trace and images
// ---------------------------------------------------------------------------------------

bool TraceWithinBounds(const fs::path& root) {
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(root, ec)) || ec)
        return false;
    std::size_t files = 0;
    std::uintmax_t bytes = 0;
    fs::recursive_directory_iterator it(root, fs::directory_options::none, ec);
    if (ec)
        return false;
    for (const fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec)
            return false;
        const auto status = it->symlink_status(ec);
        if (ec || fs::is_symlink(status))
            return false;
        if (fs::is_directory(status))
            continue;
        if (!fs::is_regular_file(status))
            return false;
        const auto size = it->file_size(ec);
        if (ec || ++files > kMaxTraceFiles || size > kMaxFileBytes)
            return false;
        bytes += size;
        if (bytes > kMaxTraceBytes)
            return false;
    }
    return !ec;
}

struct TraceLine {
    std::string event;
    std::string detail;
};

std::optional<std::vector<TraceLine>> ReadTrace(const fs::path& file) {
    const auto text = ReadBounded(file, kMaxFileBytes);
    if (!text || text->empty() || text->back() != '\n')
        return std::nullopt;
    std::vector<TraceLine> lines;
    std::size_t start = 0;
    while (start < text->size()) {
        const auto end = text->find('\n', start);
        const auto line = ParseStrict(text->substr(start, end - start));
        start = end + 1;
        if (!line || !HasExactKeys(*line, {"seq", "event", "detail"}) ||
            !IntegerEquals(*line, "seq", static_cast<std::int64_t>(lines.size() + 1)) ||
            !(*line)["event"].is_string() || !(*line)["detail"].is_string())
            return std::nullopt;
        lines.push_back({Text(*line, "event"), Text(*line, "detail")});
    }
    return lines;
}

bool Materialize(const Fixture::TreeImage& image, const fs::path& root) {
    for (const auto& [path, member] : image) {
        const auto file = root / path;
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(member.bytes.data(), static_cast<std::streamsize>(member.bytes.size()));
        if (ec || !out.good())
            return false;
    }
    return true;
}

// Re-derives the pending journal from the interrupted bytes; nothing when they cannot be laid out.
std::optional<bool> PendingFromImage(const Fixture::TreeImage& interrupted) {
    const auto scratch =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("native_recovery_inspect_");
    const auto volume = scratch / "volume";
    const bool materialized = Materialize(interrupted, volume);
    const bool pending = materialized && Luminumbra::Persistence::journal_pending(volume);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    return materialized ? std::optional<bool>(pending) : std::nullopt;
}

void CheckTrace(const Exchange& exchange, Reasons& reasons) {
    const auto& definition = Fixture::Definition(exchange.cell.id);
    const auto fault = exchange.cell.mechanism == Mechanism::InjectedFault;
    const auto root = exchange.directory / "trace";
    if (!TraceWithinBounds(root)) {
        AddReason(reasons, "trace-bounds");
        return;
    }
    const auto lines = ReadTrace(root / "external-trace.jsonl");
    if (!lines) {
        AddReason(reasons, "trace-malformed");
        return;
    }
    std::vector<std::string> expected{"prepare_started", "oracle_ready", "seeded", "arming"};
    const std::size_t cuts = definition.cut_during_recovery ? 2 : 1;
    expected.insert(expected.end(), cuts, "cut_reached");
    // Only an injected fault returns from the cut and records "armed". A guest that was
    // killed or reset at the cut cannot have written it: its presence means a substituted fault.
    if (fault)
        expected.emplace_back("armed");
    expected.insert(expected.end(), {"inspected", "retry_started", "retry_complete"});
    std::vector<std::string> events;
    std::vector<std::string> cut_details;
    for (const auto& line : *lines) {
        events.push_back(line.event);
        if (line.event == "cut_reached")
            cut_details.push_back(line.detail);
    }
    if (events != expected) {
        const bool armed = std::find(events.begin(), events.end(), "armed") != events.end();
        AddReason(reasons, !fault && armed ? "substituted-fault" : "trace-sequence");
        return;
    }
    const auto case_name = std::string(Fixture::CaseName(exchange.cell.id));
    if ((*lines)[0].detail != case_name || (*lines)[3].detail != case_name)
        AddReason(reasons, "trace-case-mismatch");
    if (cut_details.back() != definition.cut_step ||
        (cuts == 2 && cut_details.front() != "before-replace") ||
        (fault && (*lines)[4 + cuts].detail != definition.cut_step))
        AddReason(reasons, "wrong-cut-step");

    Fixture::TreeImage before;
    Fixture::TreeImage oracle;
    Fixture::TreeImage interrupted;
    Fixture::TreeImage after;
    std::string error;
    if (!Fixture::ReadImage(root / "before", before, error) ||
        !Fixture::ReadImage(root / "oracle" / "image", oracle, error) ||
        !Fixture::ReadImage(root / "interrupted", interrupted, error) ||
        !Fixture::ReadImage(root / "after", after, error)) {
        AddReason(reasons, "trace-image");
        return;
    }
    // Re-derive the pending journal from the interrupted bytes instead of trusting a flag.
    const auto pending = PendingFromImage(interrupted);
    if (!pending.has_value()) {
        AddReason(reasons, "trace-image");
        return;
    }
    if (const auto reason = Fixture::CheckInterruptedPreconditions(
            exchange.cell.id, before, interrupted, oracle, *pending);
        !reason.empty())
        AddReason(reasons, reason);
    if (!Fixture::CompareWithOracle(oracle, after).empty())
        AddReason(reasons, "after-differs-from-oracle");
}

// ---------------------------------------------------------------------------------------
// Red control (Windows lanes): the same cell, interrupted the same way on the same guest and
// volume, but with its commit point deliberately broken, must have been refused first.
// ---------------------------------------------------------------------------------------

bool RedControlRecordMatches(const Binding& binding,
                             const HostIdentity& host,
                             const Cell& cell,
                             const Json& record) {
    const std::vector<std::pair<const char*, std::string>> fields{
        {"schema", std::string(kRedControlSchema)},
        {"case", std::string(Fixture::CaseName(cell.id))},
        {"mechanism", std::string(MechanismName(cell.mechanism))},
        {"plan_digest", binding.plan_digest},
        {"lane", binding.lane},
        {"candidate", binding.candidate},
        {"guest_id", binding.guest_id},
        {"guest_executable_sha256", binding.guest_executable_sha256},
        {"volume_id", binding.volume_id},
        {"storage_fingerprint", binding.storage_fingerprint},
        {"controller_id", binding.controller_id},
        {"inspect_reason", std::string(Fixture::kBrokenCommitPointReason)}};
    std::vector<std::string> keys{"boot_before", "boot_after", "inspect_exit", "trace_sha256"};
    for (const auto& [key, value] : fields)
        keys.emplace_back(key);
    if (!HasExactKeys(record, keys) || !IntegerEquals(record, "inspect_exit", 1))
        return false;
    for (const auto& [key, value] : fields)
        if (Text(record, key) != value)
            return false;
    const auto before = Text(record, "boot_before");
    const auto after = Text(record, "boot_after");
    return IsField(before) && IsField(after) && before != host.boot_id && after != host.boot_id &&
           (before != after) == (cell.mechanism == Mechanism::AbruptVmReset);
}

bool RedControlTraceIsRed(const Cell& cell, const fs::path& root) {
    const auto& definition = Fixture::Definition(cell.id);
    const auto lines = ReadTrace(root / "external-trace.jsonl");
    std::vector<std::string> expected{"prepare_started", "oracle_ready", "seeded", "arming"};
    expected.insert(expected.end(), definition.cut_during_recovery ? 2 : 1, "cut_reached");
    expected.emplace_back(Fixture::kCommitPointBrokenEvent);
    if (cell.mechanism == Mechanism::InjectedFault)
        expected.emplace_back("armed");
    std::vector<std::string> events;
    if (lines)
        for (const auto& line : *lines)
            events.push_back(line.event);
    if (events != expected || lines->front().detail != Fixture::CaseName(cell.id))
        return false;
    Fixture::TreeImage before;
    Fixture::TreeImage oracle;
    Fixture::TreeImage interrupted;
    std::string error;
    if (!Fixture::ReadImage(root / "before", before, error) ||
        !Fixture::ReadImage(root / "oracle" / "image", oracle, error) ||
        !Fixture::ReadImage(root / "interrupted", interrupted, error))
        return false;
    // The refusal is derived again from the bytes, not taken from the record.
    const auto pending = PendingFromImage(interrupted);
    return pending.has_value() &&
           Fixture::CheckInterruptedPreconditions(cell.id, before, interrupted, oracle, *pending) ==
               Fixture::kBrokenCommitPointReason;
}

struct RedControl {
    std::string record;
    std::string trace;
};

std::optional<RedControl> ReadRedControl(const Binding& binding,
                                         const HostIdentity& host,
                                         const Cell& cell,
                                         std::string& reason) {
    const auto root = binding.red_control / CellName(cell);
    const auto record = ReadBounded(root / "red-control.json", kMaxJsonBytes);
    if (!record || !TraceWithinBounds(root / "trace")) {
        reason = "red-control-missing";
        return std::nullopt;
    }
    const auto document = ParseStrict(*record);
    const auto trace = ReadBounded(root / "trace" / "external-trace.jsonl", kMaxFileBytes);
    if (!document || !trace || !RedControlRecordMatches(binding, host, cell, *document) ||
        Text(*document, "trace_sha256") != Sha256Hex(*trace) ||
        !RedControlTraceIsRed(cell, root / "trace")) {
        reason = "red-control-not-red";
        return std::nullopt;
    }
    return RedControl{*record, *trace};
}

// The request of one phase. On a Windows lane the cut phase first demands the red control,
// binds its digest into the request and keeps a copy beside it; later phases use that copy.
std::optional<Request> OpenRequest(Binding& binding,
                                   const HostIdentity& host,
                                   const Cell& cell,
                                   const fs::path& directory,
                                   std::size_t phase,
                                   std::string& reason) {
    if (!IsWindowsLane(binding.lane))
        return phase == 0 ? WriteRequest(binding, host, cell, directory, reason)
                          : LoadRequest(binding, host, cell, directory, reason);
    if (phase != 0) {
        const auto record = ReadBounded(directory / "red-control.json", kMaxJsonBytes);
        binding.red_control_sha256 = Sha256Hex(record.value_or(std::string()));
        return LoadRequest(binding, host, cell, directory, reason);
    }
    const auto red = ReadRedControl(binding, host, cell, reason);
    if (!red)
        return std::nullopt;
    binding.red_control_sha256 = Sha256Hex(red->record);
    auto request = WriteRequest(binding, host, cell, directory, reason);
    if (request && (!AtomicWrite(directory / "red-control.json", red->record) ||
                    !AtomicWrite(directory / "red-control-trace.jsonl", red->trace))) {
        reason = "exchange-unwritable";
        return std::nullopt;
    }
    return request;
}

// ---------------------------------------------------------------------------------------
// Verdict
// ---------------------------------------------------------------------------------------

struct Verdict {
    std::string status;
    Reasons reasons;
};

// The time source of a phase. The lab uses the steady clock; the self-tests script one.
class ExchangeClock {
public:
    virtual ~ExchangeClock() = default;
    virtual Clock::time_point Now() = 0;
    virtual void Sleep(Clock::duration duration) = 0;
};

class SteadyExchangeClock final : public ExchangeClock {
public:
    Clock::time_point Now() override {
        return Clock::now();
    }
    void Sleep(Clock::duration duration) override {
        std::this_thread::sleep_for(duration);
    }
};

// True once the phase's receipt, or any later one, exists; false when the deadline passes.
bool AwaitPhase(const fs::path& directory,
                const HostPhase& phase,
                Clock::time_point deadline,
                ExchangeClock& clock) {
    for (;;) {
        for (std::size_t index = phase.receipt; index < kStages.size(); ++index) {
            std::error_code ec;
            if (fs::exists(fs::symlink_status(directory / "receipts" / ReceiptName(index), ec)))
                return true;
        }
        if (clock.Now() >= deadline)
            return false;
        clock.Sleep(kPollInterval);
    }
}

Verdict FinishCell(const Exchange& exchange, std::string_view expired_phase) {
    Verdict verdict;
    if (!expired_phase.empty())
        AddReason(verdict.reasons, "phase-timeout:" + std::string(expired_phase));
    CheckReceipts(exchange, verdict.reasons);
    CheckTrace(exchange, verdict.reasons);
    std::sort(verdict.reasons.begin(), verdict.reasons.end());
    if (!verdict.reasons.empty())
        verdict.status = "blocked";
    else
        verdict.status = exchange.binding.binding_class == "lab" ? "pass" : "diagnostic";
    const Json document{{"schema", kVerdictSchema},
                        {"binding_class", exchange.binding.binding_class},
                        {"case", Fixture::CaseName(exchange.cell.id)},
                        {"mechanism", MechanismName(exchange.cell.mechanism)},
                        {"nonce", exchange.request.nonce},
                        {"request_sha256", exchange.request.sha256},
                        {"status", verdict.status},
                        {"reasons", verdict.reasons}};
    if (!AtomicWrite(exchange.directory / "host-verdict.json", Canonical(document))) {
        verdict.status = "blocked";
        AddReason(verdict.reasons, "verdict-unwritable");
    }
    return verdict;
}

std::string Joined(const Reasons& reasons) {
    std::string out;
    for (const auto& reason : reasons)
        out += (out.empty() ? "" : ", ") + reason;
    return out;
}

// The status of a phase that is not the cell's last word yet.
constexpr std::string_view kContinue = "continue";

// One host phase of one cell, with its own deadline from its own start. Returns "continue"
// when the controller has moved on and a later phase follows; otherwise the cell's verdict,
// written to host-verdict.json. A cell that already has a verdict is refused, not rewritten.
Verdict RunPhase(const Exchange& exchange,
                 std::size_t phase_index,
                 ExchangeClock& clock,
                 std::ostream& log) {
    const auto& phase = kPhases[phase_index];
    const auto label = CellName(exchange.cell) + " phase " + std::string(phase.name);
    std::error_code ec;
    if (fs::exists(fs::symlink_status(exchange.directory / "host-verdict.json", ec))) {
        log << "recovery-lab: " << label << ": blocked, the cell already has a verdict\n";
        return {"blocked", {"cell-concluded"}};
    }
    const auto start = clock.Now();
    if (!AwaitPhase(exchange.directory, phase, start + kPhaseDeadline, clock)) {
        log << "recovery-lab: " << label << ": timed out after " << kPhaseDeadline.count()
            << " s waiting for " << ReceiptName(phase.receipt) << "\n";
        return FinishCell(exchange, phase.name);
    }
    log << "recovery-lab: " << label << ": receipt after "
        << std::chrono::duration_cast<std::chrono::milliseconds>(clock.Now() - start).count()
        << " ms\n";
    if (phase_index + 1 < kPhases.size())
        return {std::string(kContinue), {}};
    return FinishCell(exchange, {});
}

// One phase of one lab cell. Fails closed as blocked without an explicit lab binding.
void RunLabPhase(Fixture::Case id, Mechanism mechanism, std::string_view phase_name) {
    const char* variable = std::getenv(kBindingVariable);
    if (variable == nullptr || *variable == '\0') {
        FAIL() << "blocked: no-lab-binding (" << kBindingVariable
               << " is unset; lab cells never fall back to simulation)";
    }
    std::string reason;
    auto binding = LoadBinding(fs::path(variable), reason);
    if (!binding.has_value()) {
        FAIL() << "blocked: " << reason;
    }
    if (binding->binding_class != "lab") {
        FAIL() << "blocked: binding-not-lab";
    }
    if (binding->lane != "posix" && !IsWindowsLane(binding->lane)) {
        FAIL() << "blocked: unknown-lane:" << binding->lane;
    }
    const auto host = ReadHostIdentity(reason);
    if (!host.has_value()) {
        FAIL() << "blocked: " << reason;
    }
    const auto phase = PhaseIndex(phase_name);
    if (!phase.has_value()) {
        FAIL() << "blocked: unknown-phase:" << phase_name;
    }
    const Cell cell{id, mechanism};
    const auto directory = binding->exchange / CellName(cell);
    const auto request = OpenRequest(*binding, *host, cell, directory, *phase, reason);
    if (!request.has_value()) {
        FAIL() << "blocked: " << reason << " (phase " << phase_name << ")";
    }
    const Exchange exchange{*binding, *host, cell, *request, directory};
    SteadyExchangeClock clock;
    const auto verdict = RunPhase(exchange, *phase, clock, std::cerr);
    if (verdict.status == kContinue)
        return;
    EXPECT_EQ(verdict.status, "pass")
        << CellName(cell) << " phase " << phase_name << ": " << Joined(verdict.reasons);
}

// ---------------------------------------------------------------------------------------
// Synthetic controller for the self-tests: the fixture runs in this process with an
// in-process fault, and the receipts are written here. Its status is strictly diagnostic.
// ---------------------------------------------------------------------------------------

enum class Forgery : std::uint8_t {
    None,
    StaleNonce,             // receipts from the interruption on carry an earlier request's nonce
    ResetSameBoot,          // a "reset" whose guest never left its boot
    CrossVolumeRetry,       // the retry ran against another volume
    MissingAcknowledgement, // the cut was never acknowledged
    KillAcrossBoots,        // a "kill" that was really a reboot
    SubstitutedFault,       // a kill or reset that is really an in-process fault
    OtherToolchain,         // Windows: the guest was built with the other toolchain
    NoUnexpectedShutdown    // Windows: the guest never logged that it lost power
};

struct SyntheticLab {
    fs::path root;
    Binding binding;
    HostIdentity host;
};

SyntheticLab MakeSyntheticLab(const std::string& lane = "posix") {
    SyntheticLab lab;
    lab.root = Luminumbra::TestSupport::CreateUniqueTempDirectory("native_recovery_lab_");
    lab.binding.binding_class = "synthetic";
    lab.binding.plan_digest = Sha256Hex("synthetic plan");
    lab.binding.lane = lane;
    lab.binding.candidate = std::string(40, '0');
    lab.binding.guest_id = "synthetic-guest";
    lab.binding.guest_executable_sha256 = Sha256Hex("synthetic guest executable");
    lab.binding.volume_id = "synthetic-volume";
    lab.binding.storage_fingerprint = "synthetic-storage";
    lab.binding.controller_id = "synthetic-controller";
    lab.binding.exchange = lab.root / "exchange";
    if (IsWindowsLane(lane)) {
        lab.binding.volume_id = "ntfs:" + std::string(32, 'a');
        lab.binding.red_control = lab.root / "red-control";
    }
    lab.host.executable_sha256 = Sha256Hex("synthetic host executable");
    lab.host.boot_id = "synthetic-host-boot";
    return lab;
}

bool DropFinalTraceLine(const fs::path& file) {
    std::string text;
    {
        std::ifstream in(file, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (text.size() < 2 || text.back() != '\n')
        return false;
    const auto cut = text.rfind('\n', text.size() - 2);
    const auto last = text.substr(cut == std::string::npos ? 0 : cut + 1);
    if (last.find("\"armed\"") == std::string::npos)
        return false;
    text.resize(cut == std::string::npos ? 0 : cut + 1);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
    return out.good();
}

// Runs the four fixture phases in this process. For kill and reset the trailing "armed" line
// of the in-process fault is dropped, as a guest held at the cut never writes it.
bool DriveFixture(const SyntheticLab& lab,
                  const Cell& cell,
                  const fs::path& directory,
                  bool keep_armed,
                  std::string& failure) {
    const Fixture::FixturePaths paths{lab.root / "volumes" / CellName(cell), directory / "trace"};
    Fixture::Errors errors;
    const auto run = [&](Fixture::Phase phase) {
        return Fixture::RunPhase(cell.id, phase, Fixture::Interrupt::Fault, paths, errors);
    };
    bool ok = run(Fixture::Phase::Prepare) && run(Fixture::Phase::Arm);
    if (ok && !keep_armed && !DropFinalTraceLine(paths.trace / "external-trace.jsonl")) {
        errors.emplace_back("cannot drop the armed line");
        ok = false;
    }
    ok = ok && run(Fixture::Phase::Inspect) && run(Fixture::Phase::Retry);
    failure = Joined(errors);
    return ok;
}

void PublishReceipts(const SyntheticLab& lab,
                     const Cell& cell,
                     const Request& request,
                     const fs::path& directory,
                     Forgery forgery,
                     const fs::path& receipt_dir) {
    const std::string first_boot = "synthetic-guest-boot-1";
    const std::string second_boot = "synthetic-guest-boot-2";
    const auto cut_step = std::string(Fixture::Definition(cell.id).cut_step);
    constexpr std::int64_t kGuestPid = 4242;
    std::string previous = request.sha256;
    const auto publish = [&](std::size_t index, Json receipt) {
        receipt["schema"] = kReceiptSchema;
        receipt["stage"] = kStages[index];
        receipt["seq"] = index + 1;
        receipt["nonce"] = forgery == Forgery::StaleNonce && index >= kInterruption
                               ? std::string("0123456789abcdef0123456789abcdef")
                               : request.nonce;
        receipt["request_sha256"] = request.sha256;
        receipt["previous_sha256"] = previous;
        receipt["guest_id"] = lab.binding.guest_id;
        receipt["volume_id"] = forgery == Forgery::CrossVolumeRetry && index == kRetry
                                   ? std::string("synthetic-other-volume")
                                   : lab.binding.volume_id;
        receipt["storage_fingerprint"] = lab.binding.storage_fingerprint;
        const auto bytes = Canonical(receipt);
        ASSERT_TRUE(AtomicWrite(receipt_dir / ReceiptName(index), bytes));
        previous = Sha256Hex(bytes);
    };
    const bool windows = IsWindowsLane(lab.binding.lane);
    Json ready{{"boot_id", first_boot},
               {"guest_executable_sha256", lab.binding.guest_executable_sha256},
               {"prepare_exit", 0}};
    if (windows)
        ready["guest_toolchain"] =
            forgery == Forgery::OtherToolchain ? std::string("posix") : lab.binding.lane;
    publish(kReady, ready);
    if (forgery != Forgery::MissingAcknowledgement)
        publish(kCut,
                {{"boot_id", first_boot},
                 {"cut_step", cut_step},
                 {"guest_pid", kGuestPid},
                 {"hold", cell.mechanism != Mechanism::InjectedFault}});
    std::string later_boot = first_boot;
    Json interruption{{"mechanism", MechanismName(cell.mechanism)}};
    if (cell.mechanism == Mechanism::InjectedFault) {
        interruption["failed_barrier"] = cut_step;
        interruption["arm_exit"] = 0;
    } else if (cell.mechanism == Mechanism::ProcessTermination) {
        if (forgery == Forgery::KillAcrossBoots)
            later_boot = second_boot;
        interruption["terminated_pid"] = kGuestPid;
        interruption["terminated_by"] = "controller";
    } else {
        if (forgery != Forgery::ResetSameBoot)
            later_boot = second_boot;
        auto log = "synthetic controller log\nnonce " + request.nonce + "\nreset " + first_boot +
                   " -> " + later_boot + "\n";
        if (windows && forgery != Forgery::NoUnexpectedShutdown)
            log += "Kernel-Power 41 record 7\n";
        ASSERT_TRUE(AtomicWrite(directory / "controller.log", log));
        interruption["reset_from_boot"] = first_boot;
        interruption["graceful_shutdown"] = false;
        interruption["controller_log"] = {
            {"path", "controller.log"}, {"length", log.size()}, {"sha256", Sha256Hex(log)}};
    }
    interruption["boot_id"] = later_boot;
    publish(kInterruption, interruption);
    publish(kInspection,
            {{"boot_id", later_boot}, {"inspect_exit", 0}, {"recovery_pending", true}});
    publish(kRetry, {{"boot_id", later_boot}, {"retry_exit", 0}});
}

// Follows the host phases in order, as their separate CTests would: the cut phase's request
// is the one written before the controller ran, and every later phase reloads it.
std::optional<Verdict> FollowPhases(const SyntheticLab& lab,
                                    const Cell& cell,
                                    const Request& written,
                                    ExchangeClock& clock,
                                    std::ostream& log) {
    const auto directory = lab.binding.exchange / CellName(cell);
    for (std::size_t phase = 0; phase < kPhases.size(); ++phase) {
        std::string reason;
        auto binding = lab.binding;
        auto request = phase == 0 ? std::optional<Request>(written)
                                  : OpenRequest(binding, lab.host, cell, directory, phase, reason);
        if (!request.has_value()) {
            ADD_FAILURE() << CellName(cell) << " phase " << kPhases[phase].name << ": " << reason;
            return std::nullopt;
        }
        const Exchange exchange{lab.binding, lab.host, cell, *request, directory};
        auto verdict = RunPhase(exchange, phase, clock, log);
        if (verdict.status != kContinue)
            return verdict;
    }
    ADD_FAILURE() << CellName(cell) << ": the verdict phase returned no verdict";
    return std::nullopt;
}

// Writes the request and runs the fixture, then publishes the receipts into receipt_dir.
std::optional<Request> PrepareSyntheticCell(const SyntheticLab& lab,
                                            const Cell& cell,
                                            Forgery forgery,
                                            const fs::path& receipt_dir) {
    std::string reason;
    const auto directory = lab.binding.exchange / CellName(cell);
    auto binding = lab.binding;
    const auto request = OpenRequest(binding, lab.host, cell, directory, 0, reason);
    if (!request.has_value()) {
        ADD_FAILURE() << CellName(cell) << ": " << reason;
        return std::nullopt;
    }
    const bool keep_armed =
        cell.mechanism == Mechanism::InjectedFault || forgery == Forgery::SubstitutedFault;
    std::string failure;
    if (!DriveFixture(lab, cell, directory, keep_armed, failure)) {
        ADD_FAILURE() << CellName(cell) << ": fixture: " << failure;
        return std::nullopt;
    }
    std::error_code ec;
    fs::create_directories(receipt_dir, ec);
    PublishReceipts(lab, cell, *request, directory, forgery, receipt_dir);
    return request;
}

std::optional<Verdict>
RunSyntheticCell(const SyntheticLab& lab, const Cell& cell, Forgery forgery) {
    const auto directory = lab.binding.exchange / CellName(cell);
    const auto request = PrepareSyntheticCell(lab, cell, forgery, directory / "receipts");
    if (!request.has_value())
        return std::nullopt;
    SteadyExchangeClock clock;
    std::ostringstream log;
    return FollowPhases(lab, cell, *request, clock, log);
}

// Virtual time for the phase self-tests: Sleep advances it and fires the controller's
// scheduled publications that have come due.
class ScriptedClock final : public ExchangeClock {
public:
    void At(Clock::duration when, std::function<void()> action) {
        events_.emplace_back(when, std::move(action));
        std::stable_sort(events_.begin() + static_cast<std::ptrdiff_t>(next_),
                         events_.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    Clock::time_point Now() override {
        return now_;
    }
    void Sleep(Clock::duration duration) override {
        now_ += duration;
        Fire();
    }
    void Fire() {
        while (next_ < events_.size() && Elapsed() >= events_[next_].first)
            events_[next_++].second();
    }
    Clock::duration Elapsed() const {
        return now_ - Clock::time_point{};
    }

private:
    Clock::time_point now_{};
    std::vector<std::pair<Clock::duration, std::function<void()>>> events_;
    std::size_t next_ = 0;
};

// A synthetic reset cell whose receipts are held back and published on the scripted clock.
// A negative time never publishes that receipt.
struct ScriptedReset {
    Cell cell{Fixture::Case::AbortPreviousCommit, Mechanism::AbruptVmReset};
    fs::path directory;
    std::optional<Request> request;
};

ScriptedReset ScheduleReset(const SyntheticLab& lab,
                            ScriptedClock& clock,
                            const std::array<std::chrono::seconds, 5>& publish_at) {
    ScriptedReset scripted;
    scripted.directory = lab.binding.exchange / CellName(scripted.cell);
    const auto held = lab.root / "held" / CellName(scripted.cell);
    scripted.request = PrepareSyntheticCell(lab, scripted.cell, Forgery::None, held);
    for (std::size_t index = 0; index < publish_at.size(); ++index) {
        if (publish_at[index].count() < 0)
            continue;
        clock.At(publish_at[index], [held, directory = scripted.directory, index] {
            std::error_code ec;
            fs::rename(held / ReceiptName(index), directory / "receipts" / ReceiptName(index), ec);
            ASSERT_FALSE(ec) << ReceiptName(index);
        });
    }
    clock.Fire();
    return scripted;
}

struct LabScope {
    SyntheticLab lab;
    explicit LabScope(const std::string& lane = "posix")
        : lab(MakeSyntheticLab(lane)) {}
    LabScope(const LabScope&) = delete;
    LabScope& operator=(const LabScope&) = delete;
    ~LabScope() {
        std::error_code ec;
        fs::remove_all(lab.root, ec);
    }
};

TEST(NativeRecoveryController, SyntheticExchangeIsStrictlyDiagnostic) {
    const LabScope scope;
    const auto& lab = scope.lab;
    // All six cases under all three mechanisms. A synthetic binding can never pass.
    for (const auto id : Fixture::kAllCases) {
        for (const auto mechanism : kAllMechanisms) {
            const Cell cell{id, mechanism};
            const auto verdict = RunSyntheticCell(lab, cell, Forgery::None);
            if (!verdict.has_value()) {
                FAIL() << CellName(cell) << ": no verdict";
            }
            EXPECT_EQ(verdict->status, "diagnostic")
                << CellName(cell) << ": " << Joined(verdict->reasons);
            const auto written = ReadBounded(
                lab.binding.exchange / CellName(cell) / "host-verdict.json", kMaxJsonBytes);
            const auto parsed = written ? ParseStrict(*written) : std::nullopt;
            if (!parsed.has_value()) {
                FAIL() << CellName(cell) << ": host verdict unreadable";
            }
            EXPECT_EQ(Text(*parsed, "status"), "diagnostic");
            EXPECT_EQ(Text(*parsed, "binding_class"), "synthetic");
        }
    }
}

TEST(NativeRecoveryController, LabCannotReplayACutOrSubstituteAKill) {
    const LabScope scope;
    const auto& lab = scope.lab;
    struct Forged {
        Forgery forgery;
        Mechanism mechanism;
        const char* reason;
    };
    // Negative inputs first: each forged exchange must block with its own reason.
    const std::array<Forged, 6> forged{{
        {Forgery::StaleNonce, Mechanism::ProcessTermination, "stale-nonce"},
        {Forgery::ResetSameBoot, Mechanism::AbruptVmReset, "reset-same-boot"},
        {Forgery::CrossVolumeRetry, Mechanism::AbruptVmReset, "cross-volume"},
        {Forgery::MissingAcknowledgement, Mechanism::ProcessTermination, "missing-acknowledgement"},
        {Forgery::KillAcrossBoots, Mechanism::ProcessTermination, "kill-crossed-boot"},
        {Forgery::SubstitutedFault, Mechanism::ProcessTermination, "substituted-fault"},
    }};
    for (const auto& item : forged) {
        const LabScope forged_scope;
        const Cell cell{Fixture::Case::AbortPreviousCommit, item.mechanism};
        const auto verdict = RunSyntheticCell(forged_scope.lab, cell, item.forgery);
        if (!verdict.has_value()) {
            FAIL() << item.reason << ": no verdict";
        }
        EXPECT_EQ(verdict->status, "blocked") << item.reason;
        EXPECT_NE(std::find(verdict->reasons.begin(), verdict->reasons.end(), item.reason),
                  verdict->reasons.end())
            << item.reason << " not among: " << Joined(verdict->reasons);
    }
    // A cell directory that already exists could hold an earlier cut's receipts: refused.
    const Cell reused{Fixture::Case::AbortPreviousCommit, Mechanism::ProcessTermination};
    std::string reason;
    const auto directory = lab.binding.exchange / CellName(reused);
    ASSERT_TRUE(WriteRequest(lab.binding, lab.host, reused, directory, reason).has_value());
    EXPECT_FALSE(WriteRequest(lab.binding, lab.host, reused, directory, reason).has_value());
    EXPECT_EQ(reason, "stale-cell");
    // Then the passing case: the honest exchanges are accepted, and stay diagnostic.
    for (const auto mechanism : {Mechanism::ProcessTermination, Mechanism::AbruptVmReset}) {
        const Cell cell{Fixture::Case::AbortInitialCreation, mechanism};
        const auto verdict = RunSyntheticCell(lab, cell, Forgery::None);
        if (!verdict.has_value()) {
            FAIL() << CellName(cell) << ": no verdict";
        }
        EXPECT_EQ(verdict->status, "diagnostic") << Joined(verdict->reasons);
    }
}

// Detector for the phase split. A reset that takes 45 s and a boot that takes 45 s exceed any
// single 60 s budget for the whole exchange; with a deadline per phase the cell completes.
TEST(NativeRecoveryController, EachPhaseHasItsOwnDeadline) {
    const LabScope scope;
    ScriptedClock clock;
    using std::chrono::seconds;
    // ready, cut acknowledged, then a 45 s reset, a 45 s boot and inspection, and the retry.
    const auto scripted = ScheduleReset(
        scope.lab, clock, {seconds(1), seconds(2), seconds(47), seconds(92), seconds(97)});
    if (!scripted.request.has_value()) {
        FAIL() << "no request";
    }
    std::ostringstream log;
    const auto verdict = FollowPhases(scope.lab, scripted.cell, *scripted.request, clock, log);
    if (!verdict.has_value()) {
        FAIL() << "no verdict\n" << log.str();
    }
    EXPECT_EQ(verdict->status, "diagnostic") << Joined(verdict->reasons) << "\n" << log.str();
    EXPECT_GT(clock.Elapsed(), seconds(60)) << "the exchange must outlast any single budget";
    EXPECT_EQ(log.str().find("timed out"), std::string::npos) << log.str();
}

// The verdict file of a cell whose inspection phase timed out: blocked, for this nonce, and
// naming the phase. Returns its bytes, or nothing when unreadable.
std::optional<std::string> ExpectInspectionTimeoutVerdict(const ScriptedReset& scripted,
                                                          const Request& request) {
    const auto written = ReadBounded(scripted.directory / "host-verdict.json", kMaxJsonBytes);
    const auto parsed = written ? ParseStrict(*written) : std::nullopt;
    if (!parsed.has_value() || !parsed->contains("reasons")) {
        ADD_FAILURE() << "host verdict unreadable";
        return std::nullopt;
    }
    EXPECT_EQ(Text(*parsed, "status"), "blocked");
    EXPECT_EQ(Text(*parsed, "nonce"), request.nonce);
    const auto& reasons = parsed->at("reasons");
    EXPECT_NE(std::find(reasons.begin(), reasons.end(), "phase-timeout:inspection"), reasons.end());
    return written;
}

// A phase whose receipt never comes still times out on its own deadline, names itself in the
// verdict and the log, and every later phase refuses the concluded cell as blocked.
TEST(NativeRecoveryController, AStalledPhaseTimesOutAndNamesIt) {
    const LabScope scope;
    const auto& lab = scope.lab;
    ScriptedClock clock;
    using std::chrono::seconds;
    // The guest never comes back for inspection after the reset.
    const auto scripted =
        ScheduleReset(lab, clock, {seconds(1), seconds(2), seconds(47), seconds(-1), seconds(-1)});
    if (!scripted.request.has_value()) {
        FAIL() << "no request";
    }
    std::ostringstream log;
    const auto verdict = FollowPhases(lab, scripted.cell, *scripted.request, clock, log);
    if (!verdict.has_value()) {
        FAIL() << "no verdict\n" << log.str();
    }
    EXPECT_EQ(verdict->status, "blocked");
    EXPECT_NE(
        std::find(verdict->reasons.begin(), verdict->reasons.end(), "phase-timeout:inspection"),
        verdict->reasons.end())
        << Joined(verdict->reasons);
    EXPECT_NE(log.str().find("phase inspection: timed out"), std::string::npos) << log.str();
    // The inspection phase began when the interruption receipt arrived and had its own budget.
    EXPECT_GE(clock.Elapsed(), seconds(47) + kPhaseDeadline);
    EXPECT_LT(clock.Elapsed(), seconds(47) + kPhaseDeadline + seconds(1));
    const auto written = ExpectInspectionTimeoutVerdict(scripted, *scripted.request);

    // The verdict phase still runs, and refuses the concluded cell without rewriting it.
    std::string reason;
    const auto reloaded =
        LoadRequest(lab.binding, lab.host, scripted.cell, scripted.directory, reason);
    if (!reloaded.has_value()) {
        FAIL() << reason;
    }
    EXPECT_EQ(reloaded->nonce, scripted.request->nonce);
    const Exchange exchange{lab.binding, lab.host, scripted.cell, *reloaded, scripted.directory};
    std::ostringstream later_log;
    const auto later = RunPhase(exchange, kPhases.size() - 1, clock, later_log);
    EXPECT_EQ(later.status, "blocked");
    EXPECT_EQ(later.reasons, Reasons{"cell-concluded"});
    EXPECT_EQ(ReadBounded(scripted.directory / "host-verdict.json", kMaxJsonBytes), written);
}

// Only the cut phase mints a nonce. A later phase without the cut phase's request, or with a
// request this host would not have written for the cell, is refused.
TEST(NativeRecoveryController, LaterPhasesNeverMintANonce) {
    const LabScope scope;
    const auto& lab = scope.lab;
    const Cell cell{Fixture::Case::AbsentCreate, Mechanism::AbruptVmReset};
    const auto directory = lab.binding.exchange / CellName(cell);
    std::string reason;
    EXPECT_FALSE(LoadRequest(lab.binding, lab.host, cell, directory, reason).has_value());
    EXPECT_EQ(reason, "missing-request");
    const auto written = WriteRequest(lab.binding, lab.host, cell, directory, reason);
    const auto loaded = LoadRequest(lab.binding, lab.host, cell, directory, reason);
    if (!written.has_value() || !loaded.has_value()) {
        FAIL() << reason;
    }
    EXPECT_EQ(loaded->nonce, written->nonce);
    EXPECT_EQ(loaded->sha256, written->sha256);
    // Another host boot, or another cell, would not have written this request.
    auto rebooted = lab.host;
    rebooted.boot_id = "another-host-boot";
    EXPECT_FALSE(LoadRequest(lab.binding, rebooted, cell, directory, reason).has_value());
    EXPECT_EQ(reason, "request-mismatch");
    const Cell other{Fixture::Case::AbsentCreate, Mechanism::ProcessTermination};
    EXPECT_FALSE(LoadRequest(lab.binding, lab.host, other, directory, reason).has_value());
    EXPECT_EQ(reason, "request-mismatch");
}

// Runs the red control in this process and records it as the lab controller would. With a
// sound commit point it is a control that does not show red.
void PublishRedControl(const SyntheticLab& lab,
                       const Cell& cell,
                       Fixture::CommitPoint commit_point = Fixture::CommitPoint::Broken) {
    const auto root = lab.binding.red_control / CellName(cell);
    const Fixture::FixturePaths paths{lab.root / "red-volumes" / CellName(cell), root / "trace"};
    const auto trace_file = paths.trace / "external-trace.jsonl";
    std::error_code ec;
    fs::create_directories(root, ec);
    Fixture::Errors errors;
    const auto run = [&](Fixture::Phase phase) {
        return Fixture::RunPhase(
            cell.id, phase, Fixture::Interrupt::Fault, commit_point, paths, errors);
    };
    ASSERT_TRUE(run(Fixture::Phase::Prepare) && run(Fixture::Phase::Arm)) << Joined(errors);
    if (cell.mechanism != Mechanism::InjectedFault) {
        ASSERT_TRUE(DropFinalTraceLine(trace_file));
    }
    ASSERT_EQ(run(Fixture::Phase::Inspect), commit_point == Fixture::CommitPoint::Sound);
    const auto trace = ReadBounded(trace_file, kMaxFileBytes);
    ASSERT_TRUE(trace.has_value());
    const bool reset = cell.mechanism == Mechanism::AbruptVmReset;
    const Json record{{"schema", kRedControlSchema},
                      {"case", Fixture::CaseName(cell.id)},
                      {"mechanism", MechanismName(cell.mechanism)},
                      {"plan_digest", lab.binding.plan_digest},
                      {"lane", lab.binding.lane},
                      {"candidate", lab.binding.candidate},
                      {"guest_id", lab.binding.guest_id},
                      {"guest_executable_sha256", lab.binding.guest_executable_sha256},
                      {"volume_id", lab.binding.volume_id},
                      {"storage_fingerprint", lab.binding.storage_fingerprint},
                      {"controller_id", lab.binding.controller_id},
                      {"boot_before", "synthetic-red-boot-1"},
                      {"boot_after", reset ? "synthetic-red-boot-2" : "synthetic-red-boot-1"},
                      {"inspect_exit", 1},
                      {"inspect_reason", Fixture::kBrokenCommitPointReason},
                      {"trace_sha256", Sha256Hex(*trace)}};
    ASSERT_TRUE(AtomicWrite(root / "red-control.json", Canonical(record)));
}

// A Windows cell starts only after its own red control was refused for the right reason.
TEST(NativeRecoveryController, AWindowsCellNeedsItsRedControlFirst) {
    const LabScope scope("windows-msvc");
    const auto& lab = scope.lab;
    const Cell cell{Fixture::Case::CleanupCommittedJournal, Mechanism::AbruptVmReset};
    const auto directory = lab.binding.exchange / CellName(cell);
    const auto refused = [&](const Cell& asked) {
        std::string reason;
        auto binding = lab.binding;
        const auto target = lab.binding.exchange / CellName(asked);
        EXPECT_FALSE(OpenRequest(binding, lab.host, asked, target, 0, reason).has_value());
        EXPECT_FALSE(fs::exists(target)) << "no request may be minted";
        return reason;
    };
    EXPECT_EQ(refused(cell), "red-control-missing");
    ASSERT_NO_FATAL_FAILURE(PublishRedControl(lab, cell, Fixture::CommitPoint::Sound));
    EXPECT_EQ(refused(cell), "red-control-not-red");

    // Another cell's control does not stand in for this one.
    const Cell other{Fixture::Case::CleanupCommittedJournal, Mechanism::ProcessTermination};
    ASSERT_NO_FATAL_FAILURE(PublishRedControl(lab, other));
    std::error_code ec;
    fs::remove_all(lab.binding.red_control / CellName(cell), ec);
    fs::copy(lab.binding.red_control / CellName(other),
             lab.binding.red_control / CellName(cell),
             fs::copy_options::recursive,
             ec);
    ASSERT_FALSE(ec);
    EXPECT_EQ(refused(cell), "red-control-not-red");

    fs::remove_all(lab.binding.red_control / CellName(cell), ec);
    fs::remove_all(lab.root / "red-volumes" / CellName(cell), ec);
    ASSERT_NO_FATAL_FAILURE(PublishRedControl(lab, cell));
    std::string reason;
    auto binding = lab.binding;
    ASSERT_TRUE(OpenRequest(binding, lab.host, cell, directory, 0, reason).has_value()) << reason;
    // A later phase refuses a record that was changed after the request bound it.
    EXPECT_TRUE(OpenRequest(binding, lab.host, cell, directory, 1, reason).has_value()) << reason;
    ASSERT_TRUE(AtomicWrite(directory / "red-control.json", "{}\n"));
    EXPECT_FALSE(OpenRequest(binding, lab.host, cell, directory, 1, reason).has_value());
    EXPECT_EQ(reason, "request-mismatch");
}

// Every cell holds on a Windows lane with honest synthetic receipts, and stays diagnostic. The
// lanes differ only in the names they bind, so the cells alternate between them.
TEST(NativeRecoveryController, WindowsLanesRunTheSameCells) {
    const LabScope msvc("windows-msvc");
    const LabScope ucrt64("windows-ucrt64");
    bool useMsvc = true;
    for (const auto id : Fixture::kAllCases) {
        for (const auto mechanism : kAllMechanisms) {
            const SyntheticLab& lab = useMsvc ? msvc.lab : ucrt64.lab;
            const Cell cell{id, mechanism};
            SCOPED_TRACE(std::string(useMsvc ? "windows-msvc " : "windows-ucrt64 ") +
                         CellName(cell));
            useMsvc = !useMsvc;
            ASSERT_NO_FATAL_FAILURE(PublishRedControl(lab, cell));
            const auto verdict = RunSyntheticCell(lab, cell, Forgery::None);
            ASSERT_TRUE(verdict.has_value());
            EXPECT_EQ(verdict->status, "diagnostic") << Joined(verdict->reasons);
        }
    }
}

TEST(NativeRecoveryController, WindowsEvidenceNamesItsToolchainAndItsPowerLoss) {
    const std::array<std::pair<Forgery, const char*>, 2> forged{{
        {Forgery::OtherToolchain, "wrong-guest-toolchain"},
        {Forgery::NoUnexpectedShutdown, "unexpected-shutdown-unproven"},
    }};
    for (const auto& [forgery, reason] : forged) {
        SCOPED_TRACE(reason);
        const LabScope scope("windows-ucrt64");
        const Cell cell{Fixture::Case::AbortPreviousCommit, Mechanism::AbruptVmReset};
        ASSERT_NO_FATAL_FAILURE(PublishRedControl(scope.lab, cell));
        const auto verdict = RunSyntheticCell(scope.lab, cell, forgery);
        ASSERT_TRUE(verdict.has_value());
        EXPECT_EQ(verdict->status, "blocked");
        EXPECT_EQ(verdict->reasons, Reasons{reason});
    }
}

TEST(NativeRecoveryController, AWindowsBindingNamesItsRedControlAndAnNtfsVolume) {
    const LabScope scope("windows-msvc");
    const auto file = scope.lab.root / "binding.json";
    const auto load = [&](const Json& document) {
        std::string reason;
        EXPECT_TRUE(AtomicWrite(file, Canonical(document)));
        const auto binding = LoadBinding(file, reason);
        return binding ? "loaded:" + binding->lane : reason;
    };
    const auto& binding = scope.lab.binding;
    Json document{{"schema", kBindingSchema},
                  {"class", "lab"},
                  {"plan_digest", binding.plan_digest},
                  {"lane", binding.lane},
                  {"candidate", binding.candidate},
                  {"exchange", binding.exchange.string()},
                  {"guest_id", binding.guest_id},
                  {"guest_executable_sha256", binding.guest_executable_sha256},
                  {"volume_id", binding.volume_id},
                  {"storage_fingerprint", binding.storage_fingerprint},
                  {"controller_id", binding.controller_id}};
    EXPECT_EQ(load(document), "malformed-binding");
    document["red_control"] = binding.red_control.string();
    EXPECT_EQ(load(document), "loaded:windows-msvc");
    document["volume_id"] = "fat32-volume";
    EXPECT_EQ(load(document), "volume-not-ntfs");
    // The Linux binding keeps exactly its former keys.
    document["lane"] = "posix";
    EXPECT_EQ(load(document), "malformed-binding");
    document.erase("red_control");
    EXPECT_EQ(load(document), "loaded:posix");
}

} // namespace

// The eighteen lab cells, each in four host phases. Each phase is selected by exactly one
// CTest, in order; none runs without a binding. The verdict phase keeps the cell's selector.
// clang-format off
#define LUM_RECOVERY_LAB_CELL(case_name, case_id, mechanism_name, mechanism_id) \
    TEST(RecoveryQualification_##case_name, mechanism_name##_cut) { RunLabPhase(Fixture::Case::case_id, Mechanism::mechanism_id, "cut"); } \
    TEST(RecoveryQualification_##case_name, mechanism_name##_interruption) { RunLabPhase(Fixture::Case::case_id, Mechanism::mechanism_id, "interruption"); } \
    TEST(RecoveryQualification_##case_name, mechanism_name##_inspection) { RunLabPhase(Fixture::Case::case_id, Mechanism::mechanism_id, "inspection"); } \
    TEST(RecoveryQualification_##case_name, mechanism_name) { RunLabPhase(Fixture::Case::case_id, Mechanism::mechanism_id, "verdict"); }

LUM_RECOVERY_LAB_CELL(matching_restore, MatchingRestore, injected_fault, InjectedFault)
LUM_RECOVERY_LAB_CELL(matching_restore, MatchingRestore, process_termination, ProcessTermination)
LUM_RECOVERY_LAB_CELL(matching_restore, MatchingRestore, abrupt_vm_reset, AbruptVmReset)
LUM_RECOVERY_LAB_CELL(absent_create, AbsentCreate, injected_fault, InjectedFault)
LUM_RECOVERY_LAB_CELL(absent_create, AbsentCreate, process_termination, ProcessTermination)
LUM_RECOVERY_LAB_CELL(absent_create, AbsentCreate, abrupt_vm_reset, AbruptVmReset)
LUM_RECOVERY_LAB_CELL(abort_previous_commit, AbortPreviousCommit, injected_fault, InjectedFault)
LUM_RECOVERY_LAB_CELL(abort_previous_commit, AbortPreviousCommit, process_termination, ProcessTermination)
LUM_RECOVERY_LAB_CELL(abort_previous_commit, AbortPreviousCommit, abrupt_vm_reset, AbruptVmReset)
LUM_RECOVERY_LAB_CELL(abort_initial_creation, AbortInitialCreation, injected_fault, InjectedFault)
LUM_RECOVERY_LAB_CELL(abort_initial_creation, AbortInitialCreation, process_termination, ProcessTermination)
LUM_RECOVERY_LAB_CELL(abort_initial_creation, AbortInitialCreation, abrupt_vm_reset, AbruptVmReset)
LUM_RECOVERY_LAB_CELL(cleanup_committed_journal, CleanupCommittedJournal, injected_fault, InjectedFault)
LUM_RECOVERY_LAB_CELL(cleanup_committed_journal, CleanupCommittedJournal, process_termination, ProcessTermination)
LUM_RECOVERY_LAB_CELL(cleanup_committed_journal, CleanupCommittedJournal, abrupt_vm_reset, AbruptVmReset)
LUM_RECOVERY_LAB_CELL(cleanup_directory_retirement, CleanupDirectoryRetirement, injected_fault, InjectedFault)
LUM_RECOVERY_LAB_CELL(cleanup_directory_retirement, CleanupDirectoryRetirement, process_termination, ProcessTermination)
LUM_RECOVERY_LAB_CELL(cleanup_directory_retirement, CleanupDirectoryRetirement, abrupt_vm_reset, AbruptVmReset)
// clang-format on

#undef LUM_RECOVERY_LAB_CELL
