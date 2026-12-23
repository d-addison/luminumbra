#include "../WindowHost.h"
#include "core/Profiler.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi {

WindowHost::~WindowHost() {
    shutdown();
}

bool WindowHost::initialize() {
    if (!m_initialized)
        m_initialized = glfwInit() == GLFW_TRUE;
    return m_initialized;
}

GLFWwindow* WindowHost::create(Options options) {
    if (!m_initialized || m_window || options.width <= 0 || options.height <= 0)
        return nullptr;

    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    if (options.hidden || options.preview)
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    if (options.preview) {
        glfwWindowHint(GLFW_DOUBLEBUFFER, GLFW_FALSE);
        glfwWindowHint(GLFW_SRGB_CAPABLE, GLFW_FALSE);
    } else {
#ifdef LUMINUMBRA_DEBUG
        glfwWindowHint(GLFW_OPENGL_DEBUG_CONTEXT, GLFW_TRUE);
#endif
        // A title bar can shrink the client area of a monitor-sized capture.
        if (options.pinned)
            glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
        if (options.unscaled)
            glfwWindowHint(GLFW_SCALE_FRAMEBUFFER, GLFW_FALSE);
        if (options.unfocused) {
            glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
            glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
            glfwWindowHint(GLFW_FLOATING, GLFW_FALSE);
        }
    }
    m_preview = options.preview;
    const char* title = m_preview ? "Luminumbra static inspection" : "Luminumbra";
    m_window = glfwCreateWindow(options.width, options.height, title, nullptr, nullptr);
    make_current();
    if (m_window && glfwGetCurrentContext() != m_window)
        destroy_window();
    return m_window;
}

void WindowHost::make_current() const noexcept {
    if (m_window)
        glfwMakeContextCurrent(m_window);
}

bool WindowHost::load_graphics() {
    m_loaded = m_window && glfwGetCurrentContext() == m_window &&
               gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress));
    return m_loaded;
}

void WindowHost::stop_submissions() noexcept {
    m_loaded = false;
    m_frame = {};
}

void WindowHost::destroy_window() noexcept {
    stop_submissions();
    if (m_window) {
        glfwDestroyWindow(m_window);
        m_window = nullptr;
    }
    m_interval = -1;
}

void WindowHost::shutdown() noexcept {
    destroy_window();
    if (m_initialized)
        glfwTerminate();
    m_initialized = false;
}

void WindowHost::apply_swap_interval(int interval) {
    glfwSwapInterval(interval);
}

void WindowHost::set_swap_interval(int interval) {
    if (!m_window || m_preview || interval == m_interval || glfwGetCurrentContext() != m_window)
        return;
    apply_swap_interval(interval);
    m_interval = interval;
}

void WindowHost::clear() const {
    if (!m_loaded || glfwGetCurrentContext() != m_window)
        return;
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void WindowHost::clear(std::array<float, 4> color) const {
    if (!m_loaded || glfwGetCurrentContext() != m_window)
        return;
    glClearColor(color[0], color[1], color[2], color[3]);
    clear();
}

WindowHost::Framebuffer WindowHost::framebuffer() const {
    Framebuffer result;
    glfwGetFramebufferSize(m_window, &result.width, &result.height);
    result.minimized = glfwGetWindowAttrib(m_window, GLFW_ICONIFIED) == GLFW_TRUE;
    return result;
}

void WindowHost::begin_frame() {
    m_frame = m_loaded && !m_preview && glfwGetCurrentContext() == m_window ? framebuffer()
                                                                            : Framebuffer{};
}

void WindowHost::swap_buffers() {
    glfwSwapBuffers(m_window);
}

bool WindowHost::frame_matches(int width, int height) const {
    return width > 0 && height > 0 && m_frame == Framebuffer{width, height, false} &&
           glfwGetCurrentContext() == m_window && m_frame == framebuffer();
}

bool WindowHost::present() {
    const bool ready = frame_matches(m_frame.width, m_frame.height);
    m_frame = {};
    if (!ready)
        return false;
    LUMIN_PROFILE_WAIT("Client present wait", swap_buffers());
    return true;
}

} // namespace Luminumbra::Rendering::Rhi
