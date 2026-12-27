#include "KitLoader.h"
#include "MorphImport.h"
#include "luminumbra_common/animation/MorphMesh.h"
#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/authoring/StaticMeshFormat.h"

#define CGLTF_IMPLEMENTATION
#include <cgltf.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <set>
#include <string_view>

namespace Luminumbra::Kit {
namespace {
using Authoring::Detail::Sha256;

std::uint32_t Word(Bytes bytes, std::size_t at) {
    return bytes[at] | (std::uint32_t(bytes[at + 1]) << 8) | (std::uint32_t(bytes[at + 2]) << 16) |
           (std::uint32_t(bytes[at + 3]) << 24);
}

std::size_t Number(const Json& value, const char* rule) {
    Require(value.is_number_unsigned() && value <= 268435456, rule);
    return value.get<std::size_t>();
}

std::size_t Offset(const Json& row) {
    return row.contains("byteOffset") ? Number(row.at("byteOffset"), "accessor.data") : 0;
}

void Extensions(const Json& value) {
    if (!value.is_structured())
        return;
    if (value.is_object())
        Require(!value.contains("extensions") ||
                    (value.at("extensions").is_object() && value.at("extensions").empty()),
                "extension.unsupported");
    for (const auto& child : value)
        Extensions(child);
}

Bytes ParseGlb(Bytes bytes, Json& doc) {
    Require(bytes.size() >= 28 && Word(bytes, 0) == 0x46546c67 && Word(bytes, 4) == 2 &&
                Word(bytes, 8) == bytes.size() && Word(bytes, 16) == 0x4e4f534a,
            "glb.invalid");
    const std::size_t length = Word(bytes, 12);
    Require(length % 4 == 0 && length <= bytes.size() - 28 &&
                Word(bytes, 24 + length) == 0x004e4942 &&
                Word(bytes, 20 + length) == bytes.size() - 28 - length && bytes.size() % 4 == 0,
            "glb.invalid");
    doc = Parse(bytes.subspan(20, length), "glb.invalid");
    if (Authoring::KitJson::HasGrowthOrder(doc)) {
        const std::string_view text(reinterpret_cast<const char*>(bytes.data() + 20), length);
        if (const auto* rule = Authoring::KitJson::PlantEscapeError(text)) {
            throw Refusal{rule, Json::object()};
        }
        Require(Authoring::KitJson::UncompressedPlant(doc), "plant.order_compressed");
    }
    Require(doc.at("asset").at("version") == "2.0", "glb.invalid");
    const auto& buffers = doc.at("buffers");
    Require(buffers.is_array() && buffers.size() == 1 && !buffers.at(0).contains("uri"),
            "glb.invalid");
    const auto size = Number(buffers.at(0).at("byteLength"), "glb.invalid");
    const auto binary = bytes.subspan(28 + length);
    Require(size <= binary.size() && binary.size() - size < 4, "glb.invalid");
    Require(!doc.contains("extensionsUsed") && !doc.contains("extensionsRequired"),
            "extension.unsupported");
    Extensions(doc);
    for (const auto& img : doc.value("images", Json::array()))
        Require(img.is_object() && !img.contains("uri"), "image.external");
    return binary.first(size);
}

// Validate offsets before any decode. No pointer casts into potentially unaligned data.
struct Stream {
    std::size_t count, stride, width, component, size;
    bool normalized;
    Bytes data;
    std::uint32_t UInt(std::size_t row, std::size_t lane) const {
        const auto at = row * stride + lane * size;
        if (size == 1)
            return data[at];
        if (size == 2)
            return data[at] | (std::uint32_t(data[at + 1]) << 8);
        return Word(data, at);
    }
    float Float(std::size_t row, std::size_t lane) const {
        const auto raw = UInt(row, lane);
        return component == 5126 ? std::bit_cast<float>(raw)
                                 : static_cast<float>(raw) / (size == 1 ? 255.F : 65535.F);
    }
};

std::vector<Stream> Streams(const Json& doc, Bytes bytes) {
    const auto& views = doc.at("bufferViews");
    const auto& accessors = doc.at("accessors");
    Require(views.is_array() && accessors.is_array(), "accessor.invalid");
    for (const auto& view : views) {
        const auto offset = Offset(view);
        Require(Number(view.at("buffer"), "accessor.data") == 0 && offset <= bytes.size() &&
                    Number(view.at("byteLength"), "accessor.data") <= bytes.size() - offset,
                "accessor.data");
        if (view.contains("byteStride")) {
            auto stride = Number(view.at("byteStride"), "accessor.data");
            Require(stride >= 4 && stride <= 252 && stride % 4 == 0, "accessor.data");
        }
    }
    std::vector<Stream> result;
    static const std::map<std::string, std::size_t> widths{
        {"SCALAR", 1}, {"VEC2", 2}, {"VEC3", 3}, {"VEC4", 4}, {"MAT4", 16}};
    for (const auto& acc : accessors) {
        Require(!acc.contains("sparse"), "accessor.sparse");
        const auto i = Number(acc.at("bufferView"), "accessor.data");
        Require(i < views.size(), "accessor.data");
        const auto& view = views.at(i);
        const auto start = Offset(view), relative = Offset(acc);
        const auto component = Number(acc.at("componentType"), "accessor.data");
        const auto format = widths.find(acc.at("type").get<std::string>());
        Require(format != widths.end() && (component == 5121 || component == 5123 ||
                                           component == 5125 || component == 5126),
                "accessor.data");
        const std::size_t size = component == 5121 ? 1 : (component == 5123 ? 2 : 4);
        const auto width = format->second, element = size * width;
        const auto stride = view.value("byteStride", element);
        const auto length = Number(view.at("byteLength"), "accessor.data");
        const auto count = Number(acc.at("count"), "accessor.data");
        Require(count > 0 && count <= 3000000 && stride >= element && relative % size == 0 &&
                    start % size == 0 && relative <= length && element <= length - relative &&
                    count - 1 <= (length - relative - element) / stride,
                "accessor.data");
        result.push_back({count,
                          stride,
                          width,
                          component,
                          size,
                          acc.value("normalized", false),
                          bytes.subspan(start + relative, length - relative)});
    }
    return result;
}

class Decoder {
public:
    Decoder(const Json& doc, Bytes bytes)
        : streams(Streams(doc, bytes)) {}

