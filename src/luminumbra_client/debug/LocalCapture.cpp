#include "debug/LocalCapture.h"

#include "authoring/PrefabDigest.h"
#include "core/FilesystemPath.h"
#include "core/GraphicsPresetClassifier.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace Luminumbra::Client::Debug {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;

std::string Digest(std::string_view bytes) {
    return Luminumbra::Authoring::Detail::Sha256(
        {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
}

bool ReadFile(const fs::path& path, std::size_t& remaining, std::string& bytes) {
    if (!fs::is_regular_file(fs::symlink_status(path)))
        return false;
    Filesystem::ReplacementSafeInputFile input;
    if (!input.open(path))
        return false;
    std::error_code error;
    const auto size = input.size(error);
    if (error || !size || size > remaining)
        return false;
    bytes.resize(static_cast<std::size_t>(size));
    if (!input.read(bytes.data(), bytes.size()) || input.size(error) != size || error)
        return false;
    remaining -= bytes.size();
    return true;
}

bool WriteFile(const fs::path& path, std::size_t& remaining, std::string_view bytes) {
    if (bytes.size() > remaining)
        return false;
    std::FILE* file = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&file, path.c_str(), L"wbx") != 0)
        return false;
#else
    file = std::fopen(path.c_str(), "wbx");
#endif
    if (!file)
        return false;
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    if (std::fclose(file) != 0 || !written)
        return false;
    remaining -= bytes.size();
    return true;
}

Json Metrics(const CaptureObservation& frame) {
    Json rows = Json::array();
    const auto append = [&](const auto& panel) {
        if (!panel || panel->module.front() != '\0')
            return;
        for (std::size_t i = 0; i < std::min(panel->metric_count, panel->metrics.size()); ++i) {
            const auto& metric = panel->metrics[i];
            rows.push_back(
                {{"panel", panel->id.data()},
                 {"id", metric.id.data()},
                 {"unit", metric.unit.data()},
                 {"source", metric.source.data()},
                 {"availability", luminumbra::core::MetricAvailabilityName(metric.availability)},
                 {"age_frames", metric.age_frames ? Json(*metric.age_frames) : Json(nullptr)},
                 {"value", metric.value ? Json(*metric.value) : Json(nullptr)}});
        }
    };
    append(frame.hud);
    for (const auto& panel : frame.gpu.panels)
        append(panel);
    return rows;
}

Json Logs(const DeveloperLogSink& sink, bool include_private) {
    Json records = Json::array();
    for (const auto& entry : sink.Snapshot()) {
        Json row = {{"sequence", entry.sequence},
                    {"severity", static_cast<int>(entry.severity)},
                    {"timestamp_ms",
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         entry.timestamp.time_since_epoch())
                         .count()},
                    {"truncated", entry.truncated}};
        // Unstructured text may contain console input, paths and world identifiers.
        if (include_private)
            row["message"] = entry.message;
        records.push_back(std::move(row));
    }
    return records;
}

bool ValidFrame(const CaptureObservation& frame) {
    const auto& camera = frame.camera;
    return !frame.revision.empty() && frame.revision.size() <= 128 && !frame.version.empty() &&
           frame.version.size() <= 256 &&
           frame.vendor.size() <= luminumbra::core::kMaxGraphicsIdentityBytes &&
           frame.renderer.size() <= luminumbra::core::kMaxGraphicsIdentityBytes &&
           std::isfinite(frame.render_scale) && frame.render_scale > 0 && camera.width > 0 &&
           camera.height > 0 && camera.vertical_fov_degrees > 0 &&
           camera.vertical_fov_degrees < 180 && camera.near_plane > 0 &&
           camera.far_plane > camera.near_plane && std::isfinite(camera.far_plane);
}
} // namespace

LocalCapture::~LocalCapture() {
    Cancel();
}

void LocalCapture::Cancel() {
    if (m_session.active)
        Rendering::EndFrameCapture(m_session);
    if (!m_directory.empty()) {
        std::error_code error;
        fs::remove_all(m_directory, error);
        m_directory.clear();
    }
}

bool LocalCapture::Begin(const fs::path& directory, BundleMode mode, std::size_t limit) {
    if (!m_directory.empty() || directory.empty() || !limit || limit > kByteLimit ||
        (mode != BundleMode::Public && mode != BundleMode::Private &&
         mode != BundleMode::PrivateRenderDoc))
        return false;
    try {
        const auto path = Filesystem::AbsolutePath(directory);
        fs::create_directories(path.parent_path());
        if (!fs::create_directory(path))
            return false;
        m_directory = path;
        fs::permissions(path, fs::perms::owner_all, fs::perm_options::replace);
        m_mode = mode;
        m_limit = limit;
        m_session = {};
        if (mode == BundleMode::PrivateRenderDoc)
            m_session =
                Rendering::BeginFrameCapture({"frame"}, Filesystem::GenericUtf8PathString(path));
        return true;
    } catch (const std::exception&) {
        Cancel();
        return false;
    }
}

