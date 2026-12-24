#include "rendering/CaptureHooks.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "renderdoc/renderdoc_app.h"

namespace Luminumbra::Rendering {

namespace {

std::string sanitize_scenario_name(std::string name) {
    if (name.empty()) {
        return "unnamed";
    }
    std::replace_if(
        name.begin(),
        name.end(),
        [](char value) {
            return !(value >= 'a' && value <= 'z') && !(value >= 'A' && value <= 'Z') &&
                   !(value >= '0' && value <= '9') && value != '_' && value != '-';
        },
        '_');
    return name;
}

// Doubles belong to the thread issuing the capture bracket.
struct CaptureOverrides {
    RENDERDOC_API_1_6_0* renderdoc = nullptr;
    PixCaptureApi* pix = nullptr;
    NsightCaptureApi* nsight = nullptr;
};

CaptureOverrides& overrides() {
    static thread_local CaptureOverrides apis;
    return apis;
}

// Load the RenderDoc in-app API from the ALREADY-injected module only. We never
// LoadLibrary/dlopen-load renderdoc uninvited (RTLD_NOLOAD requires it to be
// present); if the process is not running under RenderDoc this returns nullptr
// and callers fall back to the marker path.
RENDERDOC_API_1_6_0* load_real_renderdoc_api() {
#if defined(_WIN32)
    HMODULE module = GetModuleHandleA("renderdoc.dll");
    if (module == nullptr) {
        return nullptr;
    }
    FARPROC raw = GetProcAddress(module, "RENDERDOC_GetAPI");
#elif defined(__APPLE__)
    void* module = dlopen("librenderdoc.dylib", RTLD_NOW | RTLD_NOLOAD);
    if (module == nullptr) {
        return nullptr;
    }
    void* raw = dlsym(module, "RENDERDOC_GetAPI");
#else
    void* module = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
    if (module == nullptr) {
        return nullptr;
    }
    void* raw = dlsym(module, "RENDERDOC_GetAPI");
#endif
    if (raw == nullptr) {
        return nullptr;
    }
    // memcpy the raw address into the typed pointer to avoid a function/object
    // pointer cast diagnostic (-Wcast-function-type / -Wpedantic) under -Werror.
    pRENDERDOC_GetAPI get_api = nullptr;
    std::memcpy(&get_api, &raw, sizeof(get_api));

    RENDERDOC_API_1_6_0* api = nullptr;
    if (get_api(eRENDERDOC_API_Version_1_6_0, reinterpret_cast<void**>(&api)) != 1) {
        return nullptr;
    }
    return api;
}

RENDERDOC_API_1_6_0* get_renderdoc_api() {
    if (overrides().renderdoc != nullptr) {
        return overrides().renderdoc;
    }
    // Load the real module once; a null result (no RenderDoc) is cached too.
    static RENDERDOC_API_1_6_0* const real_api = load_real_renderdoc_api();
    return real_api;
}

constexpr unsigned long kPixCaptureGpu = 1UL << 1;

#if defined(_WIN32)
// PIXBeginCapture2 and PIXEndCapture are header wrappers. Only resolve their
// GPU exports, never the timing capturer, and never load a DLL on demand.
using PixBeginGpu = HRESULT(WINAPI*)(const PixCaptureParameters*);
using PixEndGpu = HRESULT(WINAPI*)();

template<class Function>
Function pix_export(const char* name) {
    const auto module = GetModuleHandleA("WinPixGpuCapturer.dll");
    return module ? std::bit_cast<Function>(GetProcAddress(module, name)) : nullptr;
}
#endif

PixCaptureApi get_pix_api() {
    if (overrides().pix)
        return *overrides().pix;
#if defined(_WIN32)
    if (pix_export<PixBeginGpu>("BeginProgrammaticGpuCapture") &&
        pix_export<PixEndGpu>("EndProgrammaticGpuCapture")) {
        return {[](unsigned long flags, const PixCaptureParameters* params) -> long {
                    const auto begin = pix_export<PixBeginGpu>("BeginProgrammaticGpuCapture");
                    return begin && flags == kPixCaptureGpu ? begin(params) : E_FAIL;
                },
                [](int) -> long {
                    const auto end = pix_export<PixEndGpu>("EndProgrammaticGpuCapture");
                    return end ? end() : E_FAIL;
                }};
    }
#endif
    return {};
}

// Injection is evidence of a tool, never evidence of a GL capture.
std::string pix_unsupported() {
    bool injected = overrides().pix != nullptr;
#if defined(_WIN32)
    injected = injected || GetModuleHandleA("WinPixGpuCapturer.dll") != nullptr;
#endif
    return std::string(injected ? "PIX detected. " : "") +
           "PIX GPU capture is unsupported on OpenGL (D3D12 only). "
           "Use RenderDoc or Nsight Graphics. Emitted capture-ready marker.";
}

std::string marker_diagnostic(const CaptureRequest& request, const std::string& tool) {
    if (request.preferred_backend == CaptureBackend::PIX) {
        if (request.graphics_api == Rhi::GraphicsApi::OpenGL)
            return pix_unsupported();
        if (request.graphics_api == Rhi::GraphicsApi::Vulkan)
            return "PIX GPU capture is unsupported on Vulkan (D3D12 only). "
                   "Use RenderDoc or Nsight Graphics. Emitted capture-ready marker.";
    }
    if (request.preferred_backend == CaptureBackend::RGP) {
        return request.graphics_api == Rhi::GraphicsApi::OpenGL
                   ? "RGP is unsupported on OpenGL. Emitted capture-ready marker."
                   : "Trigger RGP externally in Radeon Developer Panel. Emitted capture-ready "
                     "marker.";
    }
    if (request.preferred_backend == CaptureBackend::MarkerOnly)
        return "Emitted capture-ready marker.";
    return tool + " SDK trigger is not linked; emitted capture-ready marker";
}

std::string ready_marker(const std::string& scenario, const std::string& tool) {
    return "luminumbra.capture.ready:" + scenario + ":" + tool;
}

// Nsight Graphics injection detection (detection ONLY -- never LoadLibrary'd):
// the frame-debugger interception layer and the NGFX Injection SDK loader.
bool nsight_injection_detected() {
#if defined(_WIN32)
    constexpr auto kNsightModules = std::to_array<const char*>({
        "Nvda.Graphics.Interception.dll",
        "NGFX_Injection.dll",
    });
    for (const char* name : kNsightModules) {
        if (GetModuleHandleA(name) != nullptr) {
            return true;
        }
    }
#endif
    return false;
}

void begin_pix_capture(FrameCaptureSession& session,
                       const std::string& capture_dir,
                       const std::string& scenario) {
    if (session.graphics_api != Rhi::GraphicsApi::D3D12)
        return;
    const auto api = get_pix_api();
    if (!api.BeginCapture || !api.EndCapture)
        return;
    const auto path = std::filesystem::path(capture_dir) / (scenario + ".wpix");
    auto target = path.string();
    const auto filename = path.wstring();
    const PixCaptureParameters params{.gpu_capture_file_name = filename.c_str()};
    if (api.BeginCapture(kPixCaptureGpu, &params) != 0) {
        session.diagnostic = "PIX BeginCapture failed. Emitted capture-ready marker.";
        return;
    }
    session.requested_capture_file = std::move(target);
    session.active = true;
    session.sdk_backend = CaptureBackend::PIX;
    session.pix_end = api.EndCapture;
    session.diagnostic = "PIX D3D12 GPU capture started";
}

void end_pix_capture(FrameCaptureSession& session, FrameCaptureResult& result) {
    const auto end = std::exchange(session.pix_end, nullptr);
    if (session.graphics_api != Rhi::GraphicsApi::D3D12 || !end ||
        end != get_pix_api().EndCapture) {
        result.diagnostic = "No matching D3D12 PIX GPU capture";
        return;
    }
    if (end(0) != 0) {
        result.diagnostic = "PIX EndCapture failed";
        return;
    }
    result.capture_started = true;
    result.capture_file = session.requested_capture_file;
    result.diagnostic = "PIX D3D12 GPU capture completed";
}

} // namespace

std::string CaptureBackendName(CaptureBackend backend) {
    switch (backend) {
        case CaptureBackend::RenderDoc:
            return "RenderDoc";
        case CaptureBackend::PIX:
            return "PIX";
        case CaptureBackend::Nsight:
            return "Nsight";
        case CaptureBackend::RGP:
            return "RGP";
        case CaptureBackend::MarkerOnly:
        default:
            return "MarkerOnly";
    }
}

CaptureResult BuildCaptureReadyMarker(const CaptureRequest& request) {
    const std::string scenario = sanitize_scenario_name(request.scenario);
    CaptureResult result;
    result.backend = CaptureBackendName(request.preferred_backend);
    result.marker = ready_marker(scenario, result.backend);
    result.diagnostic = marker_diagnostic(request, result.backend);
    return result;
}

bool IsCaptureSdkAvailable(CaptureBackend backend, Rhi::GraphicsApi graphics_api) {
    switch (backend) {
        case CaptureBackend::RenderDoc: {
            const auto* api = get_renderdoc_api();
            return api && api->StartFrameCapture && api->EndFrameCapture;
        }
        case CaptureBackend::PIX: {
            if (graphics_api != Rhi::GraphicsApi::D3D12)
                return false;
            const auto api = get_pix_api();
            return api.BeginCapture && api.EndCapture;
        }
        case CaptureBackend::Nsight: {
            const auto* api = overrides().nsight;
            return api && api->BeginCapture && api->EndCapture;
        }
        case CaptureBackend::RGP:
        case CaptureBackend::MarkerOnly:
        default:
            return false;
    }
}

CaptureSupport CaptureToolSupport(CaptureBackend backend, Rhi::GraphicsApi graphics_api) {
    if (backend == CaptureBackend::MarkerOnly)
        return CaptureSupport::MarkerOnly;
    if ((backend == CaptureBackend::PIX && graphics_api != Rhi::GraphicsApi::D3D12) ||
        (backend == CaptureBackend::RGP && graphics_api == Rhi::GraphicsApi::OpenGL))
        return CaptureSupport::Unsupported;
    return IsCaptureSdkAvailable(backend, graphics_api) ? CaptureSupport::Programmatic
                                                        : CaptureSupport::External;
}

FrameCaptureSession BeginFrameCapture(const CaptureRequest& request,
                                      const std::string& capture_dir) {
    const std::string scenario = sanitize_scenario_name(request.scenario);
    FrameCaptureSession session;
    session.graphics_api = request.graphics_api;
    session.backend = CaptureBackendName(request.preferred_backend);
    session.marker = ready_marker(scenario, session.backend);

    switch (request.preferred_backend) {
        case CaptureBackend::RenderDoc: {
            RENDERDOC_API_1_6_0* api = get_renderdoc_api();
            if (!api || !api->StartFrameCapture || !api->EndFrameCapture) {
                break;
            }
            if (api->IsFrameCapturing && api->IsFrameCapturing()) {
                session.diagnostic = "RenderDoc unavailable (another capture is running)";
                return session;
            }
            if (api->GetNumCaptures)
                session.previous_captures = api->GetNumCaptures();
            if (api->SetCaptureFilePathTemplate) {
                if (api->GetCaptureFilePathTemplate) {
                    if (const char* previous = api->GetCaptureFilePathTemplate())
                        session.previous_template = previous;
                }
                const std::string path_template =
                    capture_dir.empty() ? scenario : (capture_dir + "/" + scenario);
                api->SetCaptureFilePathTemplate(path_template.c_str());
            }
            api->StartFrameCapture(nullptr, nullptr);
            if (api->IsFrameCapturing && !api->IsFrameCapturing()) {
                if (session.previous_template && api->SetCaptureFilePathTemplate)
                    api->SetCaptureFilePathTemplate(session.previous_template->c_str());
                session.diagnostic = "RenderDoc unavailable (start refused)";
                return session;
            }
            session.active = true;
            session.sdk_backend = CaptureBackend::RenderDoc;
            session.diagnostic = "RenderDoc in-app API frame capture started";
            return session;
        }
        case CaptureBackend::PIX: {
            if (session.graphics_api == Rhi::GraphicsApi::OpenGL) {
                session.diagnostic = pix_unsupported();
                return session;
            }
            begin_pix_capture(session, capture_dir, scenario);
            break;
        }
        case CaptureBackend::Nsight: {
            NsightCaptureApi* api = overrides().nsight;
            if (api == nullptr || api->BeginCapture == nullptr || api->EndCapture == nullptr) {
                if (nsight_injection_detected()) {
                    session.diagnostic =
                        "Nsight injection detected but exports no programmatic trigger "
                        "(needs the NGFX Injection SDK); emitted capture-ready marker";
                    return session;
                }
                break;
            }
            if (api->BeginCapture() != 1u) {
                session.diagnostic =
                    "Nsight BeginCapture reported failure; emitted capture-ready marker";
                return session;
            }
            session.active = true;
            session.sdk_backend = CaptureBackend::Nsight;
            session.diagnostic = "Nsight trigger frame capture started";
            return session;
        }
        case CaptureBackend::RGP:
        case CaptureBackend::MarkerOnly:
        default:
            break;
    }

    if (session.diagnostic.empty())
        session.diagnostic = marker_diagnostic(request, session.backend);
    return session;
}

FrameCaptureResult EndFrameCapture(FrameCaptureSession& session) {
    FrameCaptureResult result;
    result.backend = session.backend;
    result.marker = session.marker;

    if (!session.active) {
        result.capture_started = false;
        result.diagnostic = session.diagnostic;
        return result;
    }
    session.active = false;

    switch (session.sdk_backend) {
        case CaptureBackend::RenderDoc: {
            RENDERDOC_API_1_6_0* api = get_renderdoc_api();
            if (!api || !api->EndFrameCapture)
                break;
            const uint32_t ended_ok = api->EndFrameCapture(nullptr, nullptr);
            if (session.previous_template && api->SetCaptureFilePathTemplate)
                api->SetCaptureFilePathTemplate(session.previous_template->c_str());
            result.capture_started = (ended_ok == 1u);
            if (result.capture_started && api->GetNumCaptures != nullptr &&
                api->GetCapture != nullptr) {
                const uint32_t count = api->GetNumCaptures();
                if (count > session.previous_captures) {
                    uint32_t path_length = 0u;
                    if (api->GetCapture(count - 1u, nullptr, &path_length, nullptr) == 1u &&
                        path_length > 0u && path_length <= 32768u) {
                        std::string path(path_length, '\0');
                        if (api->GetCapture(count - 1u, path.data(), &path_length, nullptr) == 1u) {
                            // RenderDoc reports the length including the trailing null.
                            if (!path.empty() && path.back() == '\0') {
                                path.pop_back();
                            }
                            result.capture_file = path;
                        }
                    }
                }
            }
            // A runtime that lists its captures must show a new one; without that
            // listing the end result is the only evidence.
            if (api->GetNumCaptures && api->GetCapture && result.capture_file.empty())
                result.capture_started = false;
            result.diagnostic = result.capture_started
                                    ? "RenderDoc in-app API capture completed"
                                    : "RenderDoc unavailable (end failed or no new capture)";
            return result;
        }
        case CaptureBackend::PIX: {
            if (session.graphics_api == Rhi::GraphicsApi::OpenGL)
                result.diagnostic = pix_unsupported();
            else
                end_pix_capture(session, result);
            return result;
        }
        case CaptureBackend::Nsight: {
            NsightCaptureApi* api = overrides().nsight;
            if (api == nullptr || api->EndCapture == nullptr) {
                break;
            }
            // Nsight owns its capture output location; no path is reported back.
            result.capture_started = (api->EndCapture() == 1u);
            result.diagnostic = result.capture_started ? "Nsight trigger capture completed"
                                                       : "Nsight EndCapture reported failure";
            return result;
        }
        case CaptureBackend::RGP:
        case CaptureBackend::MarkerOnly:
        default:
            break;
    }

    result.capture_started = false;
    result.diagnostic = "capture SDK became unavailable mid-capture";
    return result;
}

namespace detail {
void SetRenderDocApiForTesting(void* renderdoc_api) {
    overrides().renderdoc = static_cast<RENDERDOC_API_1_6_0*>(renderdoc_api);
}
void SetPixApiForTesting(void* pix_api) {
    overrides().pix = static_cast<PixCaptureApi*>(pix_api);
}
void SetNsightApiForTesting(void* nsight_api) {
    overrides().nsight = static_cast<NsightCaptureApi*>(nsight_api);
}
} // namespace detail

} // namespace Luminumbra::Rendering