    const Stream&
    Get(const Json& index, std::size_t width, std::initializer_list<std::size_t> types) const {
        const auto i = Number(index, "accessor.reference");
        Require(i < streams.size(), "accessor.reference");
        const auto& stream = streams[i];
        Require(stream.width == width &&
                    std::find(types.begin(), types.end(), stream.component) != types.end(),
                "accessor.format");
        return stream;
    }

    void Floats(const Stream& stream, std::vector<float>& dest, std::size_t count) const {
        Require(!stream.normalized, "accessor.format");
        Require(stream.count == count, "attribute.count");
        dest.reserve(count * stream.width);
        for (std::size_t v = 0; v < count; ++v)
            for (std::size_t lane = 0; lane < stream.width; ++lane) {
                float x = stream.Float(v, lane);
                if (!std::isfinite(x))
                    throw Refusal{"accessor.non_finite", {{"vertex", v}}};
                dest.push_back(x);
            }
    }

    Draw Primitive(const Json& row, bool skin, bool morph, std::size_t jointCount) {
        Require(!row.contains("mode") || Number(row.at("mode"), "primitive.triangles") == 4,
                "primitive.triangles");
        Require(morph || !row.contains("targets"), "primitive.morph_targets");
        const auto& attrs = row.at("attributes");
        Require(attrs.is_object(), "primitive.attributes");
        if (morph) {
            Require(attrs.size() == 3 && attrs.contains("POSITION") && attrs.contains("NORMAL") &&
                        attrs.contains("TEXCOORD_0"),
                    "morph.attributes");
            Require(row.contains("targets") && row.at("targets").is_array() &&
                        !row.at("targets").empty() && row.at("targets").size() <= 64,
                    "morph.targets");
        }
        Require(attrs.contains("POSITION"), "attribute.position");
        Require(attrs.contains("NORMAL"), "attribute.normal");
        Require(attrs.contains("TEXCOORD_0"), "attribute.texcoord");
        Require(row.contains("indices"), "primitive.indexed");
        const auto& positions = Get(attrs.at("POSITION"), 3, {5126});
        const auto& normals = Get(attrs.at("NORMAL"), 3, {5126});
        const auto& uv = Get(attrs.at("TEXCOORD_0"), 2, {5126});
        const auto& indices = Get(row.at("indices"), 1, {5121, 5123, 5125});
        const auto n = positions.count;
        const auto lanes = 8u + (skin ? 8u : 0u) + (attrs.contains("COLOR_0") ? 4u : 0u) +
                           (attrs.contains("_GROWTH_ORDER") ? 1u : 0u);
        const auto work = n * lanes + indices.count;
        Require(work <= remaining, "piece.limit");
        remaining -= work;
        Draw draw;
        Floats(positions, draw.positions, n);
        Floats(normals, draw.normals, n);
        Floats(uv, draw.uv, n);
        Require(!indices.normalized, "accessor.format");
        Require(indices.count % 3 == 0, "index.count");
        for (std::size_t i = 0; i < indices.count; ++i) {
            auto index = indices.UInt(i, 0);
            if (index >= n)
                throw Refusal{"index.range", {{"vertex", i}}};
            draw.indices.push_back(index);
        }
        for (const auto& [name, unused] : attrs.items())
            if (name.starts_with("JOINTS_") || name.starts_with("WEIGHTS_"))
                Require(name == "JOINTS_0" || name == "WEIGHTS_0", "skin.extra_influence_set");
        if (skin) {
            Require(attrs.contains("JOINTS_0") && attrs.contains("WEIGHTS_0"),
                    "geometry.mixed_static_skinned");
            const auto& j = Get(attrs.at("JOINTS_0"), 4, {5121, 5123});
            const auto& w = Get(attrs.at("WEIGHTS_0"), 4, {5121, 5123, 5126});
            Require(j.count == n && w.count == n, "attribute.count");
            Require(!j.normalized, "skin.joint_format");
            Require(w.normalized == (w.component != 5126), "skin.weight_format");
            for (std::size_t i = 0; i < n; ++i) {
                double sum = 0;
                for (std::size_t lane = 0; lane < 4; ++lane) {
                    const auto joint = j.UInt(i, lane);
                    const auto weight = w.Float(i, lane);
                    if (joint >= jointCount)
                        throw Refusal{"skin.joint_range", {{"vertex", i}}};
                    if (weight < 0 || !std::isfinite(weight))
                        throw Refusal{"skin.weights_invalid", {{"vertex", i}}};
                    sum += w.component == 5126
                               ? double(weight)
                               : double(w.UInt(i, lane)) / (w.size == 1 ? 255. : 65535.);
                    draw.weights.push_back(weight);
                    draw.joints.push_back(joint);
                }
                if (std::abs(sum - 1) > 0.0001)
                    throw Refusal{"skin.weights_normalized", {{"vertex", i}}};
            }
        }
        if (attrs.contains("COLOR_0")) {
            const auto& mask = Get(attrs.at("COLOR_0"), 4, {5121});
            Require(mask.normalized && mask.count == n, "mask.format");
            for (std::size_t i = 0; i < n; ++i)
                for (std::size_t lane = 0; lane < 4; ++lane)
                    draw.mask.push_back(mask.Float(i, lane));
        }
        if (attrs.contains("_GROWTH_ORDER")) {
            Floats(Get(attrs.at("_GROWTH_ORDER"), 1, {5126}), draw.growthOrder, n);
            for (std::size_t vertex = 0; vertex < n; ++vertex) {
                if (!Authoring::ValidGrowthOrder(draw.growthOrder[vertex])) {
                    throw Refusal{"plant.order_range", {{"vertex", vertex}}};
                }
            }
        }
        if (morph)
            for (const auto& target : row.at("targets")) {
                Require(target.is_object() && !target.empty(), "morph.delta");
                for (const auto& [name, index] : target.items()) {
                    Require(name == "POSITION" || name == "NORMAL", "morph.delta");
                    const auto& delta = Get(index, 3, {5126});
                    Require(delta.count == n && !delta.normalized, "morph.delta");
                    std::vector<float> check;
                    Floats(delta, check, n);
                }
            }
        return draw;
    }

private:
    std::vector<Stream> streams;
    std::size_t remaining = 67108864;
};

void Skin(const Json& doc, const Decoder& decoder) {
    const auto& skin = doc.at("skins").at(0);
    const auto& joints = skin.at("joints");
    Require(joints.is_array() && !joints.empty(), "skin.joints");
    Require(joints.size() <= 128, "skin.joint_limit");
    const auto& nodes = doc.at("nodes");
    std::set<std::string> names;
    for (const auto& node : joints) {
        auto index = Number(node, "skin.joint_node");
        Require(index < nodes.size(), "skin.joint_node");
        auto name = nodes.at(index).value("name", "");
        Require(name.find_first_not_of(" \t\r\n") != std::string::npos && names.insert(name).second,
                "skin.joint_name");
    }
    if (skin.contains("inverseBindMatrices")) {
        const auto& ibm = decoder.Get(skin.at("inverseBindMatrices"), 16, {5126});
        Require(!ibm.normalized && ibm.count == joints.size(), "skin.inverse_bind");
        std::vector<float> check;
        decoder.Floats(ibm, check, joints.size());
    }
    std::set<std::size_t> bound;
    for (const auto& node : nodes)
        if (node.contains("mesh")) {
            Require(node.contains("skin") && Number(node.at("skin"), "skin.mesh_binding") == 0,
                    "skin.mesh_binding");
            bound.insert(Number(node.at("mesh"), "skin.mesh_binding"));
        }
    for (std::size_t i = 0; i < doc.at("meshes").size(); ++i)
        Require(bound.contains(i), "skin.mesh_binding");
}

void Animations(const Json& doc, bool skinned) {
    std::set<std::string> names;
    std::set<std::size_t> joints;
    if (skinned)
        for (const auto& node : doc.at("skins").at(0).at("joints"))
            joints.insert(Number(node, "skin.joint_node"));
    for (const auto& clip : doc.value("animations", Json::array())) {
        Require(clip.is_object(), "animation.invalid");
        const auto name = clip.value("name", "");
        Require(!name.empty() &&
                    name.find_first_not_of(
                        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
                        std::string::npos &&
                    names.insert(name).second,
                "animation.name");
        Require(clip.contains("channels") && clip.at("channels").is_array() &&
                    !clip.at("channels").empty(),
                "animation.empty");
        for (const auto& channel : clip.at("channels")) {
            Require(channel.is_object() && channel.contains("target") &&
                        channel.at("target").is_object(),
                    "animation.path");
            const auto& target = channel.at("target");
            const auto path = target.value("path", "");
            Require(path == "translation" || path == "rotation" || path == "scale",
                    "animation.path");
            if (skinned)
                Require(target.contains("node") &&
                            joints.contains(Number(target.at("node"), "animation.target")),
                        "animation.target");
        }
        Require(skinned, "animation.static");
    }
}

template<class T>
void Append(std::vector<std::uint8_t>& data, const std::vector<T>& values) {
    for (auto v : values) {
        const auto word = std::bit_cast<std::uint32_t>(v);
        for (unsigned int i = 0; i < 32; i += 8)
            data.push_back(static_cast<std::uint8_t>(word >> i));
    }
}
} // namespace

Piece LoadPiece(Bytes input, bool morph) try {
    Require(input.size() <= 268435456, "file.limit");
    Piece piece;
    auto& doc = piece.document;
    auto bytes = ParseGlb(input, doc);
    Require(doc.at("nodes").is_array() && doc.at("nodes").size() <= 4096, "node.limit");
    Decoder decoder(doc, bytes);
    const auto& meshes = doc.at("meshes");
    Require(meshes.is_array() && !meshes.empty(), "mesh.missing");
    const auto skins = doc.value("skins", Json::array());
    bool skin = !skins.empty();
    for (const auto& mesh : meshes) {
        Require(mesh.contains("primitives") && mesh.at("primitives").is_array() &&
                    !mesh.at("primitives").empty(),
                "primitive.missing");
        for (const auto& row : mesh.at("primitives"))
            for (const auto& [name, unused] : row.at("attributes").items())
                skin |= name.starts_with("JOINTS_") || name.starts_with("WEIGHTS_");
    }
    if (morph)
        Require(!skin && doc.value("animations", Json::array()).empty() && meshes.size() == 1 &&
                    meshes.at(0).at("primitives").size() == 1,
                "morph.profile");
    if (skin)
        Require(skins.is_array() && skins.size() == 1, "skin.count");
    const auto count = skin ? skins.at(0).at("joints").size() : 0;
    for (const auto& mesh : meshes) {
        auto& draws = piece.meshes.emplace_back();
        for (const auto& row : mesh.at("primitives"))
            draws.push_back(decoder.Primitive(row, skin, morph, count));
    }
    if (skin)
        Skin(doc, decoder);
    Animations(doc, skin);
    if (morph) {
        Require(CompileStaticMorph(input, piece.lmor), "morph.profile");
        std::shared_ptr<const luminumbra::animation::MorphMeshAsset> decoded;
        Require(luminumbra::animation::DecodeMorphMeshAsset(piece.lmor, decoded), "morph.profile");
        std::vector<float> weights(decoded->Data().targets.size());
        for (auto& weight : weights) {
            weight = 1;
            luminumbra::animation::MorphFrame frame;
            Require(luminumbra::animation::EvaluateMorphMesh(
                        decoded, weights, luminumbra::animation::kMorphIdentity, frame),
                    "morph.endpoint");
            piece.targetBounds.push_back({frame.bounds_min, frame.bounds_max});
            weight = 0;
        }
    }
    return piece;
} catch (const Json::exception&) {
    throw Refusal{"glb.invalid", Json::object()};
}

Json Piece::Readback() const {
    Json readback = Json::array();
    for (const auto& mesh : meshes) {
        Json draws = Json::array();
        for (const auto& draw : mesh) {
            std::vector<std::uint8_t> data;
            Append(data, draw.positions);
            Append(data, draw.normals);
            Append(data, draw.uv);
            Append(data, draw.indices);
            Append(data, draw.joints);
            Append(data, draw.weights);
            Append(data, draw.mask);
            Append(data, draw.growthOrder);
            std::array<float, 3> lo{}, hi{};
            std::copy_n(draw.positions.begin(), 3, lo.begin());
            hi = lo;
            for (std::size_t i = 0; i < draw.positions.size(); ++i) {
                lo[i % 3] = std::min(lo[i % 3], draw.positions[i]);
                hi[i % 3] = std::max(hi[i % 3], draw.positions[i]);
            }
            draws.push_back({{"vertices", draw.positions.size() / 3},
                             {"triangles", draw.indices.size() / 3},
                             {"bounds", {lo, hi}},
                             {"sha256", Sha256(data)}});
        }
        readback.push_back(std::move(draws));
    }
    Json result{{"document", document}, {"draws", std::move(readback)}};
    if (!lmor.empty()) {
        result["lmor_sha256"] = Sha256(lmor);
        result["target_bounds"] = targetBounds;
    }
    return result;
}
} // namespace Luminumbra::Kit
