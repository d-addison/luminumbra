#pragma once

#include "GpuFrameArena.h"
#include "Program.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <type_traits>

namespace Luminumbra::Rendering::Rhi {

// A generated array element or matrix vector whose stride exceeds its payload.
template<class T, std::size_t Padding>
struct ShaderPadded {
    T value{};
    std::array<std::byte, Padding> padding{};
};

// The mirror owns all bytes, including shader-only defaults and unused array
// elements. Copies can be edited independently, including during replay.
template<class Host>
class ShaderBlock {
    static_assert(std::is_trivially_copyable_v<Host> && std::is_standard_layout_v<Host>);
    static_assert(std::endian::native == std::endian::little);

public:
    explicit ShaderBlock(const Program& program) {
        const auto& expected = Host::layout();
        const auto& block = resource();
        if (program && block.default_bytes.size() == sizeof(Host) &&
            ValidateReflectedLayout(program.reflected(), expected).ok) {
            std::memcpy(&values, block.default_bytes.data(), sizeof(Host));
            m_program = program.handle();
        }
    }

    Host values{};

    // Raw inspection edits must supply a whole field in its generated wire
    // representation. In particular, never accept a packed mat3 or a C++ bool.
    template<class Field>
    [[nodiscard]] bool write(Field Host::*field, std::span<const std::byte> bytes) {
        if (!field || bytes.size() != sizeof(Field))
            return false;
        std::memmove(&(values.*field), bytes.data(), bytes.size());
        return true;
    }

    static const ShaderResource& resource() {
        const auto& abi = Host::layout().abi;
        if (!abi.has_value())
            throw std::logic_error("Generated shader block requires a v1 layout");
        return abi->resources.at(Host::resource_index);
    }

    ProgramHandle program() const {
        return m_program;
    }

private:
    ProgramHandle m_program;
};

// Scoped to consumers in one active arena frame. Always upload a fresh copy,
// so nested bindings can restore the original range and its original contents.
// End the frame only after the last consumer has finished issuing commands.
class ShaderBlockBinding {
public:
    template<class Host>
    ShaderBlockBinding(GpuFrameArena& arena, const ShaderBlock<Host>& block)
        : ShaderBlockBinding(arena,
                             block.program(),
                             block.resource(),
                             std::as_bytes(std::span(&block.values, 1))) {}
    ~ShaderBlockBinding();
    ShaderBlockBinding(const ShaderBlockBinding&) = delete;
    ShaderBlockBinding& operator=(const ShaderBlockBinding&) = delete;

    explicit operator bool() const {
        return m_target != 0;
    }

private:
    ShaderBlockBinding(GpuFrameArena& arena,
                       ProgramHandle program,
                       const ShaderResource& block,
                       std::span<const std::byte> bytes);

    std::uint32_t m_target = 0;
    std::uint32_t m_slot = 0;
    int m_generic = 0;
    int m_indexed = 0;
    std::int64_t m_start = 0;
    std::int64_t m_size = 0;
};

} // namespace Luminumbra::Rendering::Rhi
