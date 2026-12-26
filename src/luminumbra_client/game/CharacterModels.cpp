#include "game/CharacterModels.h"

#include "app/BodyKit.h"
#include "luminumbra_common/animation/RigCompanion.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Client {
namespace {

namespace anim = luminumbra::animation;
namespace fs = std::filesystem;

constexpr std::uintmax_t kMaxPackFileBytes = 1u << 20;

std::string ReadSmallFile(const fs::path& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size > kMaxPackFileBytes)
        throw std::invalid_argument(path.filename().string() + " is missing or too large");
    std::ifstream in(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The mesh the manifest of a kit names, beside the manifest.
fs::path MeshOf(const fs::path& manifest, const std::string& text) {
    const auto json = nlohmann::json::parse(text);
    const auto file = json.at("mesh").at("file").get<std::string>();
    if (file.empty() || file.find_first_of("/\\") != std::string::npos)
        throw std::invalid_argument("the kit names a mesh outside its own directory");
    return manifest.parent_path() / file;
}

float Wrap(float time, float duration) {
    return duration > 0.0f ? std::fmod(time, duration) : 0.0f;
}

// `turn` about x, applied after the joint's own rotation, in its parent's space.
void Pitch(anim::JointPose& joint, float radians) {
    const float s = std::sin(radians * 0.5f);
    const float c = std::cos(radians * 0.5f);
    const float* r = joint.rotation;
    const float x = c * r[0] + s * r[3];
    const float y = c * r[1] - s * r[2];
    const float z = c * r[2] + s * r[1];
    const float w = c * r[3] - s * r[0];
    joint.rotation[0] = x;
    joint.rotation[1] = y;
    joint.rotation[2] = z;
    joint.rotation[3] = w;
}

} // namespace

bool CharacterFigure::Has(Move move) const {
    return m_clip_of[static_cast<std::size_t>(move)] >= 0;
}

void CharacterFigure::Pose(const App::FigureMotion& motion,
                           float seconds,
                           App::FigurePlay& play,
                           anim::Pose& out) const {
    if (m_actions && !play.actions) {
        Prepare(play, out);
    }
    const MoveInput input{.speed = motion.speed,
                          .crouched = motion.crouched,
                          .lying = motion.lying,
                          .holding = motion.holding,
                          .wall_ahead = motion.wall_ahead,
                          .previous = static_cast<Move>(play.gait)};
    const auto move = ResolveMove(ChooseMove(input, m_speeds), [&](Move m) { return Has(m); });
    // The move a clip of this figure stands for.
    const auto moveOf = [&](int clip) -> std::optional<Move> {
        for (std::size_t i = 0; i < m_clip_of.size(); ++i)
            if (clip >= 0 && m_clip_of[i] == clip)
                return static_cast<Move>(i);
        return std::nullopt;
    };
    if (move) {
        const int clip = m_clip_of[static_cast<std::size_t>(*move)];
        if (play.clip != clip) {
            const auto before = moveOf(play.clip);
            play.from = play.clip;
            play.from_time = play.time;
            play.blend = play.from >= 0 ? 0.0f : 1.0f;
            play.clip = clip;
            play.time = 0.0f;
            // Walk, jog and run are cycles of the same steps: carry the phase over, so that the
            // feet go on from where they were instead of starting the step again.
            if (before && ((IsGait(*before) && IsGait(*move)) ||
                           (m_actions && IsStepCycle(*before) && IsStepCycle(*move)))) {
                const float left = m_clips[static_cast<std::size_t>(play.from)].duration;
                const float right = m_clips[static_cast<std::size_t>(clip)].duration;
                if (left > 0.0f && right > 0.0f)
                    play.time = Wrap(play.from_time / left, 1.0f) * right;
            }
        }
        play.gait = IsGait(*move) ? static_cast<std::uint8_t>(*move) : std::uint8_t{0};
        const auto& current = m_clips[static_cast<std::size_t>(clip)];
        play.time =
            Wrap(play.time + ClipRate(*move, motion.speed, m_speeds) * seconds, current.duration);
        anim::SamplePoseInto(m_skeleton, current, play.time, out);
        if (play.blend < 1.0f && play.from >= 0 &&
            static_cast<std::size_t>(play.from) < m_clips.size()) {
            const auto& left = m_clips[static_cast<std::size_t>(play.from)];
            const auto leaving = moveOf(play.from);
            const float rate = leaving ? ClipRate(*leaving, motion.speed, m_speeds) : 1.0f;
            play.blend = std::min(1.0f, play.blend + seconds / kBlendSeconds);
            play.from_time = Wrap(play.from_time + rate * seconds, left.duration);
            std::optional<anim::Pose> temporary;
            auto& previous = play.actions ? play.actions->sample : temporary.emplace();
            anim::SamplePoseInto(m_skeleton, left, play.from_time, previous);
            anim::BlendPosesInto(previous, out, play.blend, out);
        } else {
            play.blend = 1.0f;
            play.from = -1;
        }
    } else {
        out = anim::MakeBindPose(m_skeleton);
    }
    if (m_actions && play.actions && play.actionSlot) {
        LayerAction(motion, seconds, *play.actions, out);
    } else {
        ApplyLookAndResponse(motion, nullptr, out);
    }
}

void CharacterFigure::ApplyLookAndResponse(const App::FigureMotion& motion,
                                           App::ActionPlayback* state, anim::Pose& out) const {
    if (m_head >= 0 && static_cast<std::size_t>(m_head) < out.joints.size()) {
        Pitch(out.joints[static_cast<std::size_t>(m_head)], motion.lying ? 0.0f : -motion.pitch);
    }
    const auto* action = motion.action;
    if (state && state->output.clip && action && action->response && action->reference) {
        const auto& active = *state->output.clip;
        const auto* upper = m_actions->Find(active.item, active.action, m_style, false);
        if (upper) {
            const auto layers = std::to_array<anim::BodyPoseLayer>(
                {{anim::BodyLayerKind::Additive, action->response, action->reference,
                  &upper->mask, action->responseWeight}});
            anim::EvaluateBodyLayers(out, layers, out, nullptr, nullptr, &state->scratch);
        }
    }
}

std::optional<glm::mat4> CharacterFigure::HandFrame(const anim::Pose& pose) const {
    if (m_hand < 0 || pose.joints.size() != m_skeleton.joints.size())
        return std::nullopt;
    std::array<float, 16> matrix{};
    if (!anim::ComputeJointMatrix(m_skeleton, pose, static_cast<std::size_t>(m_hand),
                                  matrix.data())) {
        return std::nullopt;
    }
    return glm::make_mat4(matrix.data()) * m_hand_local;
}

const CharacterFigure* CharacterModels::Find(std::string_view race, CharacterRole role) const {
    for (const auto candidate : FallbackRoles(role)) {
        for (const auto& entry : m_figures)
            if (entry.race == race && entry.role == candidate)
                return entry.figure.get();
    }
    return nullptr;
}

void CharacterModels::AssignTextureSets(std::int32_t first) {
    for (auto& entry : m_figures)
        entry.figure->m_texture_set = first + static_cast<std::int32_t>(entry.texture);
}

void VisitorFigures::SetRace(const luminumbra::body::BodyKey& key, std::string race) {
    for (auto& [known, id] : m_races) {
        if (known == key) {
            id = std::move(race);
            return;
        }
    }
    m_races.emplace_back(key, std::move(race));
}

const std::string& VisitorFigures::RaceOf(const luminumbra::body::BodyKey& key) const {
    for (const auto& [known, id] : m_races)
        if (known == key)
            return id;
    return m_default;
}

const App::PlayerFigure* VisitorFigures::FigureFor(const luminumbra::body::BodyKey& key) const {
    if (!m_models)
        return nullptr;
    const auto& race = RaceOf(key);
    return m_models->Find(race.empty() ? m_models->FirstRace() : race, CharacterRole::Visitor);
}

std::size_t CharacterModels::Load(const fs::path& root,
                                  const luminumbra::game::RaceBodies& races,
                                  std::vector<std::string>& errors) {
    const auto directory = root / kCharacterPacksDirectory;
    std::error_code ec;
    if (!fs::is_directory(directory, ec))
        return 0;
    std::vector<fs::path> packs;
    for (const auto& entry : fs::directory_iterator(directory, ec))
        if (entry.is_directory() && fs::exists(entry.path() / kCharacterPackFile))
            packs.push_back(entry.path());
    std::ranges::sort(packs);
    const auto before = m_figures.size();
    for (const auto& pack : packs)
        LoadPack(pack, races, errors);
    return m_figures.size() - before;
}

bool CharacterModels::LoadPack(const fs::path& directory,
                               const luminumbra::game::RaceBodies&,
                               std::vector<std::string>& errors) {
    const std::string name = directory.filename().string();
    CharacterPack pack;
    std::vector<std::string> problems;
    try {
        if (!ParseCharacterPack(ReadSmallFile(directory / kCharacterPackFile), pack, problems)) {
            for (const auto& problem : problems)
                errors.push_back("character pack " + name + ": " + problem);
            return false;
        }
    } catch (const std::exception& e) {
        errors.push_back("character pack " + name + ": " + e.what());
        return false;
    }
    if (std::ranges::any_of(m_figures, [&](const Entry& e) { return e.race == pack.race; })) {
        errors.push_back("character pack " + name + ": race " + pack.race + " is already loaded");
        return false;
    }
    std::vector<Entry> made;
    std::vector<TextureFiles> textures = m_textures;
    try {
        for (int index = 0; index < static_cast<int>(CharacterRole::Count); ++index) {
            const auto role = static_cast<CharacterRole>(index);
            const auto& files = pack.Entry(role);
            if (files.kit.empty())
                continue;
            const fs::path manifest = directory / files.kit;
            const std::string text = ReadSmallFile(manifest);
            // The pack is the installer's own, so its manifest is its own reviewed digest: the
            // files are still checked against what the manifest lists.
            const auto actions = files.actions.empty() ? fs::path{} : directory / files.actions;
            const auto kit = App::LoadBodyKit(manifest, luminumbra::body::Sha256Hex(text),
                                              actions, files.actions_sha256);
            auto figure = std::make_unique<CharacterFigure>();
            figure->m_actions = kit.actions;
            figure->m_style = pack.action_style;
            if (kit.actions && std::ranges::any_of(kit.actions->clips, [&](const auto& row) {
                    return row.grip.id != files.hand;
                })) {
                throw std::invalid_argument("action grip differs from the role hand socket");
            }
            figure->m_race = pack.race;
            figure->m_mesh = MeshOf(manifest, text).string();
            figure->m_scale = pack.scale;
            figure->m_skeleton = anim::BuildSkeleton(*kit.mesh);
            figure->m_clip_of.fill(-1);
            const auto add = [&](const App::BodyKitClip& listed) {
                for (int move = 0; move < static_cast<int>(Move::Count); ++move) {
                    if (listed.name != ClipOf(static_cast<Move>(move)))
                        continue;
                    figure->m_clip_of[static_cast<std::size_t>(move)] =
                        static_cast<int>(figure->m_clips.size());
                    figure->m_clips.push_back(anim::BuildClip(*listed.clip));
                    if (kit.actions) {
                        anim::BindClip(figure->m_skeleton, figure->m_clips.back());
                    }
                }
            };
            for (const auto& [clip_name, listed] : kit.coreClips)
                add(listed);
            for (const auto& listed : kit.clips)
                add(listed);
            const auto& geometry = *kit.companion->geometry;
            for (std::size_t r = 0; r < geometry.roles.size(); ++r) {
                if (geometry.roles[r].id != "head")
                    continue;
                for (const auto& binding : kit.companion->visual->bindings)
                    if (binding.role == r && binding.joint < figure->m_skeleton.joints.size())
                        figure->m_head = static_cast<int>(binding.joint);
            }
            figure->m_head_hidden = files.head_hidden;
            for (const auto& socket : geometry.sockets) {
                if (socket.id != files.hand)
                    continue;
                for (const auto& binding : kit.companion->visual->bindings) {
                    if (binding.role != socket.role ||
                        binding.joint >= figure->m_skeleton.joints.size())
                        continue;
                    constexpr float kUnit = 1.0f / static_cast<float>(luminumbra::body::kRigUnit);
                    const auto& at = socket.local.position;
                    const auto& turn = socket.local.rotation;
                    figure->m_hand = static_cast<int>(binding.joint);
                    figure->m_hand_local =
                        glm::translate(glm::mat4(1.0f), glm::vec3(at.x, at.y, at.z) * kUnit) *
                        glm::mat4_cast(
                            glm::normalize(glm::quat(static_cast<float>(turn.w) * kUnit,
                                                     static_cast<float>(turn.x) * kUnit,
                                                     static_cast<float>(turn.y) * kUnit,
                                                     static_cast<float>(turn.z) * kUnit)));
                }
            }
            if (!figure->Has(Move::Idle))
                throw std::invalid_argument(std::string(RoleName(role)) + " has no idle clip");
            // A locomotion clip plays at ground speed / the speed it was authored at, so the pack
            // has to say it: a clip without one would slide its feet, and a role is refused.
            const std::array<std::pair<Move, float>, 5> authored{
                {{Move::Walk, pack.clip_speeds.walk},
                 {Move::Jog, pack.clip_speeds.jog},
                 {Move::Run, pack.clip_speeds.run},
                 {Move::CrouchWalk, pack.clip_speeds.crouch_walk},
                 {Move::Crawl, pack.clip_speeds.crawl}}};
            MoveSpeeds speeds{
                .walk = 0.0f, .jog = 0.0f, .run = 0.0f, .crouch = 0.0f, .crawl = 0.0f};
            for (const auto& [move, speed] : authored) {
                if (!figure->Has(move))
                    continue;
                if (!(speed > 0.0f))
                    throw std::invalid_argument(
                        std::string(RoleName(role)) + " has a " + std::string(ClipOf(move)) +
                        " clip but the pack gives no clip_speeds_m_s for it");
                switch (move) {
                    case Move::Walk:
                        speeds.walk = speed;
                        break;
                    case Move::Jog:
                        speeds.jog = speed;
                        break;
                    case Move::Run:
                        speeds.run = speed;
                        break;
                    case Move::CrouchWalk:
                        speeds.crouch = speed;
                        break;
                    default:
                        speeds.crawl = speed;
                        break;
                }
            }
            figure->m_speeds = speeds;
            const TextureFiles files_here{
                files.albedo.empty() ? fs::path{} : directory / files.albedo,
                files.normal.empty() ? fs::path{} : directory / files.normal,
                files.orm.empty() ? fs::path{} : directory / files.orm};
            const auto texture = static_cast<std::size_t>(std::ranges::find(textures, files_here) -
                                                          textures.begin());
            if (texture == textures.size())
                textures.push_back(files_here);
            made.push_back({pack.race, role, std::move(figure), texture});
        }
    } catch (const std::exception& e) {
        errors.push_back("character pack " + name + ": " + e.what());
        return false;
    }
    for (auto& entry : made)
        m_figures.push_back(std::move(entry));
    m_textures = std::move(textures);
    return true;
}

} // namespace Luminumbra::Client
