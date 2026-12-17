#include "ShaderReflection.h"

#include <algorithm>
#include <map>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering {

namespace {

const ReflectedSampler* find_sampler_impl(const std::vector<ReflectedSampler>& v,
                                          std::string_view name) {
    for (const auto& s : v) {
        if (s.name == name)
            return &s;
    }
    return nullptr;
}
const ReflectedBlock* find_block_impl(const std::vector<ReflectedBlock>& v, std::string_view name) {
    for (const auto& b : v) {
        if (b.name == name)
            return &b;
    }
    return nullptr;
}

} // namespace

const ReflectedSampler* ReflectedLayout::find_sampler(std::string_view name) const {
    return find_sampler_impl(samplers, name);
}
const ReflectedBlock* ReflectedLayout::find_uniform_block(std::string_view name) const {
    return find_block_impl(uniform_blocks, name);
}
const ReflectedBlock* ReflectedLayout::find_storage_block(std::string_view name) const {
    return find_block_impl(storage_blocks, name);
}

std::string SamplerName(SamplerType type) {
    switch (type) {
        case SamplerType::Sampler1D:
            return "sampler1D";
        case SamplerType::Sampler2D:
            return "sampler2D";
        case SamplerType::Sampler3D:
            return "sampler3D";
        case SamplerType::SamplerCube:
            return "samplerCube";
        case SamplerType::Sampler1DShadow:
            return "sampler1DShadow";
        case SamplerType::Sampler2DShadow:
            return "sampler2DShadow";
        case SamplerType::Sampler1DArray:
            return "sampler1DArray";
        case SamplerType::Sampler2DArray:
            return "sampler2DArray";
        case SamplerType::Sampler1DArrayShadow:
            return "sampler1DArrayShadow";
        case SamplerType::Sampler2DArrayShadow:
            return "sampler2DArrayShadow";
        case SamplerType::Sampler2DMultisample:
            return "sampler2DMS";
        case SamplerType::Sampler2DMultisampleArray:
            return "sampler2DMSArray";
        case SamplerType::SamplerCubeShadow:
            return "samplerCubeShadow";
        case SamplerType::SamplerBuffer:
            return "samplerBuffer";
        case SamplerType::Sampler2DRect:
            return "sampler2DRect";
        case SamplerType::Sampler2DRectShadow:
            return "sampler2DRectShadow";
        case SamplerType::SamplerCubeArray:
            return "samplerCubeArray";
        case SamplerType::SamplerCubeArrayShadow:
            return "samplerCubeArrayShadow";
        case SamplerType::ISampler1D:
            return "isampler1D";
        case SamplerType::ISampler2D:
            return "isampler2D";
        case SamplerType::ISampler3D:
            return "isampler3D";
        case SamplerType::ISamplerCube:
            return "isamplerCube";
        case SamplerType::ISampler1DArray:
            return "isampler1DArray";
        case SamplerType::ISampler2DArray:
            return "isampler2DArray";
        case SamplerType::ISampler2DMultisample:
            return "isampler2DMS";
        case SamplerType::ISampler2DMultisampleArray:
            return "isampler2DMSArray";
        case SamplerType::ISamplerBuffer:
            return "isamplerBuffer";
        case SamplerType::ISampler2DRect:
            return "isampler2DRect";
        case SamplerType::ISamplerCubeArray:
            return "isamplerCubeArray";
        case SamplerType::USampler1D:
            return "usampler1D";
        case SamplerType::USampler2D:
            return "usampler2D";
        case SamplerType::USampler3D:
            return "usampler3D";
        case SamplerType::USamplerCube:
            return "usamplerCube";
        case SamplerType::USampler1DArray:
            return "usampler1DArray";
        case SamplerType::USampler2DArray:
            return "usampler2DArray";
        case SamplerType::USampler2DMultisample:
            return "usampler2DMS";
        case SamplerType::USampler2DMultisampleArray:
            return "usampler2DMSArray";
        case SamplerType::USamplerBuffer:
            return "usamplerBuffer";
        case SamplerType::USampler2DRect:
            return "usampler2DRect";
        case SamplerType::USamplerCubeArray:
            return "usamplerCubeArray";
        case SamplerType::Unknown:
            return "unknown";
    }
    return "unknown";
}

