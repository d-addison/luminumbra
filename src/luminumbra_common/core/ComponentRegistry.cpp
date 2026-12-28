#include "ComponentRegistry.h"

#include "AuthorityContributor.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <utility>

namespace Luminumbra {
namespace {

constexpr std::string_view kMagic = "CMP1";
constexpr std::uint16_t kFormatVersion = 1;
constexpr std::size_t kHeaderBytes = 4 + 2 + 4;
constexpr std::size_t kTrailerBytes = 8;
constexpr std::size_t kBlockBytes = 2 + 4 + 1 + 4;
constexpr std::size_t kRecordBytes = 8 + 4;

std::uint64_t Checksum(std::string_view bytes) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char value : bytes) {
        hash ^= static_cast<std::uint8_t>(value);
        hash *= 1099511628211ull;
    }
    return hash;
}

void Put(std::string& out, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        out.push_back(static_cast<char>((value >> (8u * i)) & 0xffu));
}

// Reads past the end leave the reader failed instead of touching memory.
struct Reader {
    std::string_view bytes;
    bool ok = true;

    std::string_view text(std::size_t size) {
        if (size > bytes.size()) {
            ok = false;
            bytes = {};
            return {};
        }
        const auto result = bytes.substr(0, size);
        bytes.remove_prefix(size);
        return result;
    }
    std::uint64_t number(unsigned width) {
        std::uint64_t value = 0;
        unsigned shift = 0;
        for (const char byte : text(width)) {
            value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(byte)) << shift;
            shift += 8;
        }
        return value;
    }
};

bool ValidId(std::string_view id) {
    return id.size() <= ComponentCodec::kMaxIdBytes && authority_detail::ValidContributorId(id);
}

bool ValidCodec(const ComponentCodec& codec) {
    return ValidId(codec.id) && codec.version != 0 && codec.encode && codec.decode &&
           (codec.validate != nullptr) != (codec.validate_with_state != nullptr) &&
           (codec.upgrade != nullptr) == (codec.previous_version != 0) &&
           codec.previous_version < codec.version;
}

bool Validate(const ComponentCodec& codec,
              std::span<const ComponentRecord> records,
              std::string& reason) {
    return codec.validate ? codec.validate(records, reason)
                          : codec.validate_with_state(codec.state, records, reason);
}

} // namespace

ComponentResult ComponentRegistry::Add(std::span<const ComponentCodec> codecs) {
    if (!std::ranges::all_of(codecs, ValidCodec))
        return ComponentResult::Invalid;
    if (codecs.size() > kMaxComponents - m_codecs.size())
        return ComponentResult::LimitExceeded;
    auto candidate = m_codecs;
    candidate.insert(candidate.end(), codecs.begin(), codecs.end());
    std::ranges::sort(candidate, {}, &ComponentCodec::id);
    if (std::ranges::adjacent_find(candidate, {}, &ComponentCodec::id) != candidate.end())
        return ComponentResult::Duplicate;
    std::size_t room = kMaxBytes;
    for (const auto& codec : candidate) {
        if (codec.max_record_bytes == 0)
            continue;
        if (room < kEnvelopeBytes || codec.max_record_bytes > room - kEnvelopeBytes)
            return ComponentResult::LimitExceeded;
        room -= kEnvelopeBytes + codec.max_record_bytes;
    }
    auto leases = m_leases;
    for (const auto& codec : codecs)
        leases.emplace(codec.id, std::make_shared<const int>(0));
    m_codecs = std::move(candidate);
    m_leases = std::move(leases);
    return ComponentResult::Ok;
}

std::size_t ComponentRegistry::max_saved_bytes() const noexcept {
    std::size_t bytes = 0;
    for (const auto& codec : m_codecs) {
        if (codec.max_record_bytes != 0)
            bytes += kEnvelopeBytes + codec.max_record_bytes;
    }
    return bytes;
}

const ComponentCodec* ComponentRegistry::FirstUnsized() const noexcept {
    const auto found =
        std::ranges::find(m_codecs, std::size_t{0}, &ComponentCodec::max_record_bytes);
    return found == m_codecs.end() ? nullptr : &*found;
}

