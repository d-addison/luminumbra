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
// The host test stays alive for the whole exchange and never kills, resets or simulates
// anything itself. The synthetic exchange in NativeRecoveryController.* drives the fixture in
// this process and can only ever be diagnostic.
//
// Scope: the Linux/POSIX model only. Windows guests are a named follow-up; their seams are
// the lane check in RunLabCell and the host identity below, neither exercised here.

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
#include <initializer_list>
#include <iterator>
#include <optional>
#include <random>
#include <set>
#include <span>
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
constexpr std::string_view kVerdictSchema = "luminumbra.recovery_lab_host_verdict.v1";

// Parse bounds shared with the evidence reader.
constexpr std::uintmax_t kMaxJsonBytes = 64 * 1024;
constexpr std::uintmax_t kMaxFileBytes = 1024 * 1024;
constexpr std::uintmax_t kMaxTraceBytes = 64ull * 1024 * 1024;
constexpr std::size_t kMaxTraceFiles = 512;
constexpr std::size_t kMaxFieldLength = 200;
// Inside the 60 s CTest timeout of the recovery worker guard, measured from test start.
constexpr auto kExchangeDeadline = std::chrono::seconds(50);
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
};

std::optional<Binding> LoadBinding(const fs::path& file, std::string& reason) {
    const auto bytes = ReadBounded(file, kMaxJsonBytes);
    const auto document = bytes ? ParseStrict(*bytes) : std::nullopt;
    const std::vector<std::string> keys{"schema",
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
    return binding;
}

struct HostIdentity {
    std::string executable_sha256;
    std::string boot_id;
};

std::optional<HostIdentity> ReadHostIdentity(std::string& reason) {
#if defined(_WIN32)
    // Windows seam: the module path and boot identity of a Windows host are a follow-up.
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
    const Json document{{"schema", kRequestSchema},
                        {"binding_class", binding.binding_class},
                        {"plan_digest", binding.plan_digest},
                        {"lane", binding.lane},
                        {"nonce", request.nonce},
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
    request.bytes = Canonical(document);
    request.sha256 = Sha256Hex(request.bytes);
    if (!AtomicWrite(directory / "request.json", request.bytes)) {
        reason = "exchange-unwritable";
        return std::nullopt;
    }
    return request;
}

// ---------------------------------------------------------------------------------------
// Receipts
// ---------------------------------------------------------------------------------------

std::vector<std::string> ReceiptKeys(std::size_t index, Mechanism mechanism) {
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
        if (!document || !HasExactKeys(*document, ReceiptKeys(index, exchange.cell.mechanism)) ||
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
    const auto scratch =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("native_recovery_inspect_");
    const auto volume = scratch / "volume";
    const bool materialized = Materialize(interrupted, volume);
    const bool pending = materialized && Luminumbra::Persistence::journal_pending(volume);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    if (!materialized) {
        AddReason(reasons, "trace-image");
        return;
    }
    if (const auto reason = Fixture::CheckInterruptedPreconditions(
            exchange.cell.id, before, interrupted, oracle, pending);
        !reason.empty())
        AddReason(reasons, reason);
    if (!Fixture::CompareWithOracle(oracle, after).empty())
        AddReason(reasons, "after-differs-from-oracle");
}

// ---------------------------------------------------------------------------------------
// Verdict
// ---------------------------------------------------------------------------------------

struct Verdict {
    std::string status;
    Reasons reasons;
};

void AwaitFinalReceipt(const fs::path& directory, Clock::time_point deadline) {
    const auto final_receipt = directory / "receipts" / ReceiptName(kRetry);
    for (;;) {
        std::error_code ec;
        if (fs::exists(fs::symlink_status(final_receipt, ec)) || Clock::now() >= deadline)
            return;
        std::this_thread::sleep_for(kPollInterval);
    }
}

Verdict FinishCell(const Exchange& exchange, Clock::time_point deadline) {
    AwaitFinalReceipt(exchange.directory, deadline);
    Verdict verdict;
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

// One lab cell. Fails closed as blocked without an explicit lab binding.
void RunLabCell(Fixture::Case id, Mechanism mechanism) {
    const auto start = Clock::now();
    const char* variable = std::getenv(kBindingVariable);
    if (variable == nullptr || *variable == '\0') {
        FAIL() << "blocked: no-lab-binding (" << kBindingVariable
               << " is unset; lab cells never fall back to simulation)";
    }
    std::string reason;
    const auto binding = LoadBinding(fs::path(variable), reason);
    if (!binding.has_value()) {
        FAIL() << "blocked: " << reason;
    }
    if (binding->binding_class != "lab") {
        FAIL() << "blocked: binding-not-lab";
    }
    if (binding->lane != "posix") {
        FAIL() << "blocked: windows-guest-seam (only the Linux model is qualified)";
    }
    const auto host = ReadHostIdentity(reason);
    if (!host.has_value()) {
        FAIL() << "blocked: " << reason;
    }
    const Cell cell{id, mechanism};
    const auto directory = binding->exchange / CellName(cell);
    const auto request = WriteRequest(*binding, *host, cell, directory, reason);
    if (!request.has_value()) {
        FAIL() << "blocked: " << reason;
    }
    const Exchange exchange{*binding, *host, cell, *request, directory};
    const auto verdict = FinishCell(exchange, start + kExchangeDeadline);
    EXPECT_EQ(verdict.status, "pass") << CellName(cell) << ": " << Joined(verdict.reasons);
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
    SubstitutedFault        // a kill or reset that is really an in-process fault
};

struct SyntheticLab {
    fs::path root;
    Binding binding;
    HostIdentity host;
};

SyntheticLab MakeSyntheticLab() {
    SyntheticLab lab;
    lab.root = Luminumbra::TestSupport::CreateUniqueTempDirectory("native_recovery_lab_");
    lab.binding.binding_class = "synthetic";
    lab.binding.plan_digest = Sha256Hex("synthetic plan");
    lab.binding.lane = "posix";
    lab.binding.candidate = std::string(40, '0');
    lab.binding.guest_id = "synthetic-guest";
    lab.binding.guest_executable_sha256 = Sha256Hex("synthetic guest executable");
    lab.binding.volume_id = "synthetic-volume";
    lab.binding.storage_fingerprint = "synthetic-storage";
    lab.binding.controller_id = "synthetic-controller";
    lab.binding.exchange = lab.root / "exchange";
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
                     Forgery forgery) {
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
        ASSERT_TRUE(AtomicWrite(directory / "receipts" / ReceiptName(index), bytes));
        previous = Sha256Hex(bytes);
    };
    publish(kReady,
            {{"boot_id", first_boot},
             {"guest_executable_sha256", lab.binding.guest_executable_sha256},
             {"prepare_exit", 0}});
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
        const auto log = "synthetic controller log\nnonce " + request.nonce + "\nreset " +
                         first_boot + " -> " + later_boot + "\n";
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

std::optional<Verdict>
RunSyntheticCell(const SyntheticLab& lab, const Cell& cell, Forgery forgery) {
    std::string reason;
    const auto directory = lab.binding.exchange / CellName(cell);
    const auto request = WriteRequest(lab.binding, lab.host, cell, directory, reason);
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
    PublishReceipts(lab, cell, *request, directory, forgery);
    const Exchange exchange{lab.binding, lab.host, cell, *request, directory};
    return FinishCell(exchange, Clock::now());
}

struct LabScope {
    SyntheticLab lab = MakeSyntheticLab();
    LabScope() = default;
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

} // namespace

// The eighteen lab cells. Each is selected by exactly one CTest; none runs without a binding.
// clang-format off
TEST(RecoveryQualification_matching_restore, injected_fault) { RunLabCell(Fixture::Case::MatchingRestore, Mechanism::InjectedFault); }
TEST(RecoveryQualification_matching_restore, process_termination) { RunLabCell(Fixture::Case::MatchingRestore, Mechanism::ProcessTermination); }
TEST(RecoveryQualification_matching_restore, abrupt_vm_reset) { RunLabCell(Fixture::Case::MatchingRestore, Mechanism::AbruptVmReset); }
TEST(RecoveryQualification_absent_create, injected_fault) { RunLabCell(Fixture::Case::AbsentCreate, Mechanism::InjectedFault); }
TEST(RecoveryQualification_absent_create, process_termination) { RunLabCell(Fixture::Case::AbsentCreate, Mechanism::ProcessTermination); }
TEST(RecoveryQualification_absent_create, abrupt_vm_reset) { RunLabCell(Fixture::Case::AbsentCreate, Mechanism::AbruptVmReset); }
TEST(RecoveryQualification_abort_previous_commit, injected_fault) { RunLabCell(Fixture::Case::AbortPreviousCommit, Mechanism::InjectedFault); }
TEST(RecoveryQualification_abort_previous_commit, process_termination) { RunLabCell(Fixture::Case::AbortPreviousCommit, Mechanism::ProcessTermination); }
TEST(RecoveryQualification_abort_previous_commit, abrupt_vm_reset) { RunLabCell(Fixture::Case::AbortPreviousCommit, Mechanism::AbruptVmReset); }
TEST(RecoveryQualification_abort_initial_creation, injected_fault) { RunLabCell(Fixture::Case::AbortInitialCreation, Mechanism::InjectedFault); }
TEST(RecoveryQualification_abort_initial_creation, process_termination) { RunLabCell(Fixture::Case::AbortInitialCreation, Mechanism::ProcessTermination); }
TEST(RecoveryQualification_abort_initial_creation, abrupt_vm_reset) { RunLabCell(Fixture::Case::AbortInitialCreation, Mechanism::AbruptVmReset); }
TEST(RecoveryQualification_cleanup_committed_journal, injected_fault) { RunLabCell(Fixture::Case::CleanupCommittedJournal, Mechanism::InjectedFault); }
TEST(RecoveryQualification_cleanup_committed_journal, process_termination) { RunLabCell(Fixture::Case::CleanupCommittedJournal, Mechanism::ProcessTermination); }
TEST(RecoveryQualification_cleanup_committed_journal, abrupt_vm_reset) { RunLabCell(Fixture::Case::CleanupCommittedJournal, Mechanism::AbruptVmReset); }
TEST(RecoveryQualification_cleanup_directory_retirement, injected_fault) { RunLabCell(Fixture::Case::CleanupDirectoryRetirement, Mechanism::InjectedFault); }
TEST(RecoveryQualification_cleanup_directory_retirement, process_termination) { RunLabCell(Fixture::Case::CleanupDirectoryRetirement, Mechanism::ProcessTermination); }
TEST(RecoveryQualification_cleanup_directory_retirement, abrupt_vm_reset) { RunLabCell(Fixture::Case::CleanupDirectoryRetirement, Mechanism::AbruptVmReset); }
// clang-format on
