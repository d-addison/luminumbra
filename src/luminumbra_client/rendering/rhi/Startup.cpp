#include "Startup.h"

#include <utility>

namespace Luminumbra::Rendering::Rhi {

Startup::Startup(Factory factory)
    : m_factory(std::move(factory)) {}

Startup::~Startup() {
    teardown_client();
}

Startup::Result Startup::start(Backend requested) {
    teardown_client();
    m_result = {};
    m_result.requested = requested;
    m_retried = false;
    attempt(requested);
    if (!m_result.effective && requested != Backend::Gl)
        retry_gl();
    return m_result;
}

Startup::Result Startup::failed_recovery(std::string reason) {
    if (m_result.effective) {
        fail(*m_result.effective, std::move(reason));
        retry_gl();
    }
    return m_result;
}

void Startup::retry_gl() {
    if (!m_retried) {
        m_retried = true;
        attempt(Backend::Gl);
    }
}

void Startup::fail(Backend adapter, std::string reason, int exit_code) {
    m_result.failures.push_back({adapter, std::move(reason), exit_code});
    teardown_client();
}

void Startup::attempt(Backend adapter) {
    if (!m_factory.select(adapter))
        return fail(adapter,
                    m_factory.refusal ? m_factory.refusal(adapter) : "Adapter unavailable");
    if (!m_factory.initialize())
        return fail(adapter, "Window system initialization failed");
    m_owners.initialized = true;
    if (!m_factory.create_window())
        return fail(adapter, "Window or context creation failed");
    m_owners.window = true;
    m_result.generation = ++m_next_generation;
    if (!m_factory.load_graphics())
        return fail(adapter, "Graphics loader failed");
    if (const int code = m_factory.inspect_adapter())
        return fail(adapter, "Adapter refused", code);

    if (m_factory.create_imgui) {
        if (!m_factory.create_imgui())
            return fail(adapter, "ImGui context creation failed");
        m_owners.imgui = true;
        if (!m_factory.start_platform())
            return fail(adapter, "ImGui platform initialization failed");
        m_owners.platform = true;
        if (!m_factory.start_imgui_renderer())
            return fail(adapter, "ImGui renderer initialization failed");
        m_owners.imgui_renderer = true;
    }

    if (const int code = m_factory.prepare_session())
        return fail(adapter, "Session setup refused", code);
    m_owners.session = true;
    // Both owners may have allocated resources even when initialization fails.
    if (m_factory.start_ui) {
        m_owners.ui = true;
        if (!m_factory.start_ui())
            return fail(adapter, "UI initialization failed");
    }
    m_owners.renderer = true;
    if (const int code = m_factory.start_renderer())
        return fail(adapter, "Render pipeline startup failed", code);
    m_factory.restore_input();
    if (m_factory.start_loading) {
        m_factory.start_loading();
        m_owners.loading = true;
    }
    m_result.effective = adapter;
}

bool Startup::accepts(Generation generation) const {
    return m_result.effective && generation != 0 && generation == m_result.generation;
}

void Startup::stop_submissions() {
    if (m_owners.window && m_result.generation != 0) {
        m_result.generation = 0;
        m_factory.stop_submissions();
    }
}

void Startup::teardown_client(const Milestone& record_shutdown, const Action& finish_shutdown) {
    if (!m_owners.initialized)
        return;

    stop_submissions();
    m_result.effective.reset();
    const auto owners = std::exchange(m_owners, Owners{});
    const auto mark = [&](const char* name) {
        if (record_shutdown)
            record_shutdown(name);
    };
    if (owners.window)
        m_factory.make_current();
    if (owners.ui)
        m_factory.release_ui();
    mark(owners.ui ? "ui_shutdown" : "ui_not_started");
    if (owners.loading) {
        m_factory.release_loading();
        mark("loading_visualizer_shutdown");
    }
    if (owners.session) {
        m_factory.release_audio();
        mark("audio_shutdown");
    }
    if (owners.renderer) {
        m_factory.retire_views();
        m_factory.release_menu();
        m_factory.release_preview();
        m_factory.discard_samples();
        m_factory.shutdown_renderer();
        mark("renderer_shutdown");
    }
    m_factory.release_tools();
    if (owners.window)
        m_factory.detach_callbacks();
    if (owners.imgui_renderer)
        m_factory.stop_imgui_renderer();
    if (owners.platform)
        m_factory.stop_platform();
    if (owners.imgui)
        m_factory.destroy_imgui();
    mark(owners.imgui ? "imgui_shutdown" : "imgui_not_started");
    if (finish_shutdown)
        finish_shutdown();
    else if (owners.session)
        m_factory.release_session();
    if (owners.window)
        m_factory.destroy_window();
    m_factory.terminate();
}

} // namespace Luminumbra::Rendering::Rhi
