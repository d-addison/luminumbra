#include "game/OwnBody.h"

#include "player/BodyView.h"

#include <glm/gtc/matrix_transform.hpp>

#include <memory>

namespace Luminumbra::Client {

namespace anim = luminumbra::animation;

std::shared_ptr<const Rendering::BodyViewFrame>
OwnBody::Dress(const CharacterFigure* figure,
               const std::shared_ptr<const Rendering::BodyViewFrame>& host,
               const App::FigureMotion& motion,
               float seconds) {
    m_hand.reset();
    if (!figure || !host) {
        m_skeleton.reset();
        m_palette.clear();
        m_play = {};
        return {};
    }
    if (figure->SkeletonOwner() != m_skeleton) {
        m_skeleton = figure->SkeletonOwner();
        m_play = {};
    }
    figure->Pose(motion, seconds, m_play, m_pose);
    anim::ComputeJointPalette(figure->skeleton(), m_pose, m_palette);

    auto frame = std::make_shared<Rendering::BodyViewFrame>(*host);
    frame->model = host->model * glm::scale(glm::mat4(1.0f), glm::vec3(figure->scale()));
    frame->palette = m_palette;
    const auto hidden = figure->HeadHidden(0);
    frame->interior = {hidden.first, hidden.count};
    if (const auto hand = figure->HandFrame(m_pose))
        m_hand = glm::dvec3(frame->model * (*hand)[3]);
    return frame;
}

} // namespace Luminumbra::Client
