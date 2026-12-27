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
    out = anim::MakeBindPose(skeleton());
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
            if (before && IsGait(*before) && IsGait(*move)) {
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
        out = anim::SamplePose(skeleton(), current, play.time);
        if (play.blend < 1.0f && play.from >= 0 &&
            static_cast<std::size_t>(play.from) < m_clips.size()) {
            const auto& left = m_clips[static_cast<std::size_t>(play.from)];
            const auto leaving = moveOf(play.from);
            const float rate = leaving ? ClipRate(*leaving, motion.speed, m_speeds) : 1.0f;
            play.blend = std::min(1.0f, play.blend + seconds / kBlendSeconds);
            play.from_time = Wrap(play.from_time + rate * seconds, left.duration);
            out = anim::BlendPoses(
                anim::SamplePose(skeleton(), left, play.from_time), out, play.blend);
        } else {
            play.blend = 1.0f;
            play.from = -1;
        }
    }
    if (m_head >= 0 && static_cast<std::size_t>(m_head) < out.joints.size())
        Pitch(out.joints[static_cast<std::size_t>(m_head)], motion.lying ? 0.0f : -motion.pitch);
}

std::optional<glm::mat4> CharacterFigure::HandFrame(const anim::Pose& pose) const {
    if (m_hand < 0 || pose.joints.size() != skeleton().joints.size())
        return std::nullopt;
    std::vector<float> globals;
    anim::ComputeGlobalMatrices(skeleton(), pose, globals);
    const auto at = static_cast<std::size_t>(m_hand) * 16;
    if (globals.size() < at + 16)
        return std::nullopt;
    return glm::make_mat4(globals.data() + at) * m_hand_local;
}

const CharacterFigure* CharacterModels::Find(std::string_view race, CharacterRole role) const {
    for (const auto candidate : FallbackRoles(role)) {
        for (const auto& entry : m_figures)
            if (entry.race == race && entry.role == candidate)
                return entry.figure.get();
    }
    return nullptr;
}

