#include "AuthorityContributor.h"

#include "CanonicalStateHash.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <stdexcept>

namespace Luminumbra {
namespace {
constexpr std::string_view kPrefix = "|authorityContributors:v1:";

std::size_t CheckedSize(std::size_t size, std::size_t extra) {
    if (extra > AuthorityContributorRegistry<>::kMaxCanonicalBytes - size) {
        throw std::length_error("authority contributor state exceeds canonical byte limit");
    }
    return size + extra;
}

void AppendSize(std::string& output, std::size_t size) {
    auto value = static_cast<std::uint64_t>(size);
    for (unsigned index = 0; index < 8; ++index) {
        output.push_back(std::bit_cast<char>(static_cast<unsigned char>(value & 0xffu)));
        value >>= 8;
    }
}
} // namespace

std::string IAuthorityStateContributor::ComputeHash() const {
    const auto state = canonical_state();
    CheckedSize(0, state.size());
    return Core::CanonicalStateHash(state);
}

bool authority_detail::ValidContributorId(std::string_view id) {
    return !id.empty() && id.size() <= AuthorityContributorRegistry<>::kMaxIdBytes &&
           std::all_of(id.begin(), id.end(), [](char character) {
               return (character >= 'a' && character <= 'z') ||
                      (character >= '0' && character <= '9') || character == '_' ||
                      character == '.' || character == ':' || character == '-';
           });
}

std::string authority_detail::EncodeAuthorityRecords(std::span<const AuthorityRecordView> records) {
    std::size_t count = 0;
    std::size_t size = kPrefix.size() + 8;
    for (const auto& record : records) {
        if (record.state.empty())
            continue;
        ++count;
        size = CheckedSize(size, 16 + record.id.size());
        size = CheckedSize(size, record.state.size());
    }
    if (count == 0)
        return {};
    std::string output;
    output.reserve(size);
    output.append(kPrefix);
    AppendSize(output, count);
    for (const auto& record : records) {
        if (record.state.empty())
            continue;
        AppendSize(output, record.id.size());
        output.append(record.id);
        AppendSize(output, record.state.size());
        output.append(record.state);
    }
    return output;
}
} // namespace Luminumbra
