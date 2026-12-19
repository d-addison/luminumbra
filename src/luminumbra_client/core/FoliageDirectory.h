#pragma once

#include <filesystem>
#include <functional>
#include <utility>

namespace Luminumbra::Client {

// Engine code reads foliage profiles through this hook. The application installs a resolver
// that selects its verified content pack. Without one, the bundled palette is used.
using FoliageDirectoryResolver = std::function<std::filesystem::path(const std::filesystem::path&)>;

inline FoliageDirectoryResolver& FoliageDirectoryResolverSlot() {
    static FoliageDirectoryResolver resolver;
    return resolver;
}

// Call once at startup, before any preview or scenario loads foliage.
inline void SetFoliageDirectoryResolver(FoliageDirectoryResolver resolver) {
    FoliageDirectoryResolverSlot() = std::move(resolver);
}

inline std::filesystem::path ResolveFoliageDirectory(const std::filesystem::path& root) {
    const auto& resolver = FoliageDirectoryResolverSlot();
    return resolver ? resolver(root) : root / "data/common/foliage";
}

} // namespace Luminumbra::Client
