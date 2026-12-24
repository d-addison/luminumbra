#include "NativePluginLoader.h"

#include <luminumbra/abi/body_feature.h>

#include "ModArchive.h"
#include "authoring/PrefabDigest.h"
#include "body/FeatureRegistry.h"
#include "core/FilesystemPath.h"
#include "core/NativeFileOwner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif

namespace Luminumbra::Mods {
namespace {
using Filesystem::NativeFileOwner;
// Limit one load to 64 MiB of owned binary bytes and 32767 native path characters.
constexpr std::uint64_t kMaxPluginBytes = 64U * 1024U * 1024U;
constexpr std::size_t kMaxPath = 32767;

#if defined(_WIN32)
std::filesystem::path FinalPath(HANDLE file) {
    std::wstring buffer(kMaxPath + 1, L'\0');
    const auto length = GetFinalPathNameByHandleW(
        file, buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED);
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

bool LockParents(const std::filesystem::path& path, std::vector<NativeFileOwner>& locks) {
    // Parse the handle's extended DOS/UNC spelling without libstdc++ root-name
    // interpretation, which differs between MSVC and older MinGW versions.
    const auto& spelling = path.native();
    std::size_t root_length = 0;
    if (spelling.starts_with(L"\\\\?\\UNC\\")) {
        const auto server_end = spelling.find(L'\\', 8);
        if (server_end == std::wstring::npos) {
            return false;
        }
        const auto share_end = spelling.find(L'\\', server_end + 1);
        if (share_end == std::wstring::npos) {
            return false;
        }
        root_length = share_end + 1;
    } else if (spelling.starts_with(L"\\\\?\\") && spelling.size() >= 7 && spelling[5] == L':' &&
               spelling[6] == L'\\') {
        root_length = 7;
    } else {
        return false;
    }
    auto parent = spelling.substr(0, std::max(root_length, spelling.find_last_of(L'\\')));
    // A pathological directory chain is refused before more than 256 opens.
    for (std::size_t depth = 0; depth < 256; ++depth) {
        // Directory data access makes denied delete sharing effective. Allow
        // child writes while keeping every ancestor's own name fixed.
        NativeFileOwner directory(
            CreateFileW(parent.c_str(),
                        FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr,
                        OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                        nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(directory.get(), &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            FinalPath(directory.get()).native() != parent) {
            return false;
        }
        locks.push_back(std::move(directory));
        if (parent.size() == root_length) {
            return true;
        }
        parent.resize(std::max(root_length, parent.find_last_of(L'\\')));
    }
    return false;
}
#endif
} // namespace

namespace {
namespace body = luminumbra::body;

static_assert(LUM_BODY_FEATURE_MAX_ID == body::kFeatureIdLengthCeiling,
              "the ABI ID bound is the absolute ID ceiling");

// Shared between a loaded plugin and its feature adapters. `live` turns false
// before the plugin's shutdown runs; adapters then never call the table again.
struct FeatureLink {
    std::atomic<bool> live{true};
};

body::FeatureStatus FromAbi(LumBodyStatus status) noexcept {
    switch (status) {
        case LUM_BODY_OK:
            return body::FeatureStatus::Ok;
        case LUM_BODY_REFUSED:
            return body::FeatureStatus::Refused;
        default:
            return body::FeatureStatus::Fault;
    }
}

// The bridge handed to a plugin's propose. Only the bridge of the call in
// progress on this thread accepts casts; a retained copy is refused.
struct QueryBridge {
    body::QueryGate* gate = nullptr;
};
const QueryBridge*& ActiveBridge() noexcept {
    static thread_local const QueryBridge* bridge = nullptr;
    return bridge;
}

LumBodyStatus LUM_CALL CastThunk(void* gate,
                                 const LumBodyQuery* query,
                                 LumBodyHit* out_hit) noexcept {
    if (gate == nullptr || gate != ActiveBridge() || query == nullptr || out_hit == nullptr) {
        return LUM_BODY_REFUSED;
    }
    body::WorldQuery request;
    std::copy_n(query->origin_mm, 3, request.origin_mm.begin());
    std::copy_n(query->direction_mm, 3, request.direction_mm.begin());
    body::WorldHit hit;
    const auto status = ActiveBridge()->gate->Cast(request, hit);
    out_hit->hit = hit.hit ? 1U : 0U;
    out_hit->distance_mm = hit.distance_mm;
    out_hit->material = hit.material;
    return status == body::FeatureStatus::Ok ? LUM_BODY_OK : LUM_BODY_REFUSED;
}

LumBodyBuffer ToAbi(const body::StateBuffer& buffer) noexcept {
    return LumBodyBuffer{buffer.data, buffer.capacity, buffer.size};
}

LumBodyView ToAbi(const body::StateView& view) noexcept {
    return LumBodyView{view.data, view.size};
}

// A trusted native feature: forwards body::Feature callbacks to the copied
// procedure table with sized POD buffers only.
class NativeBodyFeature final : public body::Feature {
public:
    NativeBodyFeature(const LumBodyFeatureTable& table, std::shared_ptr<FeatureLink> link)
        : table_(table)
        , id_(table.desc.id)
        , link_(std::move(link)) {
        table_.desc.id = id_.c_str();
    }

    [[nodiscard]] body::FeatureDesc describe() const override {
        body::FeatureDesc desc;
        desc.id = id_;
        desc.module = table_.desc.module;
        desc.api_major = table_.desc.api_major;
        desc.api_minor = table_.desc.api_minor;
        desc.state_schema = table_.desc.state_schema;
        desc.state_bytes = table_.desc.state_bytes;
        desc.residency = table_.desc.residency == LUM_BODY_RESIDENCY_AUTHORITY
                             ? body::FeatureResidency::Authority
                             : body::FeatureResidency::Cosmetic;
        desc.phase = table_.desc.phase;
        desc.writes = table_.desc.writes;
        return desc;
    }

    body::FeatureStatus validate(const body::ResolvedFeature& declared,
                                 const body::RigGeometry& rig) const override {
        if (!live()) {
            return body::FeatureStatus::Fault;
        }
        LumBodyFeatureDesc desc{};
        desc.struct_size = sizeof(desc);
        desc.api_major = declared.api_major;
        desc.api_minor = declared.api_minor;
        desc.id = declared.id.c_str();
        desc.module = declared.module;
        desc.state_schema = declared.state_schema;
        desc.state_bytes = declared.state_bytes;
        desc.residency = static_cast<std::uint8_t>(declared.residency);
        desc.phase = declared.phase;
        desc.writes = declared.writes;
        std::vector<LumBodyParam> params;
        params.reserve(declared.params.size());
        for (const auto& param : declared.params) {
            params.push_back(LumBodyParam{param.name.c_str(), param.value});
        }
        const LumBodyDeclared view{&desc,
                                   params.data(),
                                   static_cast<std::uint32_t>(params.size()),
                                   static_cast<std::uint32_t>(rig.plan),
                                   rig.capabilities};
        return FromAbi(table_.validate(table_.ctx, &view));
    }

    body::FeatureStatus initialize(const body::SpawnView& spawn,
                                   body::StateBuffer& state) const override {
        if (!live()) {
            return body::FeatureStatus::Fault;
        }
        const LumBodySpawn view{spawn.tick, spawn.seed};
        LumBodyBuffer out = ToAbi(state);
        const auto status = FromAbi(table_.initialize(table_.ctx, &view, &out));
        state.size = out.size;
        return status;
    }

    body::FeatureStatus propose(const body::TickView& tick,
                                const body::StateView& state,
                                body::QueryGate& queries,
                                body::FeatureProposal& proposal) const override {
        if (!live()) {
            return body::FeatureStatus::Fault;
        }
        const LumBodyTick tick_view{tick.tick, tick.module_verb, tick.verbs_down};
        const LumBodyView state_view = ToAbi(state);
        const QueryBridge bridge{&queries};
        const LumBodyQueries gate{const_cast<QueryBridge*>(&bridge), &CastThunk};
        LumBodyProposal out{};
        const QueryBridge* const outer = ActiveBridge();
        ActiveBridge() = &bridge;
        const auto status =
            FromAbi(table_.propose(table_.ctx, &tick_view, &state_view, &gate, &out));
        ActiveBridge() = outer;
        proposal.writes = out.writes;
        proposal.root_priority = out.root_priority;
        std::copy_n(out.root_velocity_mm_s, 3, proposal.root_velocity_mm_s.begin());
        std::copy_n(out.additive_mm_s2, 3, proposal.additive_mm_s2.begin());
        proposal.speed_cap_mm_s = out.speed_cap_mm_s;
        proposal.cost = out.cost;
        return status;
    }

    body::FeatureStatus settle(const body::ResultView& result,
                               const body::StateView& state,
                               body::StateBuffer& next,
                               body::EventBuffer& events) const override {
        if (!live()) {
            return body::FeatureStatus::Fault;
        }
        LumBodyResult result_view{};
        result_view.tick = result.tick;
        result_view.proposed = result.proposed ? 1U : 0U;
        result_view.accepted = result.accepted ? 1U : 0U;
        std::copy_n(
            result.resolved.root_velocity_mm_s.begin(), 3, result_view.resolved.root_velocity_mm_s);
        std::copy_n(result.resolved.additive_mm_s2.begin(), 3, result_view.resolved.additive_mm_s2);
        result_view.resolved.speed_cap_mm_s = result.resolved.speed_cap_mm_s;
        result_view.resolved.root_module = result.resolved.root_module;
        result_view.resolved.cost = result.resolved.cost;
        const LumBodyView state_view = ToAbi(state);
        LumBodyBuffer out = ToAbi(next);
        std::array<LumBodyEvent, body::kFeatureEventsCeiling> buffer{};
        const auto capacity =
            static_cast<std::uint16_t>(std::min<std::size_t>(events.capacity, buffer.size()));
        LumBodyEvents out_events{buffer.data(), capacity, 0};
        const auto status =
            FromAbi(table_.settle(table_.ctx, &result_view, &state_view, &out, &out_events));
        next.size = out.size;
        // An overflowing count reaches the registry unchanged and faults the tick.
        events.count = out_events.count;
        const std::uint16_t copied = std::min(out_events.count, capacity);
        for (std::uint16_t e = 0; e < copied; ++e) {
            events.data[e] = body::FeatureEvent{buffer[e].code, buffer[e].value};
        }
        return status;
    }

    body::FeatureStatus encode(const body::StateView& state,
                               body::StateBuffer& canonical) const override {
        if (!live()) {
            return body::FeatureStatus::Fault;
        }
        const LumBodyView view = ToAbi(state);
        LumBodyBuffer out = ToAbi(canonical);
        const auto status = FromAbi(table_.encode(table_.ctx, &view, &out));
        canonical.size = out.size;
        return status;
    }

    body::FeatureStatus restore(const body::StateView& canonical,
                                body::StateBuffer& scratch,
                                std::uint16_t& consumed) const override {
        if (!live()) {
            return body::FeatureStatus::Fault;
        }
        const LumBodyView view = ToAbi(canonical);
        LumBodyBuffer out = ToAbi(scratch);
        std::uint16_t used = 0;
        const auto status = FromAbi(table_.restore(table_.ctx, &view, &out, &used));
        scratch.size = out.size;
        consumed = used;
        return status;
    }

private:
    [[nodiscard]] bool live() const noexcept {
        return link_->live.load(std::memory_order_acquire);
    }

    LumBodyFeatureTable table_;
    std::string id_;
    std::shared_ptr<FeatureLink> link_;
};

// Registrations collected while one plugin's init runs on this thread.
struct Registration {
    std::uint8_t residency = 0;
    body::FeatureCaps caps;
    std::shared_ptr<FeatureLink> link;
    std::vector<std::shared_ptr<const body::Feature>> features;
    std::vector<std::string> ids;
    std::vector<std::uint16_t> modules;
    bool failed = false;
};
Registration*& ActiveRegistration() noexcept {
    static thread_local Registration* registration = nullptr;
    return registration;
}

bool Admissible(const Registration& registration, const LumBodyFeatureTable* table) noexcept {
    if (table == nullptr || table->struct_size < sizeof(LumBodyFeatureTable)) {
        return false; // a short table
    }
    const LumBodyFeatureDesc& desc = table->desc;
    if (desc.struct_size < sizeof(LumBodyFeatureDesc) ||
        desc.api_major != LUM_BODY_FEATURE_API_MAJOR ||
        desc.api_minor > LUM_BODY_FEATURE_API_MINOR) {
        return false;
    }
    if (table->validate == nullptr || table->initialize == nullptr || table->propose == nullptr ||
        table->settle == nullptr || table->encode == nullptr || table->restore == nullptr) {
        return false;
    }
    if (desc.id == nullptr) {
        return false;
    }
    const std::size_t length = ::strnlen(desc.id, LUM_BODY_FEATURE_MAX_ID + 1U);
    if (length == 0 || length > registration.caps.id_length) {
        return false;
    }
    if (desc.residency > LUM_BODY_RESIDENCY_AUTHORITY ||
        desc.phase >= body::kFeaturePhases.size() ||
        desc.state_bytes > registration.caps.state_bytes) {
        return false;
    }
    // A client plugin cannot contribute authoritative behaviour.
    if (desc.residency == LUM_BODY_RESIDENCY_AUTHORITY && registration.residency != 1U) {
        return false;
    }
    if (registration.features.size() >= registration.caps.plugin_features) {
        return false;
    }
    const std::string_view id(desc.id, length);
    return std::find(registration.ids.begin(), registration.ids.end(), id) ==
               registration.ids.end() &&
           std::find(registration.modules.begin(), registration.modules.end(), desc.module) ==
               registration.modules.end();
}

LumStatus LUM_CALL RegisterBodyFeature(const LumBodyFeatureTable* table) noexcept {
    Registration* const registration = ActiveRegistration();
    if (registration == nullptr) {
        return LUM_STATUS_ERROR; // only inside init
    }
    try {
        if (!Admissible(*registration, table)) {
            registration->failed = true;
            return LUM_STATUS_ERROR;
        }
        registration->features.push_back(
            std::make_shared<const NativeBodyFeature>(*table, registration->link));
        registration->ids.emplace_back(table->desc.id);
        registration->modules.push_back(table->desc.module);
    } catch (...) {
        registration->failed = true;
        return LUM_STATUS_ERROR;
    }
    return LUM_STATUS_OK;
}
} // namespace

struct NativePluginLoader::State {
    // Declared first, so deleted last: Windows keeps the mapped file and its folder locked.
    std::unique_ptr<TemporaryFolder> copy;
    std::optional<NativeFileOwner> image;
#if defined(_WIN32)
    std::vector<NativeFileOwner> parents;
    HMODULE library = nullptr;
#else
    void* library = nullptr;
#endif
    LumHostApi host{};
    LumPluginShutdownFn stop = nullptr;
    void* context = nullptr;
    bool initialized = false;
    std::shared_ptr<FeatureLink> link = std::make_shared<FeatureLink>();
    std::vector<std::shared_ptr<const body::Feature>> features;

    ~State() {
        shutdown();
        if (library != nullptr) {
#if defined(_WIN32)
            FreeLibrary(library);
#else
            dlclose(library);
#endif
        }
    }

    void shutdown() noexcept {
        // Revoke the feature adapters first: no table callback runs from here on.
        link->live.store(false, std::memory_order_release);
        if (initialized) {
            initialized = false;
            stop(context);
            context = nullptr;
        }
    }

    template<typename Function>
    Function symbol(const char* name) const {
#if defined(_WIN32)
        return std::bit_cast<Function>(GetProcAddress(library, name));
#else
        return reinterpret_cast<Function>(dlsym(library, name));
#endif
    }

    NativePluginResult open(const std::filesystem::path& path, std::string_view pin) {
        const auto& native = path.native();
        if (native.empty() || native.size() > kMaxPath ||
            native.find(std::filesystem::path::value_type{}) != native.npos) {
            return NativePluginResult::FileRefused;
        }
        std::error_code error;
        const auto absolute = Filesystem::AbsolutePath(path, error);
        if (error || absolute.native().size() > kMaxPath) {
            return NativePluginResult::FileRefused;
        }
#if defined(_WIN32)
        NativeFileOwner input(CreateFileW(absolute.c_str(),
                                          GENERIC_READ,
                                          FILE_SHARE_READ,
                                          nullptr,
                                          OPEN_EXISTING,
                                          FILE_FLAG_BACKUP_SEMANTICS,
                                          nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        LARGE_INTEGER length{};
        if (GetFileType(input.get()) != FILE_TYPE_DISK ||
            !GetFileInformationByHandle(input.get(), &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
            !GetFileSizeEx(input.get(), &length) || length.QuadPart <= 0 ||
            static_cast<std::uint64_t>(length.QuadPart) > kMaxPluginBytes) {
            return NativePluginResult::FileRefused;
        }
        const auto resolved = FinalPath(input.get());
        if (resolved.empty() || !LockParents(resolved, parents) ||
            FinalPath(input.get()) != resolved) {
            return NativePluginResult::FileRefused;
        }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length.QuadPart));
        DWORD count = 0;
        if (!ReadFile(
                input.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) ||
            count != bytes.size()) {
            return NativePluginResult::FileRefused;
        }
#else
        NativeFileOwner input(::open(absolute.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
        struct stat info {};
        if (fstat(input.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
            static_cast<std::uint64_t>(info.st_size) > kMaxPluginBytes) {
            return NativePluginResult::FileRefused;
        }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(info.st_size));
        std::uint8_t extra = 0;
        if (::read(input.get(), bytes.data(), bytes.size()) != static_cast<ssize_t>(bytes.size()) ||
            ::read(input.get(), &extra, 1) != 0) {
            return NativePluginResult::FileRefused;
        }
#endif
        if (Authoring::Detail::Sha256(bytes) != pin) {
            return NativePluginResult::HashMismatch;
        }
#if defined(_WIN32)
        image.emplace(input.release());
        // File sharing denies writes/deletion; locked parents keep this handle's
        // resolved spelling attached to the same image through LoadLibraryExW.
        library = LoadLibraryExW(resolved.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
        NativeFileOwner snapshot(
            memfd_create("luminumbra-plugin", MFD_CLOEXEC | MFD_ALLOW_SEALING));
        if (snapshot.get() < 0 ||
            ::write(snapshot.get(), bytes.data(), bytes.size()) !=
                static_cast<ssize_t>(bytes.size()) ||
            fcntl(snapshot.get(),
                  F_ADD_SEALS,
                  F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0) {
            return NativePluginResult::FileRefused;
        }
        // Keep the sealed descriptor alive as long as the module. The dynamic
        // linker consumes exactly the verified bytes, never the input path again.
        const auto descriptor_path = "/proc/self/fd/" + std::to_string(snapshot.get());
        image.emplace(snapshot.release());
        library = dlopen(descriptor_path.c_str(), RTLD_LOCAL | RTLD_NOW);
#endif
        return library != nullptr ? NativePluginResult::Loaded : NativePluginResult::LoadFailed;
    }
};

NativePluginLoader::NativePluginLoader() = default;
NativePluginLoader::~NativePluginLoader() = default;

NativePluginResult
NativePluginLoader::load_signed_package(const std::filesystem::path& package_root,
                                        std::string_view library,
                                        std::span<const SignerPublicKey> trusted_keys,
                                        bool trust_granted,
                                        const LumHostApi& host,
                                        const NativePluginPolicy& policy) {
    if (!trust_granted) {
        return NativePluginResult::Untrusted;
    }
    if (m_state) {
        return NativePluginResult::AlreadyLoaded;
    }
    std::optional<ModArchive> archive;
    PackageSignature package;
    if (IsArchivePath(package_root)) {
        try {
            archive.emplace(ModArchive::Open(package_root));
        } catch (const std::exception&) {
            return NativePluginResult::SignatureRefused;
        }
        package = VerifyPackage(archive->files(), trusted_keys);
    } else {
        package = VerifyPackage(package_root, trusted_keys);
    }
    if (package.state != SignatureState::Trusted) {
        return NativePluginResult::SignatureRefused;
    }
    const auto file = std::find_if(package.files.begin(),
                                   package.files.end(),
                                   [library](const auto& entry) { return entry.path == library; });
    if (file == package.files.end()) {
        return NativePluginResult::FileRefused;
    }
    // load_image() maps exactly the bytes that match this signed digest, so replacing the
    // library after the check above is refused as well.
    if (!archive) {
        const auto path = package_root / Filesystem::PathFromUtf8(library);
        return load_image(path, file->sha256, nullptr, host, policy);
    }
    try {
        // Windows can map a library only from a file.
        auto copy = std::make_unique<TemporaryFolder>(std::filesystem::temp_directory_path() /
                                                      "luminumbra-plugin-");
        std::filesystem::permissions(copy->path(), std::filesystem::perms::owner_all);
        const auto path = copy->path() / Filesystem::PathFromUtf8(library).filename();
        WriteNewFile(path, archive->files().read(file->path, kMaxPluginBytes));
        archive.reset();
        return load_image(path, file->sha256, std::move(copy), host, policy);
    } catch (const std::exception&) {
        return NativePluginResult::FileRefused;
    }
}

NativePluginResult NativePluginLoader::load(const std::filesystem::path& path,
                                            std::string_view expected_sha256,
                                            bool trust_granted,
                                            const LumHostApi& host,
                                            const NativePluginPolicy& policy) {
    if (!trust_granted) {
        return NativePluginResult::Untrusted;
    }
    if (m_state) {
        return NativePluginResult::AlreadyLoaded;
    }
    return load_image(path, expected_sha256, nullptr, host, policy);
}

NativePluginResult NativePluginLoader::load_image(const std::filesystem::path& path,
                                                  std::string_view expected_sha256,
                                                  std::unique_ptr<TemporaryFolder> copy,
                                                  const LumHostApi& host,
                                                  const NativePluginPolicy& policy) {
    if (host.struct_size < sizeof(LumHostApi) || host.abi_major != LUM_ABI_MAJOR ||
        host.abi_minor != LUM_ABI_MINOR || host.get_proc_address == nullptr) {
        return NativePluginResult::InvalidHost;
    }
    if (expected_sha256.size() != 64 ||
        !std::all_of(expected_sha256.begin(), expected_sha256.end(), [](char digit) {
            return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
        })) {
        return NativePluginResult::InvalidPin;
    }
    if (!body::FeatureCapsProblem(policy.caps).empty()) {
        return NativePluginResult::InvalidPolicy;
    }
    auto candidate = std::make_unique<State>();
    candidate->copy = std::move(copy);
    const auto result = candidate->open(path, expected_sha256);
    if (result != NativePluginResult::Loaded) {
        return result;
    }
    const auto query = candidate->symbol<LumPluginQueryFn>("luminumbra_plugin_query");
    const auto start = candidate->symbol<LumPluginInitFn>("luminumbra_plugin_init");
    candidate->stop = candidate->symbol<LumPluginShutdownFn>("luminumbra_plugin_shutdown");
    if (query == nullptr || start == nullptr || candidate->stop == nullptr) {
        return NativePluginResult::MissingSymbol;
    }
    LumPluginInfo info{};
    info.struct_size = sizeof(info);
    if (!query(&info)) {
        return NativePluginResult::QueryFailed;
    }
    if (info.struct_size < sizeof(info) || info.required_abi_major != LUM_ABI_MAJOR ||
        info.min_abi_minor > LUM_ABI_MINOR) {
        return NativePluginResult::IncompatibleAbi;
    }
    if (info.rules_revision != policy.rules_revision) {
        return NativePluginResult::IncompatibleRules;
    }
    if (info.residency != policy.residency) {
        return NativePluginResult::IncompatibleResidency;
    }
    candidate->host = host;
    Registration registration;
    registration.residency = info.residency;
    registration.caps = policy.caps;
    registration.link = candidate->link;
    ActiveRegistration() = &registration;
    const LumStatus started = start(&candidate->host, &candidate->context);
    ActiveRegistration() = nullptr;
    if (started != LUM_STATUS_OK) {
        candidate->link->live.store(false, std::memory_order_release);
        if (candidate->context != nullptr) {
            candidate->stop(candidate->context);
            candidate->context = nullptr;
        }
        return NativePluginResult::InitFailed;
    }
    candidate->initialized = true;
    if (registration.failed) {
        // Fails closed even when the plugin ignored the refusal.
        candidate->shutdown();
        return NativePluginResult::FeatureRefused;
    }
    candidate->features = std::move(registration.features);
    m_state = std::move(candidate);
    return NativePluginResult::Loaded;
}

std::vector<std::shared_ptr<const body::Feature>> NativePluginLoader::body_features() const {
    if (!m_state) {
        return {};
    }
    return m_state->features;
}

LumProc NativePluginLoader::host_proc(const char* name) noexcept {
    if (name != nullptr && std::strcmp(name, LUM_BODY_FEATURE_REGISTER_PROC) == 0) {
        return reinterpret_cast<LumProc>(&RegisterBodyFeature);
    }
    return nullptr;
}

void NativePluginLoader::shutdown() noexcept {
    if (m_state) {
        m_state->shutdown();
    }
}

bool NativePluginLoader::active() const noexcept {
    return m_state && m_state->initialized;
}

} // namespace Luminumbra::Mods