const CharacterFigure* CharacterModels::FindResident(std::string_view pack) const {
    for (const auto& entry : m_figures)
        if (entry.pack == pack && entry.role == CharacterRole::Villager)
            return entry.figure.get();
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

void CharacterModels::ResolveTorsoMounts(const anim::Skeleton& skeleton,
                                         const luminumbra::body::RigCompanion& companion,
                                         int& head,
                                         App::FigureMount& pelvis,
                                         App::FigureMount& spine) {
    head = -1;
    pelvis = App::FigureTorso{}.pelvis;
    spine = App::FigureTorso{}.spine;
    if (!companion.geometry || !companion.visual)
        return;
    const auto& geometry = *companion.geometry;
    const auto& bindings = companion.visual->bindings;
    const auto jointOf = [&](std::string_view role_id) {
        for (const auto& binding : bindings)
            if (binding.role < geometry.roles.size() &&
                geometry.roles[binding.role].id == role_id &&
                binding.joint < skeleton.joints.size())
                return static_cast<int>(binding.joint);
        return -1;
    };
    head = jointOf("head");
    const int neck = jointOf("neck");
    const auto inHeadSubtree = [&](int joint) {
        const std::size_t limit = skeleton.joints.size();
        int current = joint;
        for (std::size_t steps = 0;
             current >= 0 && static_cast<std::size_t>(current) < limit && steps < limit;
             ++steps) {
            if (current == head || current == neck)
                return true;
            current = skeleton.joints[static_cast<std::size_t>(current)].parentIndex;
        }
        return false;
    };
    const auto bindPositionOf = [&](int joint, glm::vec3& out) {
        if (joint < 0 || static_cast<std::size_t>(joint) >= skeleton.joints.size())
            return false;
        const auto& bone = skeleton.joints[static_cast<std::size_t>(joint)];
        for (const float value : bone.inverseBind)
            if (!std::isfinite(value))
                return false;
        const glm::dmat4 invBind(glm::make_mat4(bone.inverseBind));
        if (invBind[0][3] != 0.0 || invBind[1][3] != 0.0 || invBind[2][3] != 0.0 ||
            invBind[3][3] != 1.0)
            return false;
        const double det3 = glm::determinant(glm::dmat3(invBind));
        const double det4 = glm::determinant(invBind);
        if (!std::isfinite(det3) || std::abs(det3) <= 1e-12 || !std::isfinite(det4) ||
            std::abs(det4) <= 1e-12)
            return false;
        const glm::dvec3 pos(glm::inverse(invBind)[3]);
        for (int axis = 0; axis < 3; ++axis)
            if (!std::isfinite(pos[axis]) || std::abs(pos[axis]) > 1e6)
                return false;
        out = glm::vec3(pos);
        return true;
    };
    const auto mount = [&](App::FigureMount& at, std::string_view role_id) {
        if (at.joint >= 0)
            return;
        const int joint = jointOf(role_id);
        if (joint < 0 || inHeadSubtree(joint))
            return;
        glm::vec3 bind{};
        if (!bindPositionOf(joint, bind))
            return;
        at = {joint, bind};
    };
    mount(pelvis, "hips");
    mount(pelvis, "pelvis");
    mount(pelvis, "torso");
    mount(pelvis, "trunk");
    mount(spine, "spine");
    mount(spine, "chest");
    mount(spine, "torso");
    mount(spine, "trunk");
    if (pelvis.joint >= 0 && (spine.joint < 0 || spine.joint == pelvis.joint)) {
        spine = {pelvis.joint, pelvis.bind + glm::vec3(0.0f, 0.20f, 0.0f)};
    } else if (pelvis.joint < 0 && spine.joint >= 0) {
        pelvis = {spine.joint, spine.bind - glm::vec3(0.0f, 0.20f, 0.0f)};
    }
}

bool CharacterModels::LoadPack(const fs::path& directory,
                               const luminumbra::game::RaceBodies& races,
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
    const bool playable = pack.Resolve(CharacterRole::Player) != nullptr;
    for (const auto& existing : m_figures) {
        if (existing.pack == name ||
            (playable && existing.race == pack.race && existing.role != CharacterRole::Villager)) {
            errors.push_back("character pack " + name + ": duplicate pack or playable race");
            return false;
        }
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
            const auto kit = App::LoadBodyKit(manifest, luminumbra::body::Sha256Hex(text));
            auto figure = std::make_unique<CharacterFigure>(anim::BuildSkeleton(*kit.mesh));
            figure->m_race = pack.race;
            figure->m_mesh = MeshOf(manifest, text).string();
            figure->m_scale = pack.scale;
            figure->m_clip_of.fill(-1);
            const auto add = [&](const App::BodyKitClip& listed) {
                for (int move = 0; move < static_cast<int>(Move::Count); ++move) {
                    if (listed.name != ClipOf(static_cast<Move>(move)))
                        continue;
                    figure->m_clip_of[static_cast<std::size_t>(move)] =
                        static_cast<int>(figure->m_clips.size());
                    figure->m_clips.push_back(anim::BuildClip(*listed.clip));
                }
            };
            for (const auto& [clip_name, listed] : kit.coreClips)
                add(listed);
            for (const auto& listed : kit.clips)
                add(listed);
            const auto& geometry = *kit.companion->geometry;
            ResolveTorsoMounts(figure->skeleton(),
                               *kit.companion,
                               figure->m_head,
                               figure->m_pelvis,
                               figure->m_spine);
            figure->m_head_hidden = files.head_hidden;
            for (const auto& socket : geometry.sockets) {
                if (socket.id != files.hand)
                    continue;
                for (const auto& binding : kit.companion->visual->bindings) {
                    if (binding.role != socket.role ||
                        binding.joint >= figure->skeleton().joints.size())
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
            if (role == CharacterRole::Villager && !figure->Has(Move::Walk))
                throw std::invalid_argument("villager has no walk clip");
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
            made.push_back({name, pack.race, role, std::move(figure), texture});
        }
    } catch (const std::exception& e) {
        errors.push_back("character pack " + name + ": " + e.what());
        return false;
    }
    for (auto& entry : made)
        m_figures.push_back(std::move(entry));
    m_textures = std::move(textures);
    // A resident-only pack never names the default race of the players or the visitors.
    if (m_first_selectable.empty() && (playable || pack.Resolve(CharacterRole::Visitor) != nullptr) &&
        races.Find(pack.race).selectable)
        m_first_selectable = pack.race;
    return true;
}

} // namespace Luminumbra::Client
