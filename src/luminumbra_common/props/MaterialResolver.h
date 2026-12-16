#pragma once

#include <algorithm>
#include <string_view>

namespace Luminumbra::Props {

constexpr bool ValidId(std::string_view id) {
    const auto letter = [](char c) {
        return 'a' <= c && c <= 'z';
    };
    return !id.empty() && id.size() <= 64 && letter(id.front()) &&
           std::all_of(id.begin(), id.end(), [letter](char c) {
               return letter(c) || c == '_' || ('0' <= c && c <= '9');
           });
}

// One pinned registry generation owns these immutable projections. Server
// consumers only need the burn row. Missing and malformed joins fail closed.
template<class Row>
class MaterialResolver {
public:
    virtual ~MaterialResolver() = default;
    [[nodiscard]] const Row* Resolve(std::string_view material_id) const {
        return ValidId(material_id) ? Lookup(material_id) : nullptr;
    }

private:
    virtual const Row* Lookup(std::string_view material_id) const = 0;
};

} // namespace Luminumbra::Props
