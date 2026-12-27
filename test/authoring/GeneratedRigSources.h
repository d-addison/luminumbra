#pragma once

#include "GeneratedBodyRigs.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Luminumbra::BodyKitFixture {

struct GltfClip {
    std::string name;
    std::vector<float> times, translation, rotation;
};

template<typename T>
std::pair<size_t, size_t> Append(std::vector<unsigned char>& buffer, const std::vector<T>& values) {
    while (buffer.size() % 4)
        buffer.push_back(0);
    const size_t offset = buffer.size();
    buffer.resize(offset + values.size() * sizeof(T));
    std::memcpy(buffer.data() + offset, values.data(), values.size() * sizeof(T));
    return {offset, values.size() * sizeof(T)};
}

inline std::string Base64(const std::vector<unsigned char>& bytes) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t b0 = bytes[i], b1 = i + 1 < bytes.size() ? bytes[i + 1] : 0,
                       b2 = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += i + 1 < bytes.size() ? kAlphabet[(v >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? kAlphabet[v & 63] : '=';
    }
    return out;
}

// Node 2 of every generated plan is the root role ("hips" for the biped).
inline void WriteRig(const std::filesystem::path& path,
                     const TestRigs::Generated& g,
                     const std::vector<GltfClip>& clips) {
    std::vector<unsigned char> buffer;
    std::vector<std::pair<size_t, size_t>> views;
    views.push_back(Append(buffer, std::vector<float>{0, 0, 0, 1, 0, 0, 0, 1, 0}));
    views.push_back(Append(buffer, std::vector<float>{0, 0, 1, 0, 0, 1, 0, 0, 1}));
    views.push_back(Append(buffer, std::vector<float>{0, 0, 1, 0, 0, 1}));
    views.push_back(Append(buffer, std::vector<uint8_t>{0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0}));
    views.push_back(Append(buffer, std::vector<float>{1, 0, 0, 0, 0.5f, 0.5f, 0, 0, 1, 0, 0, 0}));
    views.push_back(Append(buffer, std::vector<uint16_t>{0, 1, 2}));
    views.push_back(Append(buffer, g.inverseBind));
    std::ostringstream accessors, animations;
    accessors
        << R"({"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},)"
        << R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},)"
        << R"({"bufferView":2,"componentType":5126,"count":3,"type":"VEC2"},)"
        << R"({"bufferView":3,"componentType":5121,"count":3,"type":"VEC4"},)"
        << R"({"bufferView":4,"componentType":5126,"count":3,"type":"VEC4"},)"
        << R"({"bufferView":5,"componentType":5123,"count":3,"type":"SCALAR"},)"
        << R"({"bufferView":6,"componentType":5126,"count":)" << g.inverseBind.size() / 16
        << R"(,"type":"MAT4"})";
    size_t accessor = 7;
    for (size_t c = 0; c < clips.size(); ++c) {
        const auto& clip = clips[c];
        const size_t times = accessor++;
        views.push_back(Append(buffer, clip.times));
        accessors << ",{\"bufferView\":" << views.size() - 1
                  << ",\"componentType\":5126,\"type\":\"SCALAR\",\"count\":" << clip.times.size()
                  << "}";
        std::ostringstream samplers, channels;
        size_t sampler = 0;
        for (const auto& [values, kind, type] :
             {std::tuple{&clip.translation, "translation", "VEC3"},
              std::tuple{&clip.rotation, "rotation", "VEC4"}}) {
            if (values->empty())
                continue;
            views.push_back(Append(buffer, *values));
            accessors << ",{\"bufferView\":" << views.size() - 1
                      << ",\"componentType\":5126,\"type\":\"" << type
                      << "\",\"count\":" << clip.times.size() << "}";
            samplers << (sampler ? "," : "") << "{\"input\":" << times
                     << ",\"output\":" << accessor++ << ",\"interpolation\":\"LINEAR\"}";
            channels << (sampler ? "," : "") << "{\"sampler\":" << sampler
                     << ",\"target\":{\"node\":2,\"path\":\"" << kind << "\"}}";
            ++sampler;
        }
        animations << (c ? "," : "") << "{\"name\":\"" << clip.name << "\",\"samplers\":["
                   << samplers.str() << "],\"channels\":[" << channels.str() << "]}";
    }
    std::ostringstream gltf;
    gltf << R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":)" << buffer.size()
         << R"(,"uri":"data:application/octet-stream;base64,)" << Base64(buffer)
         << R"("}],"bufferViews":[)";
    for (size_t i = 0; i < views.size(); ++i)
        gltf << (i ? "," : "") << "{\"buffer\":0,\"byteOffset\":" << views[i].first
             << ",\"byteLength\":" << views[i].second << "}";
    gltf
        << "],\"accessors\":[" << accessors.str() << "],"
        << R"("meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2,"JOINTS_0":3,"WEIGHTS_0":4},"indices":5}]}],)"
        << "\"skins\":[{\"joints\":" << g.skinJoints << ",\"inverseBindMatrices\":6}],"
        << "\"animations\":[" << animations.str() << "],\"nodes\":" << g.nodes
        << ",\"scenes\":[{\"nodes\":" << g.sceneNodes << "}],\"scene\":0}";
    std::ofstream(path, std::ios::binary) << gltf.str();
}

// Ten degrees of hip rotation over a second, under a rotated armature.
inline void WriteAnimatedBiped(const std::filesystem::path& dir,
                               const std::vector<std::string>& clips) {
    const auto g = TestRigs::GenerateBiped();
    std::vector<GltfClip> written;
    written.reserve(clips.size());
    for (const auto& name : clips)
        written.push_back({name, {0, 1}, {}, {0, 0, 0, 1, 0, 0.0871557f, 0, 0.9961947f}});
    WriteRig(dir / "rig.gltf", g, written);
    std::ofstream(dir / "rig.body_rig_source.json", std::ios::binary)
        << g.authored.substr(0, g.authored.size() - 1)
        << R"(,"root_paths":[{"action_path":2,"loop":false,"knots":[[0,0,0,0,0],[2,0,0,120,0]]}]})";
}

} // namespace Luminumbra::BodyKitFixture
