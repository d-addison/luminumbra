#include "rendering/PixelIo.h"

#include "core/Log.h"

#include "luminumbra_common/core/CaptureContentPaths.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <streambuf>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Luminumbra::Rendering {
namespace {

// Interactive outputs are created exclusively, including their leaf files.
// A collision, link or replaced parent can never truncate somebody else's file.
class FreshCaptureBuffer final : public std::streambuf {
public:
    explicit FreshCaptureBuffer(const std::filesystem::path& path) {
#if defined(_WIN32)
        int descriptor = -1;
        if (_wsopen_s(&descriptor,
                      path.c_str(),
                      _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                      _SH_DENYRW,
                      _S_IREAD | _S_IWRITE) == 0) {
            m_file = _fdopen(descriptor, "wb");
            if (!m_file)
                _close(descriptor);
        }
#else
        const int descriptor =
            ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (descriptor >= 0) {
            m_file = ::fdopen(descriptor, "wb");
            if (!m_file)
                ::close(descriptor);
        }
#endif
    }
    ~FreshCaptureBuffer() override {
        close();
    }
    bool is_open() const {
        return m_file != nullptr;
    }
    bool close() {
        auto* file = std::exchange(m_file, nullptr);
        return file && std::fclose(file) == 0;
    }

protected:
    std::streamsize xsputn(const char* data, std::streamsize count) override {
        if (!m_file || count < 0)
            return 0;
        return static_cast<std::streamsize>(
            std::fwrite(data, 1, static_cast<std::size_t>(count), m_file));
    }
    int_type overflow(int_type value) override {
        if (traits_type::eq_int_type(value, traits_type::eof()))
            return traits_type::not_eof(value);
        return m_file && std::fputc(traits_type::to_char_type(value), m_file) != EOF
                   ? value
                   : traits_type::eof();
    }
    int sync() override {
        return m_file ? std::fflush(m_file) : -1;
    }

private:
    std::FILE* m_file = nullptr;
};

class FreshCaptureFile final : public std::ostream {
public:
    explicit FreshCaptureFile(const std::filesystem::path& path)
        : std::ostream(nullptr)
        , m_buffer(path) {
        rdbuf(&m_buffer);
        if (!m_buffer.is_open())
            setstate(std::ios::failbit);
    }
    void close() {
        if (!m_buffer.close())
            setstate(std::ios::failbit);
    }

private:
    FreshCaptureBuffer m_buffer;
};

// N for "screenshot-N.ppm", zero for any other name.
int ScreenshotNumber(std::string_view name) {
    constexpr std::string_view prefix = "screenshot-";
    constexpr std::string_view suffix = ".ppm";
    if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) ||
        !name.ends_with(suffix))
        return 0;
    name.remove_prefix(prefix.size());
    name.remove_suffix(suffix.size());
    int number = 0;
    const auto parsed = std::from_chars(name.data(), name.data() + name.size(), number);
    return parsed.ec == std::errc{} && parsed.ptr == name.data() + name.size() && number > 0
               ? number
               : 0;
}

} // namespace

bool WritePixelBufferPpm(const std::filesystem::path& path,
                         int width,
                         int height,
                         const std::vector<unsigned char>& pixels) {
    std::size_t bytes = 0;
    if (!CapturePixelBytes(width, height, 3, bytes) || pixels.size() != bytes) {
        return false;
    }

    std::error_code ec;
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        LUMINUMBRA_CORE_ERROR("Failed to create screenshot directory '{}': {}",
                              path.parent_path().string(),
                              ec.message());
        return false;
    }

    std::ofstream output(path, std::ios::binary);
    if (!output) {
        LUMINUMBRA_CORE_ERROR("Failed to write screenshot artifact: {}", path.string());
        return false;
    }

    const bool written = WritePixelBufferPpmStream(output, width, height, pixels);
    const bool closed = CloseCaptureFile(output);
    if (!written || !closed) {
        LUMINUMBRA_CORE_ERROR("Failed to finish screenshot artifact: {}", path.string());
        return false;
    }
    return true;
}

bool WriteCaptureText(const std::filesystem::path& path, std::string_view text) {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()))
        return false;
    std::error_code ec;
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path(), ec);
    if (ec)
        return false;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        return false;
    const bool written = WriteCaptureStream(output, text);
    const bool closed = CloseCaptureFile(output);
    return written && closed;
}

bool WritePixelBufferPpmStream(std::ostream& output,
                               int width,
                               int height,
                               const std::vector<unsigned char>& pixels) {
    std::size_t bytes = 0;
    if (!CapturePixelBytes(width, height, 3, bytes) || pixels.size() != bytes)
        return false;
    output << "P6\n" << width << ' ' << height << "\n255\n";
    const std::size_t row_stride = static_cast<std::size_t>(width) * 3u;
    for (int row = height - 1; row >= 0; --row) {
        const std::size_t offset = static_cast<std::size_t>(row) * row_stride;
        output.write(reinterpret_cast<const char*>(pixels.data() + offset),
                     static_cast<std::streamsize>(row_stride));
    }
    return FlushCaptureStream(output);
}

// Bottom-up RGB input maps directly to bottom-up TGA rows. Nearest-neighbour
// downscaling bounds the thumbnail to max_dimension on each side.
int SavePlayerScreenshot(const std::filesystem::path& root,
                         int width,
                         int height,
                         const std::vector<unsigned char>& pixels) {
    std::size_t bytes = 0;
    if (!CapturePixelBytes(width, height, 3, bytes) || pixels.size() != bytes)
        return 0;
    const auto folder = root / "screenshots";
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error)
        return 0;
    // One scan per key press, bounded to 65536 entries. Refuse rather than guess
    // a number behind entries that were not seen.
    constexpr std::size_t kMaxEntries = 65536;
    std::size_t entries = 0;
    int highest = 0;
    std::filesystem::directory_iterator entry(folder, error), end;
    for (; !error && entry != end; entry.increment(error)) {
        if (++entries > kMaxEntries)
            return 0;
        highest = std::max(
            highest, ScreenshotNumber(Filesystem::GenericUtf8PathString(entry->path().filename())));
    }
    if (error || highest == std::numeric_limits<int>::max())
        return 0;
    const int number = highest + 1;
    FreshCaptureFile output(folder / ("screenshot-" + std::to_string(number) + ".ppm"));
    if (!output)
        return 0;
    const bool written = WritePixelBufferPpmStream(output, width, height, pixels);
    const bool closed = CloseCaptureFile(output);
    return written && closed ? number : 0;
}

} // namespace Luminumbra::Rendering
