#pragma once

#include "RhiBackend.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Rendering::Rhi {

// Single-threaded owner of one graphics attempt. The factory borrows application
// owners which must outlive the coordinator. Only a complete attempt can submit.
class Startup {
public:
    using Action = std::function<void()>;
    using Milestone = std::function<void(const std::string&)>;
    using Generation = std::uint64_t;

    struct Failure {
        Backend adapter;
        std::string reason;
        int exit_code;
    };

    struct Result {
        Backend requested = Backend::Gl;
        std::optional<Backend> effective;
        Generation generation = 0;
        std::vector<Failure> failures;
    };

    // Selection binds all subsequent operations to that adapter. The three
    // int callbacks preserve application refusal codes (zero means success).
    // Empty create_imgui, start_ui and start_loading disable those subsystems.
    // UI and renderer owners also release partial allocations after a failed start.
    // prepare_session checks admission before acquiring any session resources.
    struct Factory {
        std::function<bool(Backend)> select;
        // Optional. Says why select refused.
        std::function<std::string(Backend)> refusal;
        std::function<bool()> initialize;
        std::function<bool()> create_window;
        std::function<bool()> load_graphics;
        std::function<int()> inspect_adapter;
        std::function<bool()> create_imgui;
        std::function<bool()> start_platform;
        std::function<bool()> start_imgui_renderer;
        std::function<int()> prepare_session;
        std::function<bool()> start_ui;
        std::function<int()> start_renderer;
        Action restore_input;
        Action start_loading;

        Action stop_submissions;
        Action make_current;
        Action release_ui;
        Action release_loading;
        Action release_audio;
        Action retire_views;
        Action release_menu;
        Action release_preview;
        Action discard_samples;
        Action shutdown_renderer;
        Action release_tools;
        Action detach_callbacks;
        Action stop_imgui_renderer;
        Action stop_platform;
        Action destroy_imgui;
        Action release_session;
        Action destroy_window;
        Action terminate;
    };

    explicit Startup(Factory factory);
    ~Startup();
    Startup(const Startup&) = delete;
    Startup& operator=(const Startup&) = delete;

    [[nodiscard]] Result start(Backend requested);
    // The old device can no longer submit. Its host still owns the context
    // for destruction. Discard outstanding work without waiting on fences.
    [[nodiscard]] Result failed_recovery(std::string reason);
    [[nodiscard]] bool accepts(Generation generation) const;
    void stop_submissions();
    void teardown_client(const Milestone& record_shutdown = {}, const Action& finish_shutdown = {});

private:
    struct Owners {
        bool initialized = false;
        bool window = false;
        bool imgui = false;
        bool platform = false;
        bool imgui_renderer = false;
        bool session = false;
        bool ui = false;
        bool renderer = false;
        bool loading = false;
    };

    void attempt(Backend adapter);
    void fail(Backend adapter, std::string reason, int exit_code = -1);
    void retry_gl();

    Factory m_factory;
    Owners m_owners;
    Result m_result;
    Generation m_next_generation = 0;
    bool m_retried = false;
};

} // namespace Luminumbra::Rendering::Rhi
