#pragma once

#include "luminumbra_client/ui/GraphicsSettingRows.h"
#include "luminumbra_common/core/GraphicsCapabilitySettings.h"
#include "luminumbra_common/core/GraphicsPresetClassifier.h"
#include "luminumbra_common/core/GraphicsPresets.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Luminumbra::Client {

enum class GraphicsEditKind {
    Preset,
    Reset,
    Override,
    DetectApply,
    Feature, // key and a string value, see GraphicsFeatureValues
    ResetFeatures
};

struct GraphicsEdit {
    GraphicsEditKind kind = GraphicsEditKind::Reset;
    luminumbra::core::GraphicsPreset preset = luminumbra::core::GraphicsPreset::Ultra;
    std::string key;
    luminumbra::core::GraphicsOverrideValue value = 1.0;
};

inline std::string GraphicsHardwareSummary(const luminumbra::core::GraphicsHardwareInputs& inputs) {
    // Driver strings are bounded before display/persistence, including fixture inputs.
    return "GPU: " + inputs.renderer.substr(0, luminumbra::core::kMaxGraphicsIdentityBytes) +
           " | CPU threads: " + std::to_string(inputs.logicalProcessorCount) + " | VRAM: " +
           (inputs.dedicatedVideoMemoryBytes
                ? std::to_string(*inputs.dedicatedVideoMemoryBytes / (1024 * 1024)) + " MiB"
                : "unknown");
}

// Pure reduction. Detection inputs must be freshly collected by the context-thread host.
// Invalid requests leave the result untouched, including invalid preset enum values.
inline bool
ReduceGraphicsSettings(const luminumbra::core::GraphicsSettings& current,
                       const GraphicsEdit& edit,
                       const std::optional<luminumbra::core::GraphicsHardwareInputs>& detected,
                       luminumbra::core::GraphicsSettings& result,
                       std::string& error) {
    using namespace luminumbra::core;
    auto candidate = current;
    switch (edit.kind) {
        case GraphicsEditKind::Preset:
            if (!SelectGraphicsPreset(candidate, edit.preset)) {
                error = "Invalid graphics preset";
                return false;
            }
            break;
        case GraphicsEditKind::Reset:
            ResetGraphicsOverrides(candidate);
            break;
        case GraphicsEditKind::Override:
            // Allow one bounded candidate key before validating against the resolver.
            // The only string value is the four-byte blur enum.
            if (edit.key.size() > 32 || (std::holds_alternative<std::string>(edit.value) &&
                                         std::get<std::string>(edit.value).size() > 4)) {
                error = "Invalid graphics setting";
                return false;
            }
            candidate.overrides[edit.key] = edit.value;
            break;
        case GraphicsEditKind::DetectApply: {
            if (!detected) {
                error = "Hardware detection unavailable";
                return false;
            }
            const auto recommendation = ClassifyGraphicsPreset(*detected);
            if (!SelectGraphicsPreset(candidate, recommendation.preset))
                return false;
            candidate.detection = {.observed_hardware = GraphicsHardwareSummary(*detected),
                                   .rules_revision = recommendation.rulesRevision,
                                   .recommended_preset = recommendation.preset};
            break;
        }
        case GraphicsEditKind::Feature: {
            const auto* value = std::get_if<std::string>(&edit.value);
            if (value == nullptr || !SetGraphicsFeature(candidate.features, edit.key, *value)) {
                error = "Invalid graphics setting";
                return false;
            }
            break;
        }
        case GraphicsEditKind::ResetFeatures:
            candidate.features = {};
            break;
        default:
            error = "Invalid graphics action";
            return false;
    }
    ResolvedGraphics resolved;
    if (!ResolveGraphics(candidate, {}, resolved, error))
        return false;
    result = std::move(candidate);
    error.clear();
    return true;
}

struct GraphicsSettingsDisplay {
    luminumbra::core::ResolvedGraphics effective;
    luminumbra::core::GraphicsFeatures features;
    GraphicsRows rows;
    std::string preset_label;
    std::string hardware;
    std::string status;
};

// Pure display projection: Custom retains the saved base; temporary effective values are marked.
inline GraphicsSettingsDisplay
BuildGraphicsSettingsDisplay(const luminumbra::core::GraphicsSettings& settings,
                             const luminumbra::core::GraphicsOverrides& session,
                             const std::string& status) {
    using namespace luminumbra::core;
    GraphicsSettingsDisplay display;
    display.features = settings.features;
    std::string error;
    if (!ResolveGraphics(settings, session, display.effective, error)) {
        display.status = error;
        return display;
    }
    const std::string base(GraphicsPresetDisplayName(settings.base_preset));
    display.preset_label = display.effective.custom ? "Custom (base: " + base + ")" : base;
    if (!session.empty())
        display.preset_label += " | Session overrides active; controls show effective values";
    if (settings.detection.rules_revision != 0) {
        display.hardware =
            settings.detection.observed_hardware + " | Recommended: " +
            std::string(GraphicsPresetDisplayName(settings.detection.recommended_preset));
    }
    display.status = status;
    return display;
}

// Context-thread transaction state, with explicit time supplied by the host for deterministic
// debounce tests. No renderer, environment reads, filesystem operations or callbacks.
class GraphicsSettingsState {
public:
    GraphicsSettingsState(luminumbra::core::GraphicsSettings settings,
                          luminumbra::core::GraphicsOverrides session,
                          std::string status = {})
        : m_settings(std::move(settings))
        , m_session(std::move(session))
        , m_status(std::move(status)) {}

