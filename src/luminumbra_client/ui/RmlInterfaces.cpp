#include "RmlInterfaces.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "ui/core/ScreenRegistry.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <cstdio> // For FILE operations
#include <fstream>
#include <limits>
#include <sstream>

// Note: The original file was missing some includes which I've added.

namespace Luminumbra::Client {

// --- RmlSystem Implementation ---
double RmlSystem::GetElapsedTime() {
    return presentation_clock().now(glfwGetTime);
}

// Fixed: The base class virtual function returns a bool.
bool RmlSystem::LogMessage(Rml::Log::Type type, const Rml::String& message) {
    switch (type) {
        case Rml::Log::LT_ALWAYS:
        case Rml::Log::LT_INFO:
            LUMINUMBRA_CORE_INFO("[RmlUi] {}", message);
            break;
        case Rml::Log::LT_DEBUG:
            LUMINUMBRA_CORE_TRACE("[RmlUi] {}", message);
            break;
        case Rml::Log::LT_WARNING:
            LUMINUMBRA_CORE_WARN("[RmlUi] {}", message);
            break;
        case Rml::Log::LT_ERROR:
        case Rml::Log::LT_ASSERT:
            LUMINUMBRA_CORE_ERROR("[RmlUi] {}", message);
            break;
        default:
            break;
    }
    return true; // Return true to indicate the message was handled.
}

// --- RmlFileInterface Implementation ---
RmlFileInterface::RmlFileInterface(const UI::ScreenRegistry& screens)
    : m_screens(screens) {}

Rml::FileHandle RmlFileInterface::Open(const Rml::String& path) {
    const auto full_path = m_screens.ResolveFile(path);
    if (full_path.empty())
        return 0;
    const bool stylesheet = path.ends_with(".rcss");
    std::string bytes;
    std::unique_ptr<std::istream> input;
    if (Filesystem::capture_content_paths().active()) {
        if (!Filesystem::capture_content_paths().read_file(
                full_path,
                bytes,
                static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()),
                Filesystem::MissingContent::Optional))
            return 0;
    } else {
        auto file = std::make_unique<std::ifstream>(full_path, std::ios::binary);
        if (!*file)
            return 0;
        if (!stylesheet)
            input = std::move(file);
        else
            bytes.assign(std::istreambuf_iterator<char>(*file), {});
    }
    if (stylesheet)
        theme.Expand(bytes);
    if (!input)
        input = std::make_unique<std::istringstream>(std::move(bytes), std::ios::binary);
    return reinterpret_cast<Rml::FileHandle>(input.release());
}

void RmlFileInterface::Close(Rml::FileHandle file) {
    delete reinterpret_cast<std::istream*>(file);
}

size_t RmlFileInterface::Read(void* buffer, size_t size, Rml::FileHandle file) {
    if (size > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()))
        return 0;
    auto& input = *reinterpret_cast<std::istream*>(file);
    input.read(static_cast<char*>(buffer), static_cast<std::streamsize>(size));
    return static_cast<std::size_t>(input.gcount());
}

bool RmlFileInterface::Seek(Rml::FileHandle file, long offset, int origin) {
    if (origin != SEEK_SET && origin != SEEK_CUR && origin != SEEK_END)
        return false;
    auto& input = *reinterpret_cast<std::istream*>(file);
    input.clear();
    input.seekg(offset,
                origin == SEEK_SET   ? std::ios::beg
                : origin == SEEK_CUR ? std::ios::cur
                                     : std::ios::end);
    return static_cast<bool>(input);
}

size_t RmlFileInterface::Tell(Rml::FileHandle file) {
    return static_cast<std::size_t>(reinterpret_cast<std::istream*>(file)->tellg());
}

} // namespace Luminumbra::Client