CommandResult LocalCapture::Finish(const CaptureObservation& frame,
                                   const DeveloperConsole& console) {
    if (m_directory.empty())
        return {false, "No capture in progress"};
    const auto fail = [&](const char* reason) {
        Cancel();
        return CommandResult{false, reason};
    };
    try {
        const auto sdk = Rendering::EndFrameCapture(m_session);
        if (!ValidFrame(frame))
            return fail("Capture frame unavailable");
        const bool include_private = m_mode != BundleMode::Public;
        const auto& camera = frame.camera;
        const bool adapter = !frame.vendor.empty() && !frame.renderer.empty();
        Json manifest = {
            {"schema", "luminumbra.local.capture.v1"},
            {"revision", frame.revision},
            {"version", frame.version},
            {"private_world", include_private},
            {"config",
             {{"width", camera.width},
              {"height", camera.height},
              {"render_scale", frame.render_scale},
              {"wireframe", frame.wireframe}}},
            {"camera",
             {{"vertical_fov_degrees", camera.vertical_fov_degrees},
              {"near", camera.near_plane},
              {"far", camera.far_plane}}},
            {"adapter",
             {{"source", "OpenGL rendering context"},
              {"availability", adapter ? "available" : "unavailable"}}},
            {"logs", "logs.json"},
            {"renderdoc", m_mode == BundleMode::PrivateRenderDoc ? "unavailable" : "not_requested"},
            {"artifacts", Json::object()}};
        if (adapter) {
            manifest["adapter"]["vendor"] = frame.vendor;
            manifest["adapter"]["renderer"] = frame.renderer;
            manifest["adapter"]["software"] = frame.software;
        }
        if (include_private) {
            const auto finite = [](float value) {
                return std::isfinite(value);
            };
            if (!std::ranges::all_of(camera.position, finite) ||
                !std::ranges::all_of(camera.forward, finite))
                return fail("Capture camera unavailable");
            manifest["camera"]["position"] = camera.position;
            manifest["camera"]["forward"] = camera.forward;
        }
        auto& artifacts = manifest["artifacts"];
        auto remaining = m_limit;
        auto describe = [&](const char* name, std::string_view bytes) {
            artifacts[name] = {{"bytes", bytes.size()}, {"sha256", Digest(bytes)}};
        };
        auto save = [&](const char* name, const Json& document) {
            const auto bytes = document.dump(-1, ' ', false, Json::error_handler_t::replace);
            if (!WriteFile(m_directory / name, remaining, bytes))
                return false;
            describe(name, bytes);
            return true;
        };
        if (sdk.capture_started) {
            const auto path = Filesystem::PathFromUtf8(sdk.capture_file);
            std::string bytes;
            if (m_mode != BundleMode::PrivateRenderDoc || path.extension() != ".rdc" ||
                !fs::equivalent(path.parent_path(), m_directory) ||
                !ReadFile(path, remaining, bytes))
                return fail("RenderDoc artifact missing, outside capture or over budget");
            if (path.filename() != "frame.rdc")
                fs::rename(path, m_directory / "frame.rdc");
            describe("frame.rdc", bytes);
            manifest["renderdoc"] = "available";
        }
        if (!save("logs.json", Logs(*console.Log(), include_private)) ||
            !save("metrics.json", Metrics(frame)) ||
            (include_private && !save("modules.json", console.PrivateCaptureContext())) ||
            !WriteFile(m_directory / "manifest.json", remaining, manifest.dump(2)) ||
            !Verify(m_directory, m_limit))
            return fail("Capture over budget or artifact verification failed");
        const auto message = "Saved local capture " +
                             Filesystem::GenericUtf8PathString(m_directory) + " (RenderDoc " +
                             manifest.at("renderdoc").get<std::string>() + ")";
        m_directory.clear();
        return {true, message};
    } catch (const std::exception&) {
        return fail("Capture write failed");
    }
}

bool LocalCapture::Verify(const fs::path& directory, std::size_t limit) {
    try {
        if (limit > kByteLimit || !fs::is_directory(fs::symlink_status(directory)))
            return false;
        std::string bytes;
        auto remaining = std::min<std::size_t>(limit, 32 * 1024);
        if (!ReadFile(directory / "manifest.json", remaining, bytes))
            return false;
        remaining = limit - bytes.size();
        const auto manifest = Json::parse(bytes);
        const auto& artifacts = manifest.at("artifacts");
        const bool private_world = manifest.at("private_world").get<bool>();
        const auto sdk = manifest.at("renderdoc").get<std::string>();
        if (manifest.at("schema") != "luminumbra.local.capture.v1" ||
            !manifest.at("revision").is_string() || !manifest.at("config").is_object() ||
            !manifest.at("camera").is_object() || manifest.at("logs") != "logs.json" ||
            !artifacts.is_object() || !artifacts.contains("logs.json") ||
            !artifacts.contains("metrics.json") ||
            artifacts.contains("modules.json") != private_world ||
            (!private_world && sdk != "not_requested") ||
            (sdk != "available" && sdk != "unavailable" && sdk != "not_requested") ||
            artifacts.contains("frame.rdc") != (sdk == "available"))
            return false;
        for (const auto& [name, identity] : artifacts.items()) {
            if ((name != "logs.json" && name != "metrics.json" && name != "modules.json" &&
                 name != "frame.rdc") ||
                !ReadFile(directory / name, remaining, bytes) ||
                identity.at("bytes") != bytes.size() || identity.at("sha256") != Digest(bytes))
                return false;
        }
        for (const auto& entry : fs::directory_iterator(directory)) {
            const auto name = entry.path().filename().string();
            if (name != "manifest.json" && !artifacts.contains(name))
                return false;
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace Luminumbra::Client::Debug