void ComponentRegistry::Remove(std::string_view id) {
    std::erase_if(m_codecs, [&](const ComponentCodec& codec) { return codec.id == id; });
    if (const auto found = m_leases.find(id); found != m_leases.end())
        m_leases.erase(found);
}

bool ComponentRegistry::InUse(std::string_view id) const noexcept {
    const auto found = m_leases.find(id);
    return found != m_leases.end() && found->second.use_count() > 1;
}

const ComponentCodec* ComponentRegistry::Find(std::string_view id) const noexcept {
    const auto found = std::ranges::lower_bound(
        m_codecs, id, {}, [](const ComponentCodec& codec) { return std::string_view(codec.id); });
    return found != m_codecs.end() && found->id == id ? &*found : nullptr;
}

std::string ComponentRegistry::Schema(ComponentScope scope) const {
    std::string result;
    for (const auto& codec : m_codecs) {
        if (codec.required || scope == ComponentScope::All)
            result += codec.id + "@" + std::to_string(codec.version) +
                      (codec.required ? " required\n" : " optional\n");
    }
    return result;
}

bool ComponentRegistry::Encode(const entt::registry& entities,
                               ComponentScope scope,
                               std::string& bytes,
                               std::string& error) const {
    std::vector<ComponentBlock> blocks;
    std::size_t total = kHeaderBytes + kTrailerBytes;
    for (const auto& codec : m_codecs) {
        if (scope == ComponentScope::Required && !codec.required)
            continue;
        ComponentBlock block{codec.id, codec.version, codec.required, {}};
        const auto refuse = [&](const char* reason) {
            error = "component '" + codec.id + "' " + reason;
            return false;
        };
        if (!codec.encode(codec.state, entities, block.records))
            return refuse("could not be encoded");
        if (block.records.empty())
            continue;
        if (block.records.size() > ComponentCodec::kMaxRecords)
            return refuse("has too many records");
        std::ranges::sort(block.records, {}, &ComponentRecord::entity);
        if (block.records.front().entity == 0 ||
            std::ranges::adjacent_find(block.records, {}, &ComponentRecord::entity) !=
                block.records.end())
            return refuse("has a missing or repeated entity identity");
        total += kBlockBytes + codec.id.size();
        for (const auto& record : block.records) {
            if (record.bytes.size() > ComponentCodec::kMaxRecordBytes)
                return refuse("has an oversized record");
            total += kRecordBytes + record.bytes.size();
        }
        if (total > kMaxBytes)
            return refuse("exceeds the byte limit for all components");
        std::string reason;
        if (!Validate(codec, block.records, reason))
            return refuse("could not be restored from its own records");
        blocks.push_back(std::move(block));
    }
    bytes = EncodeComponentBlocks(blocks);
    return true;
}

bool ComponentRegistry::Admit(std::vector<ComponentBlock>& blocks,
                              std::string& error,
                              bool saved) const {
    std::vector<bool> known;
    known.reserve(blocks.size());
    for (auto& block : blocks) {
        const auto* codec = Find(block.id);
        if (saved && codec && codec->upgrade && codec->previous_version != 0 &&
            block.version == codec->previous_version) {
            std::string reason;
            if (!codec->upgrade(block.records, reason)) {
                error = "component '" + block.id + "' was refused";
                if (!reason.empty())
                    error += ": " + reason;
                return false;
            }
            block.version = codec->version;
        }
        const bool usable = codec && codec->version == block.version;
        if (!usable && (block.required || (codec && codec->required))) {
            error = "required component '" + block.id + "' version " +
                    std::to_string(block.version) +
                    (codec ? " does not match version " + std::to_string(codec->version)
                           : std::string(" is not registered"));
            return false;
        }
        std::string reason;
        if (usable && !Validate(*codec, block.records, reason)) {
            error = "component '" + block.id + "' was refused";
            if (!reason.empty())
                error += ": " + reason;
            return false;
        }
        known.push_back(usable);
    }
    std::size_t index = 0;
    std::erase_if(blocks, [&](const ComponentBlock&) { return !known[index++]; });
    return true;
}

