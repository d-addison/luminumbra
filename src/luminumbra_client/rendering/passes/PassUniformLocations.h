#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Rendering {

// Fixed-size uniform location storage for one pass shader. A draw loop reads the
// locations once per pass call and issues glUniform* by location, so the loop does
// no string hashing or map lookups. Locations are resolved only when the program
// identity changes: another Shader object, another GL program name, or a new
// Shader::ProgramGeneration() after a successful reload. A failed reload keeps the
// generation and the previous program, so the cached locations stay valid.
// Storage is exactly Count entries; nothing allocates.
template<std::size_t Count>
class PassUniformLocations {
public:
    using Locations = std::array<std::int32_t, Count>;

    // `resolve(index)` returns the location of uniform `index` in `program`.
    // It runs Count times per identity change, never on a cache hit.
    template<typename Resolve>
    const Locations& Get(const void* owner,
                         std::uint32_t program,
                         std::uint64_t generation,
                         const Resolve& resolve) {
        if (!m_ready || m_owner != owner || m_program != program || m_generation != generation) {
            Locations next{};
            for (std::size_t index = 0; index < Count; ++index) {
                next[index] = resolve(index);
            }
            m_locations = next;
            m_owner = owner;
            m_program = program;
            m_generation = generation;
            m_ready = true;
        }
        return m_locations;
    }

    // Call when the owning Shader objects are destroyed or replaced.
    void Reset() noexcept {
        m_ready = false;
        m_owner = nullptr;
    }

private:
    Locations m_locations{};
    const void* m_owner = nullptr;
    std::uint32_t m_program = 0;
    std::uint64_t m_generation = 0;
    bool m_ready = false;
};

// Resolves `names` in the program of `shader` through `cache`. `shader` needs Id() and
// ProgramGeneration(); `get_location(program, name)` is the GL query, passed in so tests can
// count it. Runs the query once per name per program identity, never on a cache hit.
template<std::size_t Count, typename ShaderType, typename GetLocation>
const typename PassUniformLocations<Count>::Locations&
ResolvePassUniformLocations(PassUniformLocations<Count>& cache,
                            const ShaderType& shader,
                            const std::array<const char*, Count>& names,
                            const GetLocation& get_location) {
    const std::uint32_t program = shader.Id();
    return cache.Get(&shader, program, shader.ProgramGeneration(), [&](std::size_t index) {
        return static_cast<std::int32_t>(get_location(program, names[index]));
    });
}

} // namespace Luminumbra::Rendering
