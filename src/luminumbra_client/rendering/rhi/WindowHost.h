#pragma once

#include <array>
#include <memory>

struct GLFWwindow;

namespace Luminumbra::Rendering::Rhi {
class ClientBackend;

// Owns GLFW and one context on the calling thread. Input and window mode
// callbacks stay with the application and borrow the returned window.
class WindowHost {
public:
    struct Options {
        int width;
        int height;
        bool hidden = false;
        bool pinned = false;
        bool unfocused = false;
        bool unscaled = false;
        bool preview = false;
        bool opengl = true; // Otherwise attach() gives the window its images.
    };

    WindowHost();
    virtual ~WindowHost();
    WindowHost(const WindowHost&) = delete;
    WindowHost& operator=(const WindowHost&) = delete;

    [[nodiscard]] bool initialize();
    [[nodiscard]] GLFWwindow* create(Options options);
    void make_current() const noexcept;
    [[nodiscard]] bool load_graphics();
    // Takes the place of load_graphics() for a window without OpenGL.
    bool attach(std::unique_ptr<ClientBackend> backend);
    void stop_submissions() noexcept;
    void destroy_window() noexcept;
    void shutdown() noexcept;
    bool initialized() const {
        return m_initialized;
    }

    void set_swap_interval(int interval);
    void clear() const;
    void clear(std::array<float, 4> color) const;

    // Start once per output frame, including each synchronous sweep cell.
    // A failed present consumes the frame too. Restore requires a fresh render.
    void begin_frame();
    [[nodiscard]] bool frame_matches(int width, int height) const;
    [[nodiscard]] bool present();

protected:
    // Window systems differ in whether iconification changes the pixel extent.
    struct Framebuffer {
        int width = 0;
        int height = 0;
        bool minimized = false;
        bool operator==(const Framebuffer&) const = default;
    };
    virtual Framebuffer framebuffer() const;
    virtual void apply_swap_interval(int interval);
    virtual void swap_buffers();

private:
    bool usable() const;

    GLFWwindow* m_window = nullptr;
    std::unique_ptr<ClientBackend> m_backend;
    bool m_opengl = true;
    bool m_initialized = false;
    bool m_preview = false;
    bool m_loaded = false;
    int m_interval = -1;
    // OpenGL remembers the last color that was cleared to.
    mutable std::array<float, 4> m_color{0, 0, 0, 0};
    Framebuffer m_frame{};
};

} // namespace Luminumbra::Rendering::Rhi