namespace {

std::string stages_of(const std::set<std::string>& stages) {
    std::string result;
    for (const auto& stage : stages)
        result += (result.empty() ? "" : "+") + stage;
    return result.empty() ? "unknown stage" : result;
}

std::string label(const ShaderStageIo& io) {
    return io.stage + " " + io.direction + " " + io.name;
}
std::string label(const ShaderResource& resource) {
    return stages_of(resource.stages) + " " + resource.name;
}

bool named(std::string_view text) {
    return text.find_first_not_of(" \t\r\n") != std::string_view::npos;
}

struct Range {
    std::int64_t start;
    std::int64_t end;
};

bool reserve_range(std::vector<Range>& used, std::int64_t start, std::int64_t count) {
    const auto end = start + count;
    if (std::any_of(used.begin(), used.end(), [&](auto other) {
            return start < other.end && other.start < end;
        }))
        return false;
    used.push_back({start, end});
    return true;
}

// GLSL vector width and column count. The schema stores matrices as matCxR.
struct Shape {
    int width = 0;
    int columns = 1;
    int bytes = 4;
};

Shape shape_of(std::string_view type) {
    if (type == "int" || type == "uint" || type == "bool" || type == "float")
        return {1};
    if (type == "double" || type == "int64_t" || type == "uint64_t")
        return {1, 1, 8};
    const int bytes = type.starts_with('d') ? 8 : 4;
    if (bytes == 8)
        type.remove_prefix(1);
    if (type.starts_with("ivec") || type.starts_with("uvec") || type.starts_with("bvec"))
        type.remove_prefix(1);
    const auto extent = [](char c) {
        return c >= '2' && c <= '4';
    };
    if (type.size() == 4 && type.starts_with("vec") && extent(type[3]))
        return {type[3] - '0', 1, bytes};
    if (type.starts_with("mat") && (type.size() == 4 || (type.size() == 6 && type[4] == 'x')) &&
        extent(type[3]) && extent(type.back()))
        return {type.back() - '0', type[3] - '0', bytes};
    return {};
}

int slot_limit(std::string_view kind) {
    if (kind == "sampled_image" || kind == "texture" || kind == "sampler")
        return 16;
    if (kind == "uniform_block")
        return 36;
    if (kind == "storage_block" || kind == "storage_image")
        return 8;
    return 0;
}

class AbiValidation {
public:
    explicit AbiValidation(bool linked_gl)
        : gl(linked_gl) {}

    ValidationResult validate(const ShaderLayoutV1& expected, const ShaderLayoutV1& actual) {
        const auto context = stages_of(expected.stages) + " " + expected.program;
        if (!named(expected.program) || expected.stages.empty())
            error(context, "invalid program or stages");
        for (const auto& stage : expected.stages)
            if (stage != "vert" && stage != "frag" && stage != "geom" && stage != "comp")
                error(context, "unknown stage " + stage);
        if (!gl) {
            check(actual.program == expected.program, context, "program");
            check(actual.variant == expected.variant, context, "variant");
            check(actual.stages == expected.stages, context, "stages");
        }
        check_bindings(expected);
        check_io(expected);
        compare(expected.resources, actual.resources, context);
        compare(expected.io, actual.io, context);
        return {errors.empty(), false, std::move(errors)};
    }

private:
    bool gl;
    std::string errors;

    void error(const std::string& path, const std::string& message) {
        errors += path + " " + message + "\n";
    }
    void check(bool ok, const std::string& path, const char* field) {
        if (!ok)
            error(path, std::string(field) + " mismatch");
    }

    void check_block(const ShaderResource& block) {
        const auto path = label(block);
        if (block.block_size < 0 ||
            block.default_bytes.size() != static_cast<size_t>(block.block_size))
            error(path, "default_bytes must include block padding");
        if (block.members.empty())
            error(path, "missing members");
        std::vector<Range> used;
        for (const auto& member : block.members) {
            const auto field = path + "." + member.name;
            auto shape = shape_of(member.type);
            if (!shape.width || member.offset < 0 || member.count < 0 || member.array_stride < 0) {
                error(field, "invalid type, offset, count or stride");
                continue;
            }
            if (shape.columns > 1) {
                if (member.major == "row")
                    std::swap(shape.width, shape.columns);
                else if (member.major != "column")
                    error(field, "invalid major order");
                if (member.matrix_stride < shape.width * shape.bytes)
                    error(field, "invalid matrix_stride");
            } else if (member.matrix_stride != 0 || member.major != "none") {
                error(field, "unexpected matrix_stride or major order");
            }
            const std::int64_t width =
                shape.width * shape.bytes +
                static_cast<std::int64_t>(shape.columns - 1) * member.matrix_stride;
            if ((member.count != 1 || member.array_stride != 0) && member.array_stride < width)
                error(field, "invalid array_stride");
            if (member.count == 0) {
                if (block.kind != "storage_block" || &member != &block.members.back() ||
                    member.offset != block.block_size)
                    error(field, "invalid runtime array");
                continue;
            }
            const auto size =
                width + static_cast<std::int64_t>(member.count - 1) * member.array_stride;
            if (member.offset + size > block.block_size ||
                !reserve_range(used, member.offset, size))
                error(field, "overlapping or out-of-range offset");
        }
    }

