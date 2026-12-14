#include "ProgramBinaryCache.h"
#include "../../passes/PassGlHelpers.h"
#include "core/Log.h"

#include <algorithm>
#include <exception>
#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi::Gl {
namespace {
// Counts are signed GL outputs; log grammar represents invalid negative counts as zero.
void NoteUnavailable(BinaryCache::UnavailableReason reason, int count, bool count_read) noexcept {
    try {
        const int last_count = count_read ? count : BinaryCache::SessionAvailability().format_count;
        if (BinaryCache::NoteSessionUnavailable(reason, last_count)) {
            LUMINUMBRA_CORE_WARN("[shader-cache] unavailable reason={} formats={}",
                                 BinaryCache::ReasonToken(reason),
                                 std::max(count, 0));
        }
    } catch (const std::exception&) {
        // Diagnostics must preserve the optional cache's compile fallback.
    }
}

} // namespace
std::optional<BinaryCacheContext>
PrepareBinaryCache(BinaryCache::StageDomain domain,
                   std::string_view vertex_source,
                   std::string_view fragment_source,
                   std::span<const std::string> feedback_varyings) noexcept {
    GLint count = 0;
    bool count_read = false;
    try {
        const bool entry_points = glad_glGetString && glad_glGetIntegerv &&
                                  glad_glGetProgramBinary && glad_glProgramBinary &&
                                  glad_glProgramParameteri;
        bool enabled = false;
        bool strings = false;
        const GLubyte* vendor = nullptr;
        const GLubyte* renderer = nullptr;
        const GLubyte* version = nullptr;
        std::optional<std::filesystem::path> directory;
        // Evaluate only the inputs reached by the original early-return sequence.
        do {
            if (!entry_points) {
                break;
            }
            enabled = BinaryCache::CacheEnabledFromEnvironment();
            if (!enabled) {
                break;
            }
            vendor = glGetString(GL_VENDOR);
            renderer = glGetString(GL_RENDERER);
            version = glGetString(GL_VERSION);
            strings = vendor && renderer && version;
            if (!strings) {
                break;
            }
            glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &count);
            count_read = true;
            // Bound the driver-supplied list to 64 before allocating or querying it.
            if (count <= 0 || count > 64) {
                break;
            }
            directory = BinaryCache::ResolveCacheDirectory(BinaryCache::ReadEnvironmentPaths());
        } while (false);
        const auto reason = BinaryCache::ClassifyUnavailable(
            entry_points, enabled, strings, count, directory.has_value());
        if (reason || !directory) {
            NoteUnavailable(reason.value_or(BinaryCache::UnavailableReason::NoCacheDirectory),
                            count,
                            count_read);
            return std::nullopt;
        }
        std::vector<GLint> formats(static_cast<std::size_t>(count));
        glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, formats.data());
        BinaryCache::DriverIdentity driver{.vendor = reinterpret_cast<const char*>(vendor),
                                           .renderer = reinterpret_cast<const char*>(renderer),
                                           .version = reinterpret_cast<const char*>(version),
                                           .binary_formats = {}};
        for (const auto format : formats) {
            driver.binary_formats.push_back(static_cast<std::uint32_t>(format));
        }
        const auto key = BinaryCache::DeriveKey(
            domain, vertex_source, fragment_source, feedback_varyings, driver);
        BinaryCache::NoteSessionAvailable(count);
        return BinaryCacheContext{.driver = std::move(driver), .directory = *directory, .key = key};
    } catch (const std::exception&) {
        NoteUnavailable(BinaryCache::UnavailableReason::Exception, count, count_read);
        return std::nullopt;
    }
}

AttributedGl::Program LoadProgramBinary(const BinaryCacheContext& cache) noexcept {
    AttributedGl::Program program{};
    try {
        std::vector<std::uint8_t> bytes;
        const auto path = BinaryCache::EntryPath(cache.directory, cache.key);
        const auto status = BinaryCache::ReadEntryFile(path, bytes);
        if (status == BinaryCache::ReadStatus::Missing) {
            BinaryCache::RecordMiss();
            return {};
        }
        BinaryCache::DecodedEntry entry{};
        if (status == BinaryCache::ReadStatus::Ok &&
            BinaryCache::DecodeEntry(bytes, cache.key, cache.driver.binary_formats, entry) ==
                BinaryCache::DecodeStatus::Ok) {
            program = AttributedGl::CreateProgram(glCreateProgram);
            if (program != 0) {
                PassGl::label_gl_object(GL_PROGRAM, program, "shader.cached");
                glProgramBinary(program,
                                entry.binary_format,
                                entry.payload.data(),
                                static_cast<GLsizei>(entry.payload.size()));
                GLint linked = GL_FALSE;
                glGetProgramiv(program, GL_LINK_STATUS, &linked);
                if (linked == GL_TRUE) {
                    LUMINUMBRA_CORE_TRACE("[shader-cache] hit {}",
                                          BinaryCache::KeyToHex(cache.key));
                    BinaryCache::RecordHit();
                    return program;
                }
                AttributedGl::DeleteProgram(glDeleteProgram, program);
                program = {};
            }
        }
        BinaryCache::RecordReject();
        if (status == BinaryCache::ReadStatus::Ok) {
            // Only remove content that was read but is unusable; a transient read
            // failure must not discard a valid entry another process just wrote.
            BinaryCache::RemoveEntryFile(path);
        }
    } catch (const std::exception&) {
        if (program != 0) {
            AttributedGl::DeleteProgram(glDeleteProgram, program);
        }
        BinaryCache::RecordReject();
    }
    return {};
}

void StoreProgramBinary(const BinaryCacheContext& cache, AttributedGl::Program program) noexcept {
    bool stored = false;
    try {
        GLint length = 0;
        glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
        if (length <= 0) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::ZeroLength);
            return;
        }
        if (static_cast<std::uint64_t>(length) > BinaryCache::kMaxEntryPayloadBytes) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::TooLarge);
            return;
        }
        // Driver output is bounded by the 32 MiB entry limit before allocating.
        std::vector<std::uint8_t> payload(static_cast<std::size_t>(length));
        GLsizei written = 0;
        GLenum format = 0;
        glGetProgramBinary(program, length, &written, &format, payload.data());
        if (written <= 0 || written > length) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::ShortWrite);
            return;
        }
        if (std::find(cache.driver.binary_formats.begin(),
                      cache.driver.binary_formats.end(),
                      format) == cache.driver.binary_formats.end()) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::UnlistedFormat);
            return;
        }
        payload.resize(static_cast<std::size_t>(written));
        const auto bytes = BinaryCache::EncodeEntry(cache.key, format, payload);
        if (BinaryCache::WriteEntryAtomically(cache.directory, cache.key, bytes)) {
            stored = true;
            BinaryCache::RecordStore();
            // Every later store and hot reload counts toward the budget, not only the first.
            static BinaryCache::BudgetEnforcer budget(BinaryCache::kDefaultMaxCacheBytes);
            budget.NoteStore(cache.directory, bytes.size());
        } else {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::WriteFailed);
        }
    } catch (const std::exception&) {
        // A maintenance exception after a successful store is not a skipped store.
        if (!stored) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::Exception);
        }
    }
}

} // namespace Luminumbra::Rendering::Rhi::Gl
