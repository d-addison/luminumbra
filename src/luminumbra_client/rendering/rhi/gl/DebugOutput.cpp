#include "DebugOutput.h"
#include "../ClientBackend.h"
#include "../DebugOutput.h"

#include "core/Log.h"
#include "core/RuntimeScenarioConfig.h"
#include "luminumbra_common/core/Environment.h"

#include <atomic>

namespace Luminumbra::Rendering::Rhi {

namespace {

// Installation survives driver calls; message telemetry lives in the runtime counters.
std::atomic<bool>& InstalledState() {
    static std::atomic<bool> installed{false};
    return installed;
}

const char* source_str(GLenum source) {
    switch (source) {
        case GL_DEBUG_SOURCE_API:
            return "API";
        case GL_DEBUG_SOURCE_WINDOW_SYSTEM:
            return "WindowSystem";
        case GL_DEBUG_SOURCE_SHADER_COMPILER:
            return "ShaderCompiler";
        case GL_DEBUG_SOURCE_THIRD_PARTY:
            return "ThirdParty";
        case GL_DEBUG_SOURCE_APPLICATION:
            return "Application";
        case GL_DEBUG_SOURCE_OTHER:
            return "Other";
        default:
            return "Unknown";
    }
}

const char* type_str(GLenum type) {
    switch (type) {
        case GL_DEBUG_TYPE_ERROR:
            return "Error";
        case GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR:
            return "Deprecated";
        case GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR:
            return "UndefinedBehavior";
        case GL_DEBUG_TYPE_PORTABILITY:
            return "Portability";
        case GL_DEBUG_TYPE_PERFORMANCE:
            return "Performance";
        case GL_DEBUG_TYPE_MARKER:
            return "Marker";
        case GL_DEBUG_TYPE_PUSH_GROUP:
            return "PushGroup";
        case GL_DEBUG_TYPE_POP_GROUP:
            return "PopGroup";
        case GL_DEBUG_TYPE_OTHER:
            return "Other";
        default:
            return "Unknown";
    }
}

const char* severity_str(GLenum severity) {
    switch (severity) {
        case GL_DEBUG_SEVERITY_HIGH:
            return "HIGH";
        case GL_DEBUG_SEVERITY_MEDIUM:
            return "MEDIUM";
        case GL_DEBUG_SEVERITY_LOW:
            return "LOW";
        case GL_DEBUG_SEVERITY_NOTIFICATION:
            return "NOTIFICATION";
        default:
            return "?";
    }
}

} // namespace

void GLAPIENTRY Gl::debug_message_router(GLenum source,
                                         GLenum type,
                                         GLuint id,
                                         GLenum severity,
                                         GLsizei length,
                                         const GLchar* message,
                                         const void* user_param) {
    (void)length;
    (void)user_param;

    // Preserve the application callback's noisy driver-message suppression list.
    if (id == 131169 || id == 131185 || id == 131218 || id == 131204) {
        return;
    }
    auto& counters = Client::ScenarioHarness::GetGLDebugRuntimeCounters();
    counters.messages.fetch_add(1, std::memory_order_relaxed);

    // Count both API errors and high-severity messages as runtime errors.
    const bool is_error = (type == GL_DEBUG_TYPE_ERROR) || (severity == GL_DEBUG_SEVERITY_HIGH);
    if (is_error) {
        counters.errors.fetch_add(1, std::memory_order_relaxed);
        LUMINUMBRA_CORE_ERROR("[GL][{}][{}][{}] id={} {}",
                              source_str(source),
                              type_str(type),
                              severity_str(severity),
                              id,
                              message ? message : "");
        return;
    }

    switch (severity) {
        case GL_DEBUG_SEVERITY_NOTIFICATION:
            // Suppressed at the driver level by default (glDebugMessageControl), so
            // this branch only runs in LUMIN_GL_DEBUG=verbose mode. Keep it quiet (trace).
            counters.notifications.fetch_add(1, std::memory_order_relaxed);
            LUMINUMBRA_CORE_TRACE("[GL][{}][{}][NOTIFICATION] id={} {}",
                                  source_str(source),
                                  type_str(type),
                                  id,
                                  message ? message : "");
            break;
        default: // LOW / MEDIUM warnings, perf tips, deprecation, portability.
            counters.warnings.fetch_add(1, std::memory_order_relaxed);
            LUMINUMBRA_CORE_WARN("[GL][{}][{}][{}] id={} {}",
                                 source_str(source),
                                 type_str(type),
                                 severity_str(severity),
                                 id,
                                 message ? message : "");
            break;
    }
}

bool install_debug_output() {
    if (InstalledState().load(std::memory_order_acquire)) {
        return true; // idempotent
    }
    // Vulkan reads the same switch when it opens, for its validation layer.
    if (ClientBackend::current())
        return false;

    // Opt-in gate: default-OFF because SYNCHRONOUS debug output is slow.
    const auto flag = Core::ReadEnvironment("LUMIN_GL_DEBUG");
    if (!flag || flag->empty() || *flag == "0") {
        return false;
    }
    const bool verbose = (*flag == "verbose");

    // KHR_debug entry points are core in 4.3+. Guard on non-null anyway: a context
    // created without the debug bit (or an exotic loader) may leave them null, and
    // we must degrade to a silent no-op rather than crash.
#ifdef GL_VERSION_4_3
    if (glDebugMessageCallback == nullptr || glDebugMessageControl == nullptr) {
        LUMINUMBRA_CORE_WARN("LUMIN_GL_DEBUG set but KHR_debug entry points are unavailable; GL "
                             "debug output disabled");
        return false;
    }

    glEnable(GL_DEBUG_OUTPUT);
    // SYNCHRONOUS: deliver each message on the callstack of the offending GL call so
    // the logged location is actionable (and so a breakpoint in the router lands on
    // the culprit). This is the slow part — hence the env gate.
    glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
    glDebugMessageCallback(&Gl::debug_message_router, nullptr);

    // Default filter: enable everything, then suppress NOTIFICATION severity unless
    // running verbose. NOTIFICATION is mostly buffer-residency / redundant-state spam.
    glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, GL_DONT_CARE, 0, nullptr, GL_TRUE);
    if (!verbose) {
        glDebugMessageControl(
            GL_DONT_CARE, GL_DONT_CARE, GL_DEBUG_SEVERITY_NOTIFICATION, 0, nullptr, GL_FALSE);
    }

    InstalledState().store(true, std::memory_order_release);
    LUMINUMBRA_CORE_INFO(
        "GL KHR_debug output installed (synchronous{}); routing driver messages to the engine log",
        verbose ? ", verbose" : ", notifications suppressed");
    return true;
#else
    (void)verbose;
    LUMINUMBRA_CORE_WARN(
        "LUMIN_GL_DEBUG set but build lacks GL 4.3 KHR_debug headers; GL debug output disabled");
    return false;
#endif
}

void uninstall_debug_output() {
#ifdef GL_VERSION_4_3
    if (InstalledState().exchange(false, std::memory_order_acq_rel))
        glDebugMessageCallback(nullptr, nullptr);
#endif
}

bool debug_output_installed() {
    return InstalledState().load(std::memory_order_acquire);
}

DebugCounters debug_counters() {
    const auto stats = Client::ScenarioHarness::CurrentGLDebugRuntimeStats();
    return {.total = stats.messages,
            .errors = stats.errors,
            .warnings = stats.warnings,
            .notifications = stats.notifications};
}

} // namespace Luminumbra::Rendering::Rhi
