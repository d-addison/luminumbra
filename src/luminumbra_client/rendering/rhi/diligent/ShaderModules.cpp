#include "ShaderModules.h"

#include "../../ProgramBinaryCache.h"

#include <bit>
#include <cstring>
#include <fstream>
#include <iterator>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
constexpr std::string_view magic = "LUMVKM01";
constexpr std::uint32_t spirv_magic = 0x07230203;
constexpr std::size_t digest_bytes = 32;
static_assert(std::endian::native == std::endian::little, "the file holds little-endian words");

void put(std::string& out, std::uint32_t value) {
    out.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

void put(std::string& out, const ShaderModules::Key& key) {
    out.append(reinterpret_cast<const char*>(key.data()), key.size());
}

// Takes from the front. Fails instead of reading past the end.
struct Reader {
    std::string_view rest;

    bool take(void* to, std::size_t bytes) {
        if (rest.size() < bytes)
            return false;
        if (bytes)
            std::memcpy(to, rest.data(), bytes);
        rest.remove_prefix(bytes);
        return true;
    }
    bool take(std::uint32_t& value) {
        return take(&value, sizeof(value));
    }
};

bool take_module(Reader& reader, ShaderModules::Key& key, ShaderModule& module) {
    std::uint32_t stage = 0, name = 0, words = 0;
    if (!reader.take(stage) || stage < 1 || stage > 3 || !reader.take(key.data(), key.size()) ||
        !reader.take(name) || name > reader.rest.size())
        return false;
    module.stage = static_cast<ModuleStage>(stage);
    module.program.resize(name);
    if (!reader.take(module.program.data(), name) || !reader.take(words) || !words ||
        words > reader.rest.size() / sizeof(std::uint32_t))
        return false;
    module.words.resize(words);
    return reader.take(module.words.data(), words * sizeof(std::uint32_t)) &&
           module.words.front() == spirv_magic;
}
} // namespace

ShaderModules::Key ShaderModules::key(ModuleStage stage, std::string_view text) {
    std::string input;
    input.reserve(text.size() + sizeof(std::uint32_t));
    put(input, static_cast<std::uint32_t>(stage));
    input += text;
    return ProgramBinaryCache::Sha256(input);
}

bool ShaderModules::add(const Key& key, ShaderModule module) {
    return modules_.try_emplace(key, std::move(module)).second;
}

const ShaderModule* ShaderModules::find(const Key& key) const {
    const auto found = modules_.find(key);
    return found == modules_.end() ? nullptr : &found->second;
}

std::string ShaderModules::encode() const {
    std::string out(magic);
    put(out, static_cast<std::uint32_t>(modules_.size()));
    for (const auto& [key, module] : modules_) {
        put(out, static_cast<std::uint32_t>(module.stage));
        put(out, key);
        put(out, static_cast<std::uint32_t>(module.program.size()));
        out += module.program;
        put(out, static_cast<std::uint32_t>(module.words.size()));
        out.append(reinterpret_cast<const char*>(module.words.data()),
                   module.words.size() * sizeof(std::uint32_t));
    }
    put(out, ProgramBinaryCache::Sha256(out));
    return out;
}

std::optional<ShaderModules> ShaderModules::decode(std::string_view bytes, std::string& error) {
    if (!bytes.starts_with(magic) || bytes.size() < magic.size() + digest_bytes) {
        error = "not a module file of this version";
        return {};
    }
    const auto body = bytes.substr(0, bytes.size() - digest_bytes);
    const auto digest = ProgramBinaryCache::Sha256(body);
    if (std::memcmp(digest.data(), bytes.data() + body.size(), digest_bytes) != 0) {
        error = "the module file is damaged";
        return {};
    }
    Reader reader{body.substr(magic.size())};
    std::uint32_t count = 0;
    bool good = reader.take(count);
    ShaderModules result;
    for (std::uint32_t i = 0; good && i < count; ++i) {
        Key key{};
        ShaderModule module;
        good = take_module(reader, key, module) && result.add(key, std::move(module));
    }
    if (!good || !reader.rest.empty()) {
        error = "the module file has a bad entry";
        return {};
    }
    return result;
}

std::optional<ShaderModules> ShaderModules::load(const std::filesystem::path& path,
                                                 std::string& error) {
    // It lies beside the program, not among the content that a capture watches.
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "there is no module file";
        return {};
    }
    const std::string bytes((std::istreambuf_iterator<char>(file)), {});
    return decode(bytes, error);
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
