#include "app/BodyTuning.h"

#include "luminumbra_common/core/SystemConfig.h"

#include <imgui.h>

#include <algorithm>
#include <sstream>
#include <utility>

namespace Luminumbra::Client::App {
namespace {
namespace body = luminumbra::body;
constexpr body::BodyKey kPlayer{body::BodyKind::Avatar, 1, 1};

Net::BodyPredictionProxy Course(std::uint64_t) {
    Net::BodyPredictionProxy proxy{{1, 1, 1}, {}};
    const auto box = [&](std::uint32_t id, body::Vec3i center, body::Vec3i half) {
        auto& item = proxy.candidates.emplace_back();
        item.kind = item.target.kind = body::CandidateKind::Box;
        item.target.geometry = body::detail::SolidId({id, 1, 0}, 0);
        item.priority = body::Obstruction::Solid;
        item.origin_mm = {center.x, center.y, center.z};
        item.half_mm = half;
    };
    box(1, {0, -500, 0}, {50000, 500, 50000});
    box(2, {0, 1000, 2500}, {3000, 1000, 5});
    return proxy;
}

void Counts(std::ostream& out, std::string_view name, const body::WorkCounter& count) {
    out << name << " attempted " << count.attempted << " accepted " << count.accepted
        << " rejected " << count.rejected << " peak " << count.peak << '\n';
}

void Point(std::ostream& out, const std::array<std::int64_t, 3>& value) {
    out << '(' << value[0] << ", " << value[1] << ", " << value[2] << ')';
}
} // namespace

DeveloperWidgetService BodyTuning::Widget(Debug::AvailabilityFn available, Debug::DrawFn player) {
    return {std::move(available),
            [this, draw = std::move(player)](Debug::DeveloperFrameAdapter& frame) {
                draw(frame);
                Draw();
            }};
}

void BodyTuning::Start(Preset preset, std::uint32_t seed, bool record) {
    world::AuthorityBootDescriptor boot;
    boot.resolved_world_seed = seed;
    boot.authority_rules_revision =
        luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision;
    boot.system_config_identity = "body.tuning.v1";
    boot.bodies =
        Replay::MakeBodyReplayBoot(boot.authority_rules_revision, {{1, kPlayer, false, {}, {}}});
    session_ = std::make_unique<Replay::BodyTracePlayer>(boot, preset, record);
    preset_ = static_cast<int>(preset);
    record_ = record;
    sequence_ = 0;
    playback_ = false;
    message_.clear();
    recording_.clear();
}

void BodyTuning::Stop() {
    session_.reset();
    recording_.clear();
    message_.clear();
}

bool BodyTuning::Stage(std::uint64_t tick, Replay::BodyTraceEdit edit) {
    if (!session_ || playback_)
        return false;
    const auto refusal = session_->Stage(tick, edit);
    message_ = refusal.message;
    return refusal.rule.empty();
}

bool BodyTuning::RequestThirdPerson() {
    if (!session_)
        return false;
    const auto& policy = session_->epochs().current().profile->policy;
    if (!(policy.camera & body::kCameraThirdPerson)) {
        message_ = "Rejected third person override by server policy";
        return false;
    }
    return true;
}

bool BodyTuning::Step(const body::BodyIntentV1& command) {
    if (!session_ || playback_)
        return false;
    Replay::BodyTickRecord input;
    input.tick = command.tick;
    const auto& epochs = session_->epochs();
    const auto& staged = epochs.offer();
    input.policy_epoch =
        staged.has_value() && staged->tick == input.tick ? staged->epoch : epochs.current().epoch;
    auto& source = input.sources.emplace_back();
    source.source = 1;
    source.key = command.key;
    source.control_epoch = command.control_epoch;
    source.commands.push_back(command);
    if (!session_->Advance(std::move(input), Course(command.tick), message_))
        return false;
    record_ = session_->recording();
    for (const auto& edge : command.edges)
        sequence_ = std::max(sequence_, edge.sequence);
    return true;
}

bool BodyTuning::ReplayRecording(Preset preset) {
    if (!session_)
        return false;
    if (!playback_)
        recording_ = Replay::EncodeBodyTrace(session_->trace());
    Replay::BodyTrace trace;
    if (!Replay::DecodeBodyTrace(recording_, trace, message_))
        return false;
    auto player = std::make_unique<Replay::BodyTracePlayer>(trace.boot, preset, false);
    if (!player->Play(trace, Course, message_))
        return false;
    session_ = std::move(player);
    preset_ = static_cast<int>(preset);
    playback_ = true;
    return true;
}

std::string BodyTuning::Inspect() const {
    if (!session_)
        return "Body tuning off";
    const auto& epochs = session_->epochs();
    const auto& profile = *epochs.current().profile;
    std::ostringstream out;
    out << (playback_ ? "Playback"
            : record_ ? "Recording"
                      : "Preview")
        << "  tick " << epochs.tick() << "  epoch " << epochs.current().epoch << "  revision "
        << profile.revision << "  seed " << session_->trace().boot.resolved_world_seed << '\n';
    if (const auto& staged = epochs.offer(); staged.has_value())
        out << "Staged for tick " << staged->tick << '\n';
    if (!message_.empty())
        out << message_ << '\n';
    if (!session_->last().refusal.rule.empty())
        out << session_->last().refusal.message << '\n';
    out << "Third person " << ((profile.policy.camera & body::kCameraThirdPerson) ? "on" : "off")
        << " (server)  assist_max_ppm " << profile.policy.assist_max_ppm << " (server)\n";
    out << "mass_g " << profile.physical.mass_g << " (profile)\n";
    out << "Stances mm " << profile.physical.height_mm << " standing, radius "
        << profile.physical.radius_mm << " (rig)\n";
    const auto preset = body::MotionPreset(profile);
    if (preset.has_value()) {
        const auto& tuning = body::Tuning(preset.value());
        out << "Walk " << tuning.speeds[0] << " sprint " << tuning.speeds[1]
            << " mm/s (preset)  acceleration " << tuning.acceleration << " braking "
            << tuning.braking << " ticks (preset)\n";
        const auto* use = profile.find("neutral");
        if (use)
            out << "Use debit " << use->cost << " (profile)\n";
    }
    for (const auto& feature : profile.features) {
        for (const auto& param : feature.params) {
            out << param.name << ' ' << param.value << " (" << feature.id << " revision "
                << profile.revision << ")\n";
            if (param.name == "turn_mdeg" && preset.has_value()) {
                const auto& yaw = body::Tuning(preset.value()).yaw_degrees;
                out << "Effective yaw cap (preset and edit) walk "
                    << std::min<std::int64_t>(param.value, yaw[0] * 1000) << " sprint "
                    << std::min<std::int64_t>(param.value, yaw[1] * 1000) << " mdeg/tick\n";
            }
        }
    }
    for (const auto& diagnostic : profile.diagnostics)
        out << diagnostic.feature << ' ' << diagnostic.rule << ' ' << diagnostic.detail << '\n';
    out << "Restart required for rig, shape, state layout or module changes\n";
    Counts(out, "Sources", session_->work().sources);
    const auto& step = session_->last().step;
    for (std::size_t i = 0; i < step.published.size(); ++i) {
        const auto& publication = step.published[i];
        const auto& state = publication.state;
        const auto& owner = session_->owners()[i];
        out << "Owner " << state.key.id << "  stamina " << state.stamina << "  spent "
            << publication.stamina_cost << '\n';
        out << "Queue " << state.ledger.queue.size() << '\n';
        for (const auto& edge : state.ledger.queue)
            out << "Edge " << edge.edge.sequence << " ticks " << edge.receipt_tick << " through "
                << edge.deadline() << '\n';
        for (const auto& result : owner.receipts)
            out << "Receipt " << result.sequence << " status " << static_cast<int>(result.status)
                << " reason " << static_cast<int>(result.reason)
                << (result.host_code == body::kProfileChanged ? " profile changed" : "") << '\n';
        out << "Use window " << state.action_phase << '/' << owner.duration << " ticks (revision "
            << owner.action_revision << ")\n";
        out << "Path mm ";
        Point(out, owner.from_mm);
        out << " proposed ";
        Point(out, owner.proposed_mm);
        out << " settled ";
        Point(out, state.position_mm);
        out << "\nContacts " << publication.contacts.size() + publication.pair_contacts.size()
            << '\n';
        for (const auto& hit : publication.contacts)
            out << "Role " << hit.role << " target " << body::TargetDigest(hit.target) << " impact "
                << hit.toi << '\n';
        for (const auto& pair : publication.pair_contacts)
            out << "Pair roles " << pair.hit.role << " and " << pair.hit.target.role << '\n';
        Counts(out, "Candidates", owner.work.candidates);
        Counts(out, "Casts", owner.work.casts);
        Counts(out, "Passes", owner.work.passes);
        Counts(out, "Probes", owner.work.probes);
    }
    out << "Input digest " << session_->inputs() << "  result " << session_->digest();
    return out.str();
}

void BodyTuning::Draw() {
    if (!ImGui::GetCurrentContext() || !ImGui::CollapsingHeader("Body tuning (isolated course)"))
        return;
    ImGui::PushID("body.tuning");
    ImGui::Combo("Preset for restart or playback", &preset_, "Balanced\0Agile\0Milsim\0");
    const auto selected = static_cast<Preset>(preset_);
    if (!session_)
        ImGui::Checkbox("Record inputs", &record_);
    if (ImGui::Button(session_ ? "Restart course" : "Start course"))
        Start(selected, 17, record_);
    if (session_) {
        ImGui::SameLine();
        if (ImGui::Button("Stop"))
            Stop();
    }
    if (session_ && !playback_) {
        ImGui::SliderInt("Use duration (ticks)", &duration_, 1, 120);
        ImGui::SliderInt("Turn cap (millidegrees)", &turn_, 1, 30000);
        ImGui::SliderInt("Ticks until edit", &lead_, 1, 64);
        const auto tick = session_->epochs().tick();
        if (ImGui::Button("Stage edit"))
            Stage(tick + static_cast<std::uint64_t>(lead_),
                  {static_cast<std::uint16_t>(duration_), static_cast<std::uint16_t>(turn_)});
        ImGui::SameLine();
        if (ImGui::Button("Check third person override"))
            RequestThirdPerson();
        ImGui::SliderInt("Forward axis", &forward_, -body::kAxisMax, body::kAxisMax);
        ImGui::SliderInt("Yaw delta", &yaw_, -body::kLookDeltaMax, body::kLookDeltaMax);
        ImGui::Checkbox("Sprint", &sprint_);
        const bool step = ImGui::Button("Step");
        ImGui::SameLine();
        const bool use = ImGui::Button("Use and step");
        if (step || use) {
            body::BodyIntentV1 cmd;
            cmd.key = kPlayer;
            cmd.session_epoch = cmd.control_epoch = 1;
            cmd.tick = tick + 1;
            cmd.command_sequence = static_cast<std::uint32_t>(cmd.tick);
            cmd.axes[1] = static_cast<std::int16_t>(forward_);
            cmd.pace = UINT16_MAX;
            cmd.held = sprint_ ? body::kHeldSprint : 0;
            cmd.look_yaw = static_cast<std::int16_t>(yaw_);
            if (use) {
                auto& press = cmd.edges.emplace_back();
                press.sequence = sequence_ + 1;
                press.verb_namespace = body::verbs::kHandling;
                press.verb = body::verbs::kUse;
            }
            Step(cmd);
        }
    }
    if (session_ && record_ && session_->epochs().tick() && ImGui::Button("Replay recording"))
        ReplayRecording(selected);
    ImGui::TextWrapped("%s", Inspect().c_str());
    ImGui::PopID();
}
} // namespace Luminumbra::Client::App
