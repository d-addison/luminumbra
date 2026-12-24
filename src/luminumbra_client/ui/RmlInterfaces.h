#pragma once

#include "Theme.h"
#include "core/Log.h" // Your spdlog wrapper
#include <RmlUi/Core.h>
#include <string>

namespace Luminumbra::Client {

namespace UI {
class ScreenRegistry;
}

// --- RmlUi System Interface ---
// Handles time and logging for RmlUi.
class RmlSystem : public Rml::SystemInterface {
public:
    double GetElapsedTime() override;
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override;
};

// --- RmlUi File Interface ---
// Handles loading files (like .rml, .rcss, fonts) from disk.
class RmlFileInterface : public Rml::FileInterface {
public:
    explicit RmlFileInterface(const UI::ScreenRegistry& screens);
    UI::Theme theme;
    Rml::FileHandle Open(const Rml::String& path) override;
    void Close(Rml::FileHandle file) override;
    size_t Read(void* buffer, size_t size, Rml::FileHandle file) override;
    bool Seek(Rml::FileHandle file, long offset, int origin) override;
    size_t Tell(Rml::FileHandle file) override;

private:
    const UI::ScreenRegistry& m_screens;
};

} // namespace Luminumbra::Client
