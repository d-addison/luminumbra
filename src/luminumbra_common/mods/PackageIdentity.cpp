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

struct Mismatch {
    enum class Kind : std::uint8_t {
        None,
        OnlyFirst,
        OnlySecond,
        Different,
        Order
    };
    Kind kind = Kind::None;
    std::string id = {};
};

Mismatch FindMismatch(std::span<const PackageIdentity> first,
                      std::span<const PackageIdentity> second) {
    using Kind = Mismatch::Kind;
    for (const auto& package : first) {
        const auto* other = Find(second, package.id);
        if (other == nullptr) {
            return {Kind::OnlyFirst, package.id};
        }
        if (other->digest != package.digest) {
            return {Kind::Different, package.id};
        }
    }
    for (const auto& package : second) {
        if (Find(first, package.id) == nullptr) {
            return {Kind::OnlySecond, package.id};
        }
    }
    const auto moved = std::ranges::mismatch(first, second);
    return moved.in1 == first.end() ? Mismatch{} : Mismatch{Kind::Order, moved.in1->id};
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
    const auto [kind, id] = FindMismatch(local, peer);
    switch (kind) {
        case Mismatch::Kind::None:
            break;
        case Mismatch::Kind::OnlyFirst:
            return "This side has package '" + id + "', the other side does not.";
        case Mismatch::Kind::OnlySecond:
            return "The other side has package '" + id + "', this side does not.";
        case Mismatch::Kind::Different:
            return "Package '" + id + "' is different on the two sides.";
        case Mismatch::Kind::Order:
            return "Package '" + id + "' loads in another order on the other side.";
    }
    return {};
}

std::string DescribeRecordedPackageMismatch(std::span<const PackageIdentity> loaded,
                                            std::span<const PackageIdentity> recorded) {
    const auto [kind, id] = FindMismatch(loaded, recorded);
    switch (kind) {
        case Mismatch::Kind::None:
            break;
        case Mismatch::Kind::OnlyFirst:
            return "Package '" + id + "' is loaded, but the recording was made without it.";
        case Mismatch::Kind::OnlySecond:
            return "The recording needs package '" + id + "', which is not loaded.";
        case Mismatch::Kind::Different:
            return "Package '" + id + "' is not the version that the recording was made with.";
        case Mismatch::Kind::Order:
            return "Package '" + id + "' loads in another order than in the recording.";
    }
    return {};
}

} // namespace luminumbra::mods
