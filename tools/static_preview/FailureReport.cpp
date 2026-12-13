#include "FailureReport.h"
#include <system_error>

namespace Luminumbra::Viewport {
namespace fs = std::filesystem;

// The refusal handler may only report on a directory it can inspect without throwing: an
// output directory that became inaccessible must not replace the refusal with std::terminate.
bool CanWriteFailureReport(const fs::path& output) {
    std::error_code error;
    if (!fs::is_directory(fs::status(output, error)) || error)
        return false;
    const auto report = fs::status(output / "failure.json", error);
    if (error && report.type() != fs::file_type::not_found)
        return false;
    return !fs::exists(report);
}
} // namespace Luminumbra::Viewport
