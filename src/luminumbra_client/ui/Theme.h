#pragma once

#include <map>
#include <string>

namespace Luminumbra::Client::UI {

// Available even before the asset root is mounted, e.g. during ImGui bootstrap.
struct Theme {
    std::string id = "C";
    std::map<std::string, std::string> colors{{"ink", "#fff3dc"},
                                              {"muted", "#d0d4c3"},
                                              {"accent", "#8af0d1"},
                                              {"highlight", "#ffda92"},
                                              {"inverse", "#0a2425"},
                                              {"paper", "#091415"},
                                              {"panel", "#102021"},
                                              {"field", "#1d3132"},
                                              {"hover", "#26433e"},
                                              {"rule", "#6f6851"},
                                              {"rail", "#728d84"}};

    // RmlUi 6.1 has theme media queries but no CSS custom properties.
    // Expand only the known colour names, retaining optional trailing alpha bytes.
    void Expand(std::string& css) const {
        for (const auto& [key, color] : colors) {
            const auto token = "$" + key;
            std::size_t at = 0;
            while ((at = css.find(token, at)) != std::string::npos) {
                css.replace(at, token.size(), color);
                at += color.size();
            }
        }
    }
};

} // namespace Luminumbra::Client::UI
