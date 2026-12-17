#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Rendering {

// Cache a typed set of parameters by an identity that includes generation.
// Build the replacement first so a failed resolution preserves the live set.
template<class Identity, class Parameters>
class PassParameterCache {
public:
    template<class Resolve>
    const Parameters& Get(Identity key, const Resolve& resolve) {
        if (!m_ready || m_key != key) {
            m_parameters = resolve();
            m_key = key;
            m_ready = true;
        }
        return m_parameters;
    }

    void Reset() noexcept {
        m_ready = false;
        m_key = {};
    }

private:
    Parameters m_parameters{};
    Identity m_key{};
    bool m_ready = false;
};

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
        return m_cache.Get({owner, program, generation}, [&] {
            Locations next{};
            for (std::size_t index = 0; index < Count; ++index)
                next[index] = resolve(index);
            return next;
        });
    }

    void Reset() noexcept {
        m_cache.Reset();
    }

private:
    struct Identity {
        const void* owner;
        std::uint32_t program;
        std::uint64_t generation;
        bool operator==(const Identity&) const = default;
    };
    PassParameterCache<Identity, Locations> m_cache;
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
