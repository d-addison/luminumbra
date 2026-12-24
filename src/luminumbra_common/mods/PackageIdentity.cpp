#include "PackageIdentity.h"

#include <algorithm>
#include <set>

namespace luminumbra::mods {
namespace {

const PackageIdentity* Find(std::span<const PackageIdentity> packages, std::string_view id) {
    const auto found = std::ranges::find_if(
        packages, [&](const PackageIdentity& package) { return package.id == id; });
    return found == packages.end() ? nullptr : &*found;
}

} // namespace

bool ValidPackageId(std::string_view id) {
    return !id.empty() && id.size() <= PackageIdentity::kMaxIdBytes &&
           std::ranges::all_of(id, [](char value) {
               return (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') ||
                      value == '_' || value == '.' || value == ':' || value == '-';
           });
}

bool ValidPackageIdentities(std::span<const PackageIdentity> packages) {
    std::set<std::string_view> ids;
    return packages.size() <= PackageIdentity::kMaxCount &&
           std::ranges::all_of(packages, [&](const PackageIdentity& package) {
               return ValidPackageId(package.id) && package.digest != 0 &&
                      ids.insert(package.id).second;
           });
}

std::string DescribePackageMismatch(std::span<const PackageIdentity> local,
                                    std::span<const PackageIdentity> peer) {
    for (const auto& package : local) {
        const auto* other = Find(peer, package.id);
        if (other == nullptr) {
            return "This side has package '" + package.id + "', the other side does not.";
        }
        if (other->digest != package.digest) {
            return "Package '" + package.id + "' is different on the two sides.";
        }
    }
    for (const auto& package : peer) {
        if (Find(local, package.id) == nullptr) {
            return "The other side has package '" + package.id + "', this side does not.";
        }
    }
    const auto moved = std::ranges::mismatch(local, peer);
    return moved.in1 == local.end()
               ? std::string()
               : "Package '" + moved.in1->id + "' loads in another order on the other side.";
}

} // namespace luminumbra::mods