    void check_bindings(const ShaderLayoutV1& layout) {
        std::set<std::pair<int, int>> logical;
        std::map<std::string, std::vector<Range>> slots;
        for (const auto& r : layout.resources) {
            const auto path = label(r);
            if (r.stages.empty() || !std::ranges::includes(layout.stages, r.stages))
                error(path, "invalid stages");
            if (r.set < 0 || r.set > 3 || r.binding < 0 ||
                !logical.emplace(r.set, r.binding).second)
                error(path, "invalid or duplicate set/binding");
            // A descriptor array occupies one logical binding and count consecutive GL slots.
            const auto limit = slot_limit(r.kind);
            if (r.gl_slot < 0 || r.count <= 0 || r.count > limit || r.gl_slot > limit - r.count ||
                !reserve_range(slots[r.kind], r.gl_slot, r.count))
                error(path, "overlapping or out-of-limit gl_slot/count");
            if (r.access != "read" && ((r.kind != "storage_image" && r.kind != "storage_block") ||
                                       (r.access != "write" && r.access != "read_write")))
                error(path, "invalid access");
            if (r.kind == "uniform_block" || r.kind == "storage_block") {
                if (!r.scalar.empty() || !r.dimension.empty() || r.comparison)
                    error(path, "unexpected image declaration");
                check_block(r);
            } else {
                if (r.block_size || !r.members.empty() || !r.default_bytes.empty())
                    error(path, "unexpected block declaration");
                if (r.kind == "sampler") {
                    if (r.scalar != "none" || r.dimension != "none")
                        error(path, "invalid sampler scalar or dimension");
                } else if ((r.scalar != "float" && r.scalar != "int" && r.scalar != "uint") ||
                           !named(r.dimension) || r.dimension == "none") {
                    error(path, "invalid image scalar or dimension");
                }
            }
        }
    }

    void check_io(const ShaderLayoutV1& layout) {
        std::map<std::pair<std::string, std::string>, std::vector<Range>> locations;
        for (const auto& io : layout.io) {
            const auto shape = shape_of(io.type);
            const bool geometry = io.stage == "geom" && io.direction == "in";
            if (!layout.stages.contains(io.stage) || io.stage == "comp" ||
                (io.direction != "in" && io.direction != "out") || io.count <= 0 ||
                io.location < 0 || !shape.width ||
                (io.interpolation != "flat" && io.interpolation != "smooth" &&
                 io.interpolation != "noperspective"))
                error(label(io), "invalid stage IO");
            const int columns = shape.columns * (shape.width * shape.bytes > 16 ? 2 : 1);
            const auto size = static_cast<std::int64_t>(columns) * (geometry ? 1 : io.count);
            if (!reserve_range(locations[{io.stage, io.direction}], io.location, size))
                error(label(io), "overlapping location");
            if (io.direction != "in" || io.stage == "vert")
                continue;
            const auto* previous = !geometry && layout.stages.contains("geom") ? "geom" : "vert";
            const auto source = std::ranges::find_if(layout.io, [&](const auto& output) {
                return output.direction == "out" && output.stage == previous &&
                       output.location == io.location;
            });
            if (source == layout.io.end() || source->type != io.type ||
                source->interpolation != io.interpolation ||
                (!geometry && source->count != io.count))
                error(label(io), "interstage location, type, interpolation or count mismatch");
        }
    }

    static std::string key(const ShaderStageIo& io) {
        return label(io);
    }
    static std::string key(const auto& row) {
        return row.name;
    }
    static std::string path(const ShaderMember& member, const std::string& parent) {
        return parent + "." + member.name;
    }
    static std::string path(const auto& row, const std::string&) {
        return label(row);
    }

    template<class Row>
    void compare(const std::vector<Row>& expected,
                 const std::vector<Row>& actual,
                 const std::string& parent) {
        std::map<std::string, const Row*> remaining;
        for (const auto& row : actual)
            if (!remaining.emplace(key(row), &row).second)
                error(path(row, parent), "duplicate reflection");
        std::set<std::string> declarations;
        for (const auto& row : expected) {
            const auto field = path(row, parent);
            if (!named(row.name) || !declarations.insert(key(row)).second)
                error(field, "unnamed or duplicate declaration");
            if (row.required ? !row.reason.empty() : !named(row.reason))
                error(field, "invalid optional reason");
            if constexpr (std::is_same_v<Row, ShaderStageIo>) {
                // GL exposes the linked endpoints. The stage modules cover varyings.
                if (gl && !(row.stage == "vert" && row.direction == "in") &&
                    !(row.stage == "frag" && row.direction == "out"))
                    continue;
            }
            const auto found = remaining.find(key(row));
            if (found == remaining.end()) {
                if (row.required)
                    error(field, "missing required declaration");
                continue;
            }
            compare_fields(row, *found->second, field);
            remaining.erase(found);
        }
        for (const auto& [name, row] : remaining)
            error(path(*row, parent), "extra active declaration");
    }

