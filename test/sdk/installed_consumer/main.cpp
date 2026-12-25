#include <luminumbra/abi/body_feature.h>
#include <luminumbra/abi/luminumbra_abi.h>
#include <luminumbra/body/Feature.h>
#include <luminumbra/modules/AuthorityContributor.h>
#include <luminumbra/modules/ConfigRegistry.h>
#include <luminumbra/modules/ModuleRegistry.h>
#include <luminumbra/modules/PhaseScheduler.h>
#include <luminumbra/rendering/LightAndEffectSubmissionQueue.h>

#include <cstdint>
#include <cstring>
#include <type_traits>

extern "C" int luminumbra_sdk_abi_valid(void);

static_assert(std::is_standard_layout_v<LumHostApi>);
static_assert(std::is_standard_layout_v<LumBodyFeatureTable> &&
              std::is_trivial_v<LumBodyFeatureTable>);
static_assert(Luminumbra::ModuleRegistry::MaxModules == Luminumbra::PhaseScheduler::MaxTasks);
static_assert(!std::is_copy_constructible_v<Luminumbra::ModuleRegistry>);
static_assert(Luminumbra::AuthorityContributorRegistry<>::kMaxContributors == 256);
static_assert(Luminumbra::ConfigRegistry::kMaxKeys == 32);
static_assert(Luminumbra::ConfigRegistry::kMaxParams == 64);

namespace {

// A consumer-owned feature: the helper only forwards table callbacks to it.
struct CountingFeature {
    LumBodyStatus validate(const LumBodyDeclared& declared) const noexcept {
        return declared.desc != nullptr ? LUM_BODY_OK : LUM_BODY_FAULT;
    }
    LumBodyStatus initialize(const LumBodySpawn& spawn, LumBodyBuffer& state) const noexcept {
        if (state.capacity < 1) {
            return LUM_BODY_FAULT;
        }
        state.data[0] = static_cast<std::uint8_t>(spawn.seed);
        state.size = 1;
        return LUM_BODY_OK;
    }
    LumBodyStatus propose(const LumBodyTick& tick,
                          const LumBodyView& /*state*/,
                          const LumBodyQueries& /*queries*/,
                          LumBodyProposal& proposal) const noexcept {
        proposal.writes = LUM_BODY_WRITE_COST;
        proposal.cost = static_cast<std::int32_t>(tick.tick);
        return LUM_BODY_OK;
    }
    LumBodyStatus settle(const LumBodyResult& /*result*/,
                         const LumBodyView& /*state*/,
                         LumBodyBuffer& /*next*/,
                         LumBodyEvents& /*events*/) const noexcept {
        return LUM_BODY_REFUSED;
    }
    LumBodyStatus encode(const LumBodyView& /*state*/,
                         LumBodyBuffer& /*canonical*/) const noexcept {
        return LUM_BODY_REFUSED;
    }
    LumBodyStatus restore(const LumBodyView& /*canonical*/,
                          LumBodyBuffer& /*scratch*/,
                          std::uint16_t& consumed) const noexcept {
        consumed = 0;
        return LUM_BODY_REFUSED;
    }
};

// The table the host kept from the last registration.
LumBodyFeatureTable& Registered() {
    static LumBodyFeatureTable table{};
    return table;
}

extern "C" LumStatus LUM_CALL RegisterInConsumer(const LumBodyFeatureTable* table) {
    if (table == nullptr || table->struct_size < sizeof(LumBodyFeatureTable)) {
        return LUM_STATUS_ERROR;
    }
    std::memcpy(&Registered(), table, sizeof(LumBodyFeatureTable));
    return LUM_STATUS_OK;
}

extern "C" LumProc LUM_CALL ResolveInConsumer(const char* name) {
    return std::strcmp(name, LUM_BODY_FEATURE_REGISTER_PROC) == 0
               ? reinterpret_cast<LumProc>(&RegisterInConsumer)
               : nullptr;
}

bool FeatureHelperWorks() {
    const CountingFeature feature;
    LumBodyFeatureDesc desc{};
    desc.id = "consumer.count";
    desc.module = 9;
    desc.state_bytes = 1;
    desc.residency = LUM_BODY_RESIDENCY_AUTHORITY;
    desc.phase = LUM_BODY_PHASE_COST;
    desc.writes = LUM_BODY_WRITE_COST;
    const LumBodyFeatureTable table = luminumbra::body::native::MakeFeatureTable(feature, desc);
    const LumHostApi host{sizeof(LumHostApi), LUM_ABI_MAJOR, LUM_ABI_MINOR, ResolveInConsumer};
    const LumBodyFeatureTable& registered = Registered();
    if (luminumbra::body::native::RegisterFeature(host, table) != LUM_STATUS_OK ||
        registered.ctx != &feature || registered.desc.module != 9 ||
        registered.desc.struct_size != sizeof(LumBodyFeatureDesc)) {
        return false;
    }
    std::uint8_t byte = 0;
    LumBodyBuffer state{&byte, 1, 0};
    const LumBodySpawn spawn{0, 42};
    const LumBodyTick tick{7, 0, 0};
    LumBodyProposal proposal{};
    const LumBodyView view{&byte, 1};
    const LumBodyQueries queries{nullptr, nullptr};
    return registered.initialize(registered.ctx, &spawn, &state) == LUM_BODY_OK && byte == 42 &&
           registered.propose(registered.ctx, &tick, &view, &queries, &proposal) == LUM_BODY_OK &&
           proposal.cost == 7 && registered.validate(registered.ctx, nullptr) == LUM_BODY_FAULT;
}

} // namespace

int main() {
    // The installed target supplies declarations; this consumer owns its data.
    const Luminumbra::ModuleDescriptor module{
        "consumer", {"consumer.service"}, {}, nullptr, nullptr, nullptr};
    const Luminumbra::PhaseTask task{"consumer.task", "Startup", {}};
    const Luminumbra::ExecutionTrace trace;
    Luminumbra::Rendering::LightAndEffectSubmissionQueue lights;
    const auto submit = lights.for_mod(9);
    if (submit({}) != Luminumbra::Rendering::RejectionReason::None ||
        lights.accepted().size() != 1 || lights.accepted().front().mod_id != 9) {
        return 1;
    }
    return luminumbra_sdk_abi_valid() != 0 && module.provides.size() == 1 &&
                   task.phase == "Startup" && trace.hash() == 14695981039346656037ULL &&
                   FeatureHelperWorks()
               ? 0
               : 1;
}
