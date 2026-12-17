#pragma once

#include "body/BodyAim.h"
#include "game/BodyCustody.h"

namespace luminumbra::game {

// Generated, game-owned item data. Catalogue identity and physical rig
// bindings are checked before a profile can enter the isolated adapter.
struct BodyItemProfile {
    std::uint32_t type;
    body::GripSpec grip;
    std::uint16_t sight;
    body::AimTuning tuning{};
};

[[nodiscard]] inline std::shared_ptr<const body::AimItem>
CompileBodyItemProfile(const BodyItemProfile& item,
                       const ItemCatalogue& catalogue,
                       const body::BodyProfile& profile,
                       const body::RigGeometry& rig) {
    if (!catalogue.FindByType(item.type))
        return {};
    return body::CompileAimItem(profile, rig, item.type, item.grip, item.sight, item.tuning);
}

// The ordinary custody transaction supplies the only claim, storage, load,
// sweep and publication path. Its ground store and retained records stay in
// scratch until all owners settle, as do the responses below.
[[nodiscard]] inline body::BodyStepResult StepItemAim(body::BodyRegistry& registry,
                                                      std::uint64_t tick,
                                                      CustodyInputs inputs,
                                                      BodyCustody& custody,
                                                      body::CustodyReport& report,
                                                      const body::AimInputs& aim,
                                                      std::vector<body::AimSample>& published) {
    body::AimPass pass(inputs.profile, aim);
    inputs.handling = [&](const auto& input, const auto* item, auto& modules) {
        return pass.Decide(input, item, modules);
    };
    inputs.response =
        [&](auto& state, auto& hands, const auto* item, const auto& scene, auto& trace) {
            return pass.Resolve(state, hands, item, scene, trace);
        };
    auto step = StepCustody(registry, tick, inputs, custody, report);
    published.clear();
    if (step.status == body::StepStatus::Published)
        published = std::move(pass.samples);
    return step;
}
} // namespace luminumbra::game