void ComponentRegistry::Restore(entt::registry& entities,
                                std::span<const ComponentBlock> blocks,
                                ComponentScope scope) const noexcept {
    for (const auto& codec : m_codecs) {
        if (scope == ComponentScope::Required && !codec.required)
            continue;
        const auto block = std::ranges::find(blocks, codec.id, &ComponentBlock::id);
        codec.decode(codec.state,
                     entities,
                     block == blocks.end() ? std::span<const ComponentRecord>{}
                                           : std::span<const ComponentRecord>(block->records));
    }
}

void ComponentRegistry::Forget(std::uint64_t entity) const noexcept {
    for (const auto& codec : m_codecs) {
        if (codec.forget)
            codec.forget(codec.state, entity);
    }
}

std::string EncodeComponentBlocks(std::span<const ComponentBlock> blocks) {
    const auto count = std::ranges::count_if(
        blocks, [](const ComponentBlock& block) { return !block.records.empty(); });
    std::string out;
    if (count == 0)
        return out;
    out.append(kMagic);
    Put(out, kFormatVersion, 2);
    Put(out, static_cast<std::uint64_t>(count), 4);
    for (const auto& block : blocks) {
        if (block.records.empty())
            continue;
        Put(out, block.id.size(), 2);
        out.append(block.id);
        Put(out, block.version, 4);
        Put(out, block.required ? 1u : 0u, 1);
        Put(out, block.records.size(), 4);
        for (const auto& record : block.records) {
            Put(out, record.entity, 8);
            Put(out, record.bytes.size(), 4);
            out.append(record.bytes);
        }
    }
    Put(out, Checksum(out), 8);
    return out;
}

bool DecodeComponentBlocks(std::string_view bytes,
                           std::vector<ComponentBlock>& out,
                           std::string& error) {
    const auto refuse = [&](const char* reason) {
        error = reason;
        return false;
    };
    if (bytes.empty()) {
        out.clear();
        return true;
    }
    if (bytes.size() < kHeaderBytes + kTrailerBytes)
        return refuse("truncated header");
    if (bytes.size() > ComponentRegistry::kMaxBytes)
        return refuse("exceeds byte cap");
    if (!bytes.starts_with(kMagic))
        return refuse("invalid magic");
    Reader trailer{bytes.substr(bytes.size() - kTrailerBytes)};
    Reader input{bytes.substr(0, bytes.size() - kTrailerBytes)};
    const auto computed = Checksum(input.bytes);
    input.text(kMagic.size());
    if (input.number(2) != kFormatVersion)
        return refuse("unsupported format version");
    if (trailer.number(8) != computed)
        return refuse("checksum mismatch");
    const auto count = input.number(4);
    if (count == 0 || count > ComponentRegistry::kMaxComponents)
        return refuse("invalid component count");
    std::vector<ComponentBlock> parsed;
    parsed.reserve(count);
    for (std::uint64_t i = 0; i < count; ++i) {
        ComponentBlock block;
        block.id = input.text(input.number(2));
        block.version = static_cast<std::uint32_t>(input.number(4));
        const auto required = input.number(1);
        block.required = required != 0;
        const auto records = input.number(4);
        if (!input.ok || required > 1 || block.version == 0 || !ValidId(block.id) ||
            (!parsed.empty() && block.id <= parsed.back().id))
            return refuse("invalid or unsorted component");
        // Bounds the allocation by the bytes that are really there.
        if (records == 0 || records > ComponentCodec::kMaxRecords ||
            records > input.bytes.size() / kRecordBytes)
            return refuse("invalid record count");
        block.records.reserve(records);
        std::uint64_t previous = 0;
        for (std::uint64_t r = 0; r < records; ++r) {
            const auto entity = input.number(8);
            const auto size = input.number(4);
            if (!input.ok || entity <= previous || size > ComponentCodec::kMaxRecordBytes)
                return refuse("invalid or unsorted record");
            const auto value = input.text(size);
            if (!input.ok)
                return refuse("truncated record");
            block.records.push_back({entity, std::string(value)});
            previous = entity;
        }
        parsed.push_back(std::move(block));
    }
    if (!input.bytes.empty())
        return refuse("trailing bytes");
    out = std::move(parsed);
    return true;
}

} // namespace Luminumbra
