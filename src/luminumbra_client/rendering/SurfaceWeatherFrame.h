#pragma once

#include "LocalPrecipitation.h"
#include "Shader.h"
#include "luminumbra_common/systems/SurfaceWeather.h"

#include <glm/glm.hpp>
#include <map>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {

// Profile components match u_surfaceResponse. A physical ID takes precedence
// over a fallback inferred from the dry finish.
struct SurfaceWeatherFrame {
    std::map<std::string, glm::vec4, std::less<>> profiles;
    glm::mat4 ground{0};
    glm::vec4 history{0};
    glm::vec3 grid{0};
    glm::mat4 film{0}, pores{0}, dust{0}, moss{0};
    LocalPrecipitation local;
    glm::vec4 contact{0};    // ground patch: viewer XZ, fade radius, 1 when bound
    float snow_cover = 0.0f; // settled snow on open, level surfaces, 0 to 1

    [[nodiscard]] glm::vec4 Profile(std::string_view id, bool metallic = false) const {
        const auto it = profiles.find(id);
        if (it != profiles.end())
            return it->second;
        return profiles.at(metallic ? "painted_worn_metal" : "matte_dielectric");
    }

    void Prepare(const Systems::SurfaceWeather& state, float debug_wetness) {
        if (!state.tick) {
            history = {debug_wetness, debug_wetness, 0, 0};
            grid = glm::vec3(0);
            return;
        }
        const auto& global = state.global;
        history = {global.film, global.pores, global.dust, global.moss};
        grid = {state.originX, state.originZ, 1 / state.spacing};
        static_assert(Systems::SurfaceWeather::side == 4);
        for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) {
                const auto& sample = state.regions[static_cast<std::size_t>(row * 4 + col)];
                film[row][col] = sample.film;
                pores[row][col] = sample.pores;
                dust[row][col] = sample.dust;
                moss[row][col] = sample.moss;
            }
        }
    }
};

inline void UploadLocalPrecipitation(const Shader& shader, const SurfaceWeatherFrame* frame) {
    shader.setVec4("u_surfaceRoof", frame ? frame->local.roof : glm::vec4(0));
    if (frame && frame->local.roof.w > 0) {
        shader.setMat4("u_surfaceHeights", frame->local.heights);
        shader.setMat4("u_surfaceCatchment", frame->local.catchment);
    }
}

// Skirt height in metres for the props drawn next. Zero turns contact off.
inline void
UploadGroundContact(const Shader& shader, const SurfaceWeatherFrame* frame, float band) {
    const bool ready = frame && frame->contact.w > 0;
    shader.setVec4("u_groundContact",
                   ready ? glm::vec4(glm::vec3(frame->contact), band) : glm::vec4(0));
}

inline void UploadSurfaceWeather(const Shader& shader,
                                 const SurfaceWeatherFrame* frame,
                                 std::string_view material) {
    shader.setVec4("u_surfaceHistory", frame ? frame->history : glm::vec4(0));
    shader.setVec3("u_surfaceGrid", frame ? frame->grid : glm::vec3(0));
    if (!frame) {
        // Prop deposits still sample sky exposure with zero weather history.
        shader.setVec4("u_surfaceRoof", glm::vec4(0));
        return;
    }
    shader.setVec4("u_surfaceResponse", frame->Profile(material));
    shader.setMat4("u_surfaceGround", frame->ground);
    UploadLocalPrecipitation(shader, frame);
    if (frame->grid.z > 0) {
        shader.setMat4("u_surfaceFilm", frame->film);
        shader.setMat4("u_surfacePores", frame->pores);
        shader.setMat4("u_surfaceDust", frame->dust);
        shader.setMat4("u_surfaceMoss", frame->moss);
    }
}
} // namespace Luminumbra::Rendering