    void compare_fields(const ShaderStageIo& e, const ShaderStageIo& a, const std::string& field) {
        check(e.type == a.type, field, "type");
        check(e.count == a.count, field, "count");
        check(e.location == a.location, field, "location");
        if (!gl)
            check(e.interpolation == a.interpolation, field, "interpolation");
    }

    void
    compare_fields(const ShaderResource& e, const ShaderResource& a, const std::string& field) {
        check(e.kind == a.kind, field, "kind");
        check(e.stages == a.stages, field, "stages");
        check(e.scalar == a.scalar, field, "scalar");
        check(e.dimension == a.dimension, field, "dimension");
        check(e.comparison == a.comparison, field, "comparison");
        check(e.count == a.count, field, "count");
        check(e.gl_slot == a.gl_slot, field, "gl_slot");
        check(e.block_size == a.block_size, field, "block_size/padding");
        if (!gl) {
            check(e.set == a.set, field, "set");
            check(e.binding == a.binding, field, "binding");
            check(e.access == a.access, field, "access");
            check(e.default_bytes == a.default_bytes, field, "default_bytes");
        }
        compare(e.members, a.members, field);
    }

    void compare_fields(const ShaderMember& e, const ShaderMember& a, const std::string& field) {
        check(e.type == a.type, field, "type");
        check(e.offset == a.offset, field, "offset");
        check(e.count == a.count, field, "count");
        check(e.array_stride == a.array_stride, field, "array_stride");
        check(e.matrix_stride == a.matrix_stride, field, "matrix_stride");
        check(e.major == a.major, field, "major");
    }
};
} // namespace

ValidationResult ValidateReflectedLayout(const ReflectedLayout& reflected,
                                         const ExpectedLayout& expected) {
    if (expected.abi.has_value()) {
        if (!reflected.abi.has_value())
            return {false,
                    false,
                    stages_of(expected.abi->stages) + " missing v1 reflection for " +
                        expected.abi->program};
        return AbiValidation(reflected.linked_gl).validate(*expected.abi, *reflected.abi);
    }

    ValidationResult res;
    std::string errs;
    std::string warns;

    for (const auto& es : expected.samplers) {
        const ReflectedSampler* rs = reflected.find_sampler(es.name);
        if (!rs) {
            // The linker strips declared-but-unused uniforms -> not a hard fail.
            warns += "  sampler '" + es.name + "' (" + SamplerName(es.type) +
                     ") not active in the linked program (stripped-unused?)\n";
            continue;
        }
        if (es.type != SamplerType::Unknown && rs->type != es.type) {
            errs += "  sampler '" + es.name + "' TYPE mismatch: shader declares " +
                    SamplerName(rs->type) + ", pass adopts it as " + SamplerName(es.type) + "\n";
        }
        if (es.unit >= 0 && rs->unit != es.unit) {
            errs += "  sampler '" + es.name +
                    "' UNIT mismatch: shader layout(binding)=" + std::to_string(rs->unit) +
                    ", pass binds unit " + std::to_string(es.unit) + "\n";
        }
    }

    auto check_block = [&](const std::vector<ExpectedBlock>& exp,
                           const std::vector<ReflectedBlock>& refl,
                           const char* kind) {
        for (const auto& eb : exp) {
            const ReflectedBlock* rb = find_block_impl(refl, eb.name);
            if (!rb) {
                warns += std::string("  ") + kind + " '" + eb.name +
                         "' not active in the linked program\n";
                continue;
            }
            if (eb.binding >= 0 && rb->binding != eb.binding) {
                errs += std::string("  ") + kind + " '" + eb.name +
                        "' BINDING mismatch: shader binding=" + std::to_string(rb->binding) +
                        ", pass expects " + std::to_string(eb.binding) + "\n";
            }
        }
    };
    check_block(expected.uniform_blocks, reflected.uniform_blocks, "UBO");
    check_block(expected.storage_blocks, reflected.storage_blocks, "SSBO");

    res.ok = errs.empty();
    res.had_warning = !warns.empty();
    if (!errs.empty()) {
        res.diagnostic =
            "reflected-layout MISMATCH for pass '" + expected.pass_name + "':\n" + errs;
        if (!warns.empty())
            res.diagnostic += warns;
    } else if (!warns.empty()) {
        res.diagnostic =
            "reflected-layout warnings for pass '" + expected.pass_name + "':\n" + warns;
    }
    return res;
}

} // namespace Luminumbra::Rendering