    bool Stage(const GraphicsEdit& edit,
               const std::optional<luminumbra::core::GraphicsHardwareInputs>& detected = {}) {
        luminumbra::core::GraphicsSettings candidate;
        std::string error;
        if (!ReduceGraphicsSettings(
                m_pending ? *m_pending : m_settings, edit, detected, candidate, error)) {
            m_status = std::move(error);
            return false;
        }
        luminumbra::core::ResolvedGraphics effective;
        if (!luminumbra::core::ResolveGraphics(candidate, m_session, effective, error)) {
            m_status = std::move(error);
            return false;
        }
        // Refuse a choice that would be saved as active while something else runs.
        if (edit.kind == GraphicsEditKind::Feature) {
            const auto row = m_rows.find(edit.key);
            if (row != m_rows.end() &&
                (row->second.locked || std::ranges::find(row->second.unavailable_options,
                                                         std::get<std::string>(edit.value)) !=
                                           row->second.unavailable_options.end())) {
                m_status = row->second.reason;
                return false;
            }
        }
        m_pending = std::move(candidate);
        m_candidate = {};
        m_apply_error.clear();
        m_status = "Applying graphics";
        return true;
    }

    // Replay an admitted snapshot through the same render-thread apply path.
    void Restore(const luminumbra::core::GraphicsSettings& saved) {
        m_pending = saved;
        m_candidate = {};
        m_status = "Restoring graphics";
        m_apply_error.clear();
    }
    const std::optional<luminumbra::core::GraphicsSettings>& Pending() const {
        return m_pending;
    }
    const luminumbra::core::GraphicsSettings& Settings() const {
        return m_settings;
    }
    // Resolve without publishing. The renderer can still refuse the transaction.
    bool ResolveForApply(const luminumbra::core::AdapterCapabilities& adapter,
                         float fov,
                         float hud_scale,
                         luminumbra::core::ResolvedGraphics& result,
                         std::string& error,
                         luminumbra::core::FramePacing pacing) {
        m_candidate = luminumbra::core::ResolveGraphicsCapabilities(
            m_pending ? *m_pending : m_settings,
            adapter,
            m_session,
            {.pacing = pacing, .fov = fov, .hud_scale = hud_scale},
            m_active.effective ? &*m_active.effective : nullptr);
        error = m_candidate.error;
        if (!m_candidate.effective)
            return false;
        m_candidate_fingerprint = adapter.fingerprint;
        m_candidate_rows = BuildGraphicsRows(adapter, m_candidate.unavailable);
        result = m_candidate.effective->graphics;
        return true;
    }

    // Called after successful startup or a successful edit. An incomplete probe
    // never replaces a previously verified identity.
    bool ConfirmCapabilities() {
        if (!m_candidate.effective)
            return false;
        m_active = std::exchange(m_candidate, {});
        m_rows = std::exchange(m_candidate_rows, {});
        if (m_candidate_fingerprint.empty() ||
            m_candidate_fingerprint == m_settings.last_verified_fingerprint)
            return false;
        m_settings.last_verified_fingerprint = m_candidate_fingerprint;
        return true;
    }

    void Applied(bool success, double now) {
        if (!m_pending)
            return;
        if (success) {
            m_settings = std::move(*m_pending);
            ConfirmCapabilities();
            ScheduleSave(now);
        } else {
            m_apply_error = m_candidate.error.empty()
                                ? "Graphics apply failed; previous values retained"
                                : m_candidate.error;
            m_candidate = {};
            m_status.clear();
        }
        m_pending.reset();
    }

    void ScheduleSave(double now) {
        m_save_pending = true;
        m_save_at = now + 0.5;
        m_status = "Graphics applied; waiting to save";
    }
    bool SaveDue(double now) const {
        return m_save_pending && !m_pending && now >= m_save_at;
    }
    bool SavePending() const {
        return m_save_pending;
    }
    void Saved(bool success) {
        m_save_pending = false; // Explicit retry or another edit can schedule a new attempt.
        m_status = success ? "Graphics saved" : "Save failed; graphics are active for this session";
    }
    GraphicsSettingsDisplay Display() const {
        const auto status = m_status + (m_apply_error.empty() ? ""
                                        : m_status.empty()    ? m_apply_error
                                                              : " | " + m_apply_error);
        auto display = BuildGraphicsSettingsDisplay(
            m_pending && !m_active.effective ? *m_pending : m_settings, m_session, status);
        if (m_active.effective) {
            display.effective = m_active.effective->graphics;
            display.features = m_active.effective->features;
            display.rows = m_rows;
            if (display.effective.base_preset != m_settings.base_preset) {
                display.preset_label = "Active " +
                                       std::string(luminumbra::core::GraphicsPresetDisplayName(
                                           display.effective.base_preset)) +
                                       " | Requested " + display.preset_label;
            }
            const auto append = [&](std::string_view message) {
                if (!display.status.empty())
                    display.status += " | ";
                display.status += message;
            };
            if (!m_active.fallback_notice.empty())
                append(m_active.fallback_notice);
            for (const auto& reason : m_active.unavailable)
                append(reason.message);
            if (!m_active.pending_restart.empty())
                append("Restart required to apply display changes.");
        }
        return display;
    }

private:
    luminumbra::core::GraphicsSettings m_settings;
    luminumbra::core::GraphicsOverrides m_session;
    std::optional<luminumbra::core::GraphicsSettings> m_pending;
    luminumbra::core::GraphicsCapabilityState m_active;
    luminumbra::core::GraphicsCapabilityState m_candidate;
    std::string m_candidate_fingerprint;
    GraphicsRows m_rows;
    GraphicsRows m_candidate_rows;
    std::string m_status;
    std::string m_apply_error;
    bool m_save_pending = false;
    double m_save_at = 0.0;
};

} // namespace Luminumbra::Client
