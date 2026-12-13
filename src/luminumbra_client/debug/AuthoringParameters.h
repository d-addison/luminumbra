#pragma once
#include "ui/core/Parameter.h"
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>

namespace Luminumbra::Client::Debug {
// Detached draft. Host owns the values for at least as long as registered callbacks.
class ParameterDraft {
public:
    std::vector<UI::Parameter> fields;
    std::map<std::string, UI::Value> values;
    void Add(UI::Parameter parameter, UI::Value current) {
        values[parameter.id] = current;
        baseline[parameter.id] = std::move(current);
        fields.push_back(std::move(parameter));
    }
    void Add(UI::Parameter parameter) {
        auto value = parameter.initial;
        Add(std::move(parameter), std::move(value));
    }
    UI::ParameterAccess Access() {
        return {[this](const std::string& key) { return values.at(key); },
                [this](const std::string& key, const UI::Value& value) { values.at(key) = value; },
                {}};
    }
    nlohmann::json Changes() const {
        nlohmann::json result = nlohmann::json::object();
        for (const auto& [path, value] : values) {
            if (value == baseline.at(path))
                continue;
            const auto slash = path.rfind('/');
            // A vector is one configuration property. Never emit a partial JSON array.
            const auto parent = path.substr(0, slash);
            if (values.contains(parent + "/0")) {
                for (std::size_t i = 0;; ++i) {
                    const auto child = parent + "/" + std::to_string(i);
                    if (!values.contains(child))
                        break;
                    std::visit(
                        [&](const auto& component) {
                            result[nlohmann::json::json_pointer(child)] = component;
                        },
                        values.at(child));
                }
            } else
                std::visit(
                    [&](const auto& item) { result[nlohmann::json::json_pointer(path)] = item; },
                    value);
        }
        return result;
    }

private:
    std::map<std::string, UI::Value> baseline;
};

inline std::string ExportDraft(const std::filesystem::path& profile,
                               const std::string& filename,
                               nlohmann::json document) {
    if (!profile.is_absolute())
        return "No writable user profile configured";
    const auto dir = profile.parent_path() / "exports";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return "Cannot create exports directory";
    document["schema_version"] = 1;
    const auto output = dir / filename;
    std::ofstream file(output, std::ios::binary);
    file << document.dump(2) << '\n';
    file.close();
    return file ? "Wrote profile exports/" + filename : "Export failed. Check profile permissions.";
}
} // namespace Luminumbra::Client::Debug
