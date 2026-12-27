#include "game/OwnBody.h"

#include "player/BodyView.h"

#include <glm/gtc/matrix_transform.hpp>

#include <memory>

namespace Luminumbra::Client {

namespace anim = luminumbra::animation;

void OwnBody::ResetSession() {
    m_play = {};
    m_figure = nullptr;
    m_hand.reset();
    m_presented.reset();
    m_scene = nullptr;
    m_session = nullptr;
    m_bodyKey.reset();
}

std::shared_ptr<const Rendering::BodyViewFrame>
OwnBody::Dress(const CharacterFigure* figure,
               const std::shared_ptr<const Rendering::BodyViewFrame>& host,
               const App::FigureMotion& motion,
               float seconds) {
    m_hand.reset();
    if (!figure || !host) {
        m_figure = nullptr;
        return {};
    }
    if (figure != m_figure) {
        m_figure = figure;
        m_play.ResetModel();
        figure->Prepare(m_play, m_pose);
    }
    figure->Pose(motion, seconds, m_play, m_pose);

    auto frame = std::make_shared<Rendering::BodyViewFrame>();
    frame->model = host->model * glm::scale(glm::mat4(1.0f), glm::vec3(figure->scale()));
    frame->eye_mm = host->eye_mm;
    frame->camera_mm = host->camera_mm;
    frame->yaw = host->yaw;
    frame->pitch = host->pitch;
    frame->roll = host->roll;
    frame->retracted = host->retracted;
    frame->third_person = host->third_person;
    frame->aiming_down_sights = host->aiming_down_sights;
    anim::ComputeJointPalette(figure->skeleton(), m_pose, frame->palette);
    const auto hidden = figure->HeadHidden(0);
    frame->interior = {hidden.first, hidden.count};
    if (const auto hand = figure->HandFrame(m_pose))
        m_hand = glm::dvec3(frame->model * (*hand)[3]);
    return frame;
}

} // namespace Luminumbra::Client
