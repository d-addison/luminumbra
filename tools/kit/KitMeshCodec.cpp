#include "KitMeshCodec.h"

#include "luminumbra_common/authoring/KitJson.h"

#include <cgltf.h>
#include <meshoptimizer.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>

namespace Luminumbra::Kit {
namespace {
using Json = nlohmann::json;
using Bytes = std::vector<std::uint8_t>;
using Input = std::span<const std::uint8_t>;
constexpr auto kCompression = "EXT_meshopt_compression";
constexpr auto kQuantization = "KHR_mesh_quantization";
constexpr size_t kLimit = 512 * 1024 * 1024;
static_assert(std::endian::native == std::endian::little); // Same as cgltf and LMSH.

void Require(bool ok, const char* rule) {
    if (!ok)
        throw std::runtime_error(rule);
}

size_t Number(const Json& value) {
    Require(value.is_number_unsigned() && value <= kLimit, "meshopt.bounds");
    return value.get<size_t>();
}

size_t Offset(const Json& item) {
    return item.contains("byteOffset") ? Number(item.at("byteOffset")) : 0;
}

size_t Length(const Json& item) {
    const size_t n = Number(item.at("byteLength"));
    Require(n > 0, "meshopt.length");
    return n;
}

Input Slice(Input bytes, const Json& item) {
    const auto start = Offset(item), size = Length(item);
    Require(start <= bytes.size() && size <= bytes.size() - start, "meshopt.bounds");
    return bytes.subspan(start, size);
}

size_t Align(size_t n) {
    return (n + 3) & ~size_t{3};
}

size_t Reserve(Bytes& bytes, size_t n) {
    const size_t start = Align(bytes.size());
    Require(start <= kLimit && n <= kLimit - start, "meshopt.expanded_limit");
    bytes.resize(start + n);
    return start;
}

template<typename T>
T Read(const std::uint8_t* data) {
    T value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

// Inspect the authored JSON too. cgltf defaults an unknown filter to NONE.
bool Declared(const Json& doc, const char* field, const char* name) {
    if (!doc.contains(field))
        return false;
    const auto& names = doc.at(field);
    Require(names.is_array(), "meshopt.declarations");
    return std::find(names.begin(), names.end(), name) != names.end();
}

void DecodeStream(const Json& stream, Json& view, Input source, Bytes& binary) {
    Require(Number(stream.at("buffer")) == 0, "meshopt.source");
    Require(!stream.contains("filter") || stream.at("filter") == "NONE", "meshopt.filter");
    const auto& mode = stream.at("mode");
    const size_t stride = Number(stream.at("byteStride")), count = Number(stream.at("count"));
    const size_t size = Length(view);
    Require(stride && count && count <= kLimit / stride && count * stride == size,
            "meshopt.length");
    const auto compressed = Slice(source, stream);
    const bool attributes = mode == "ATTRIBUTES";
    if (attributes) {
        Require(stride <= 256 && stride % 4 == 0 &&
                    (!view.contains("byteStride") || Number(view.at("byteStride")) == stride),
                "meshopt.stride");
    } else {
        Require(mode == "INDICES" || mode == "TRIANGLES", "meshopt.mode");
        Require((stride == 2 || stride == 4) && !view.contains("byteStride") &&
                    (mode != "TRIANGLES" || count % 3 == 0),
                "meshopt.indices");
    }
    const size_t start = Reserve(binary, size);
    auto* dest = binary.data() + start;
    if (attributes) {
        Require(meshopt_decodeVertexBuffer(
                    dest, count, stride, compressed.data(), compressed.size()) == 0,
                "meshopt.stream");
    } else {
        // Always decode wide. Narrow decoders truncate invalid indices before
        // the normal index-range check could see them.
        Require(count <= kLimit / sizeof(unsigned int), "meshopt.expanded_limit");
        std::vector<unsigned int> indices(count);
        const int status =
            mode == "TRIANGLES"
                ? meshopt_decodeIndexBuffer(
                      indices.data(), count, 4, compressed.data(), compressed.size())
                : meshopt_decodeIndexSequence(
                      indices.data(), count, 4, compressed.data(), compressed.size());
        Require(status == 0, "meshopt.stream");
        for (const auto index : indices) {
            Require(stride == 4 || index <= UINT16_MAX, "meshopt.index_width");
            std::memcpy(dest, &index, stride);
            dest += stride;
        }
    }
    view["buffer"] = 0;
    view["byteOffset"] = start;
    view.at("extensions").erase(kCompression);
    if (view.at("extensions").empty())
        view.erase("extensions");
}

void CheckStreamAccessors(const Json& doc) {
    const auto& views = doc.at("bufferViews");
    for (const auto& accessor : doc.at("accessors")) {
        Require(!accessor.contains("sparse") && Number(accessor.at("bufferView")) < views.size(),
                "meshopt.accessor");
        const auto& view = views.at(Number(accessor.at("bufferView")));
        if (!view.contains("extensions") || !view.at("extensions").contains(kCompression))
            continue;
        const auto& stream = view.at("extensions").at(kCompression);
        if (stream.at("mode") == "INDICES" || stream.at("mode") == "TRIANGLES") {
            const auto type = Number(accessor.at("componentType"));
            Require(accessor.at("type") == "SCALAR" && (type == 5123 || type == 5125) &&
                        Number(stream.at("byteStride")) == (type == 5123 ? 2u : 4u) &&
                        !accessor.value("normalized", false),
                    "meshopt.indices");
        }
    }
}

void ExpandViews(Json& doc, Input source, Bytes& binary) {
    CheckStreamAccessors(doc);
    auto& buffers = doc.at("buffers");
    const bool placeholder = buffers.size() == 2;
    if (placeholder) {
        const auto& fallback = buffers.at(1);
        Require(Declared(doc, "extensionsRequired", kCompression) && !fallback.contains("uri") &&
                    (!fallback.contains("extensions") ||
                     fallback.at("extensions") == Json{{kCompression, {{"fallback", true}}}}),
                "meshopt.fallback");
    }
    bool found = false;
    for (auto& view : doc.at("bufferViews")) {
        const size_t buffer = Number(view.at("buffer"));
        Require(buffer < buffers.size(), "meshopt.buffer");
        const size_t capacity = Length(buffers.at(buffer));
        Require(Offset(view) <= capacity && Length(view) <= capacity - Offset(view),
                "meshopt.bounds");
        if (view.contains("extensions") && view.at("extensions").contains(kCompression)) {
            Require(Declared(doc, "extensionsUsed", kCompression) && Offset(view) % 4 == 0,
                    "meshopt.declarations");
            DecodeStream(view.at("extensions").at(kCompression), view, source, binary);
            found = true;
        } else {
            Require(buffer == 0, "meshopt.fallback");
        }
    }
    Require(found == Declared(doc, "extensionsUsed", kCompression) &&
                (found || (!placeholder && !Declared(doc, "extensionsRequired", kCompression))),
            "meshopt.declarations");
    if (placeholder)
        buffers.erase(1);
}

enum class Role {
    Position,
    Normal,
    Texcoord,
    Tangent,
    Index
};
using Roles = std::map<size_t, Role>;

Roles Geometry(const Json& doc) {
    Roles roles;
    const auto add = [&](const Json& ref, Role role) {
        const auto [it, inserted] = roles.emplace(Number(ref), role);
        Require(inserted || it->second == role, "meshopt.semantic");
    };
    for (const auto& mesh : doc.at("meshes")) {
        for (const auto& primitive : mesh.at("primitives")) {
            add(primitive.at("indices"), Role::Index);
            for (const auto& [name, ref] : primitive.at("attributes").items()) {
                if (name == "POSITION")
                    add(ref, Role::Position);
                else if (name == "NORMAL")
                    add(ref, Role::Normal);
                else if (name.starts_with("TEXCOORD_"))
                    add(ref, Role::Texcoord);
                else if (name == "TANGENT")
                    add(ref, Role::Tangent);
            }
        }
    }
    return roles;
}

size_t Lanes(Role role) {
    switch (role) {
        case Role::Index:
            return 1;
        case Role::Texcoord:
            return 2;
        case Role::Tangent:
            return 4;
        default:
            return 3;
    }
}

struct Layout {
    size_t count;
    size_t start;
    size_t stride;
    size_t component;
};

Layout Inspect(const Json& accessor, const Json& view, Role role) {
    const size_t count = Number(accessor.at("count"));
    const size_t offset = Offset(accessor), size = Length(view);
    const auto type = Number(accessor.at("componentType"));
    Require(type >= 5120 && type <= 5126 && type != 5124 && !accessor.contains("sparse"),
            "meshopt.accessor");
    const size_t component = type <= 5121 ? 1 : type <= 5123 ? 2 : 4;
    const size_t width = component * Lanes(role);
    const size_t stride = view.contains("byteStride") ? Number(view.at("byteStride")) : width;
    Require(count && stride >= width && stride <= 252 && offset <= size && width <= size - offset &&
                count - 1 <= (size - offset - width) / stride && offset % component == 0 &&
                Offset(view) % component == 0,
            "meshopt.accessor");
    if (role == Role::Index) {
        Require(accessor.at("type") == "SCALAR" && (type == 5121 || type == 5123 || type == 5125) &&
                    !accessor.value("normalized", false) && !view.contains("byteStride"),
                "meshopt.indices");
    } else {
        Require(accessor.at("type") == "VEC" + std::to_string(Lanes(role)) && stride % 4 == 0 &&
                    offset % 4 == 0,
                "meshopt.attribute");
    }
    return {count, Offset(view) + offset, stride, component};
}

float Expand(const std::uint8_t* data, size_t type, bool normalized) {
    switch (type) {
        case 5120: {
            const float v = Read<std::int8_t>(data);
            return normalized ? std::max(-1.0f, v / 127.0f) : v;
        }
        case 5121:
            return *data / (normalized ? 255.0f : 1.0f);
        case 5122: {
            const float v = Read<std::int16_t>(data);
            return normalized ? std::max(-1.0f, v / 32767.0f) : v;
        }
        default:
            return Read<std::uint16_t>(data) / (normalized ? 65535.0f : 1.0f);
    }
}

// Material coverage, static, skin and morph import all consume ordinary float
// accessors. Expand exactly once per referenced accessor, including shared UVs.
void ExpandAttributes(Json& doc, Bytes& binary) {
    const bool quantized = Declared(doc, "extensionsUsed", kQuantization);
    Require(quantized == Declared(doc, "extensionsRequired", kQuantization),
            "meshopt.declarations");
    auto& views = doc.at("bufferViews");
    for (const auto& [index, role] : Geometry(doc)) {
        auto& accessor = doc.at("accessors").at(index);
        const auto& view = views.at(Number(accessor.at("bufferView")));
        const auto layout = Inspect(accessor, view, role);
        if (role == Role::Index)
            continue;
        const auto type = Number(accessor.at("componentType"));
        const bool normalized = accessor.value("normalized", false);
        if (type == 5126) {
            Require(!normalized, "meshopt.attribute");
            continue;
        }
        const bool direction = role == Role::Normal || role == Role::Tangent;
        Require(quantized && type <= 5123 &&
                    (!direction || (normalized && (type == 5120 || type == 5122))),
                "meshopt.quantization");
        const size_t lanes = Lanes(role);
        Require(layout.count <= kLimit / (lanes * sizeof(float)), "meshopt.expanded_limit");
        const size_t size = layout.count * lanes * sizeof(float);
        const size_t start = Reserve(binary, size);
        auto* dest = binary.data() + start;
        for (size_t i = 0; i < layout.count; ++i) {
            const auto* src = binary.data() + layout.start + i * layout.stride;
            for (size_t j = 0; j < lanes; ++j) {
                const float value = Expand(src + j * layout.component, type, normalized);
                std::memcpy(dest, &value, sizeof(value));
                dest += sizeof(value);
            }
        }
        accessor["bufferView"] = views.size();
        accessor["componentType"] = 5126;
        for (const auto* field : {"normalized", "byteOffset", "min", "max"})
            accessor.erase(field);
        views.push_back({{"buffer", 0}, {"byteOffset", start}, {"byteLength", size}});
    }
}

Bytes EncodeIndices(const Layout& layout, Input source, Json& accessor, size_t& stride) {
    std::vector<unsigned int> indices(layout.count);
    unsigned int maximum = 0;
    for (size_t i = 0; i < layout.count; ++i) {
        std::memcpy(
            &indices[i], source.data() + layout.start + i * layout.stride, layout.component);
        maximum = std::max(maximum, indices[i]);
    }
    Require(maximum < kLimit, "meshopt.indices");
    stride = maximum <= UINT16_MAX ? 2 : 4;
    accessor["componentType"] = stride == 2 ? 5123 : 5125;
    // The sequence codec preserves all three corners in order. The triangle
    // codec may cyclically permute them.
    Bytes stream(meshopt_encodeIndexSequenceBound(indices.size(), maximum + 1));
    stream.resize(
        meshopt_encodeIndexSequence(stream.data(), stream.size(), indices.data(), indices.size()));
    return stream;
}

Bytes EncodeAttribute(
    const Layout& layout, Input source, Json& accessor, Role role, size_t& stride) {
    Require(accessor.at("componentType") == 5126 && !accessor.value("normalized", false),
            "meshopt.expected_float");
    const size_t lanes = Lanes(role);
    const auto value = [&](size_t i, size_t j) {
        return Read<float>(source.data() + layout.start + i * layout.stride + j * sizeof(float));
    };
    bool quantize = true;
    bool nonnegative = true;
    for (size_t i = 0; i < layout.count; ++i)
        for (size_t j = 0; j < lanes; ++j) {
            const auto v = value(i, j);
            Require(std::isfinite(v), "meshopt.nonfinite");
            quantize &= std::abs(v) <= 1.0f;
            nonnegative &= v >= 0;
        }
    // Do not clamp tiled UVs or change node transforms (which can also place
    // sockets and skins). Use lossless meshopt for out-of-domain attributes.
    const bool unorm = nonnegative && (role == Role::Position || role == Role::Texcoord);
    const int scale = unorm ? 65535 : 32767;
    stride = Align(lanes * (quantize ? 2 : 4));
    Bytes vertices(layout.count * stride);
    std::vector<int> low(lanes, scale), high(lanes, -scale);
    for (size_t i = 0; i < layout.count; ++i) {
        auto* row = vertices.data() + i * stride;
        if (!quantize) {
            std::memcpy(row, source.data() + layout.start + i * layout.stride, stride);
            continue;
        }
        for (size_t j = 0; j < lanes; ++j) {
            // A binary32 times a 16-bit integer is exact in binary64.
            const int q = static_cast<int>(std::round(static_cast<double>(value(i, j)) * scale));
            low[j] = std::min(low[j], q);
            high[j] = std::max(high[j], q);
            const auto bits = static_cast<std::uint16_t>(q);
            std::memcpy(row + 2 * j, &bits, sizeof(bits));
        }
    }
    if (quantize) {
        accessor["componentType"] = unorm ? 5123 : 5122;
        accessor["normalized"] = true;
        if (role == Role::Position || accessor.contains("min"))
            accessor["min"] = low;
        if (role == Role::Position || accessor.contains("max"))
            accessor["max"] = high;
    }
    Bytes stream(meshopt_encodeVertexBufferBound(layout.count, stride));
    stream.resize(meshopt_encodeVertexBuffer(
        stream.data(), stream.size(), vertices.data(), layout.count, stride));
    return stream;
}

void Encode(Json& doc, Input source, Bytes& binary) {
    auto& views = doc.at("bufferViews");
    const auto roles = Geometry(doc);
    auto& accessors = doc.at("accessors");
    Json packed = Json::array();
    // Copy image, skin, morph delta and other untouched views exactly once.
    std::map<size_t, size_t> retained;
    const auto retain = [&](Json& owner) {
        const size_t index = Number(owner.at("bufferView"));
        const auto [it, inserted] = retained.emplace(index, packed.size());
        if (inserted) {
            auto view = views.at(index);
            const auto bytes = Slice(source, view);
            const size_t start = Reserve(binary, bytes.size());
            std::memcpy(binary.data() + start, bytes.data(), bytes.size());
            view["byteOffset"] = start;
            packed.push_back(std::move(view));
        }
        owner["bufferView"] = it->second;
    };
    if (doc.contains("images"))
        for (auto& image : doc.at("images"))
            retain(image);
    for (size_t i = 0; i < accessors.size(); ++i)
        if (!roles.contains(i))
            retain(accessors.at(i));

    size_t expanded = 0;
    bool quantized = false;
    for (const auto& [index, role] : roles) {
        auto& accessor = accessors.at(index);
        const auto& view = views.at(Number(accessor.at("bufferView")));
        const auto layout = Inspect(accessor, view, role);
        size_t stride = 0;
        const bool indices = role == Role::Index;
        const auto stream = indices ? EncodeIndices(layout, source, accessor, stride)
                                    : EncodeAttribute(layout, source, accessor, role, stride);
        Require(!stream.empty(), "meshopt.encode");
        quantized |= accessor.value("normalized", false);
        const size_t start = Reserve(binary, stream.size());
        std::memcpy(binary.data() + start, stream.data(), stream.size());
        expanded = Align(expanded);
        const size_t size = layout.count * stride;
        Require(expanded <= kLimit && size <= kLimit - expanded, "meshopt.expanded_limit");
        Json info{{"buffer", 0},
                  {"byteOffset", start},
                  {"byteLength", stream.size()},
                  {"count", layout.count},
                  {"byteStride", stride},
                  {"mode", indices ? "INDICES" : "ATTRIBUTES"}};
        Json result{{"buffer", 1},
                    {"byteOffset", expanded},
                    {"byteLength", size},
                    {"extensions", {{kCompression, info}}}};
        if (!indices)
            result["byteStride"] = stride;
        accessor["bufferView"] = packed.size();
        accessor.erase("byteOffset");
        packed.push_back(std::move(result));
        expanded += size;
    }
    Require(expanded > 0, "meshopt.empty");
    views = std::move(packed);
    doc.at("buffers").push_back(
        {{"byteLength", expanded}, {"extensions", {{kCompression, {{"fallback", true}}}}}});
    for (const auto* field : {"extensionsUsed", "extensionsRequired"}) {
        doc[field].push_back(kCompression);
        if (quantized)
            doc[field].push_back(kQuantization);
    }
}

void WriteGlb(Json& doc, Bytes& binary, Bytes& output) {
    doc.at("buffers").at(0)["byteLength"] = binary.size();
    std::string json = doc.dump();
    json.resize(Align(json.size()), ' ');
    binary.resize(Align(binary.size()));
    Require(json.size() + binary.size() + 28 <= kLimit, "meshopt.expanded_limit");
    output.resize(json.size() + binary.size() + 28);
    const auto word = [&](size_t offset, size_t value) {
        const auto n = static_cast<std::uint32_t>(value);
        std::memcpy(output.data() + offset, &n, sizeof(n));
    };
    word(0, 0x46546c67);
    word(4, 2);
    word(8, output.size());
    word(12, json.size());
    word(16, 0x4e4f534a);
    std::memcpy(output.data() + 20, json.data(), json.size());
    word(20 + json.size(), binary.size());
    word(24 + json.size(), 0x004e4942);
    std::memcpy(output.data() + 28 + json.size(), binary.data(), binary.size());
}

bool Transform(const cgltf_data& data, Bytes& output, bool encode) try {
    Require(data.file_type == cgltf_file_type_glb && data.bin && data.buffers_count >= 1 &&
                data.buffers_count <= 2 && data.buffers[0].size <= data.bin_size,
            "kit.buffer");
    auto doc = Json::parse(data.json, data.json + data.json_size);
    const auto& first = doc.at("buffers").at(0);
    Require(!first.contains("uri") && Length(first) == data.buffers[0].size, "kit.buffer");
    const Input source(static_cast<const std::uint8_t*>(data.bin), data.buffers[0].size);
    Bytes binary;
    if (encode) {
        Require(!Authoring::KitJson::HasGrowthOrder(doc),
                "plant.order_compressed: Keep growing stages uncompressed in one embedded "
                "GLB buffer without EXT_meshopt_compression.");
        Require(data.buffers_count == 1 && !Declared(doc, "extensionsUsed", kCompression) &&
                    !Declared(doc, "extensionsUsed", kQuantization),
                "meshopt.expected_uncompressed");
        for (const auto& view : doc.at("bufferViews")) {
            Require(Number(view.at("buffer")) == 0 && !view.contains("extensions"),
                    "meshopt.buffer");
            Slice(source, view);
        }
        Encode(doc, source, binary);
    } else {
        binary.assign(source.begin(), source.end());
        ExpandViews(doc, source, binary);
        ExpandAttributes(doc, binary);
        for (const auto* field : {"extensionsUsed", "extensionsRequired"}) {
            if (!doc.contains(field))
                continue;
            auto& names = doc.at(field);
            names.erase(std::remove_if(names.begin(),
                                       names.end(),
                                       [](const Json& name) {
                                           return name == kCompression || name == kQuantization;
                                       }),
                        names.end());
            if (names.empty())
                doc.erase(field);
        }
    }
    WriteGlb(doc, binary, output);
    return true;
} catch (const std::exception& e) {
    std::cerr << "Kit geometry: " << e.what() << '\n';
    return false;
}
} // namespace

bool PrepareGeometry(cgltf_data*& data, Bytes& storage) {
    const auto relevant = [](const char* name) {
        return std::strcmp(name, kCompression) == 0 || std::strcmp(name, kQuantization) == 0;
    };
    if (data->extensions_used_count == 0 ||
        std::none_of(
            data->extensions_used, data->extensions_used + data->extensions_used_count, relevant))
        return true;
    if (!Transform(*data, storage, false))
        return false;
    // cgltf_validate reads index bounds directly from buffer->data, bypassing
    // buffer_view->data. Reparse one dense GLB so every consumer sees the same bytes.
    cgltf_options options{};
    cgltf_data* decoded = nullptr;
    if (cgltf_parse(&options, storage.data(), storage.size(), &decoded) != cgltf_result_success)
        return false;
    cgltf_free(data);
    data = decoded;
    return true;
}

bool TranscodeGeometry(const char* input, const char* output, bool encode) {
    cgltf_options options{};
    cgltf_data* raw = nullptr;
    if (cgltf_parse_file(&options, input, &raw) != cgltf_result_success)
        return false;
    const std::unique_ptr<cgltf_data, decltype(&cgltf_free)> data(raw, cgltf_free);
    Bytes bytes;
    if (!Transform(*data, bytes, encode))
        return false;
    std::ofstream file(output, std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    file.close();
    return static_cast<bool>(file);
}
} // namespace Luminumbra::Kit
