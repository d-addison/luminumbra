#pragma once

// Entity components that a session module adds to saves, checkpoints and replication.
// This C++ contract is not a dynamic-library ABI.

#include <cstddef>
#include <cstdint>
#include <entt/entity/fwd.hpp>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra {

// One entity's component value. The entity is a stable identity
// (SimulationIdentityComponent::id or CreatureRegionComponent::persistent_id), never an
// entt handle, and is never zero.
struct ComponentRecord {
    std::uint64_t entity = 0;
    std::string bytes;
    bool operator==(const ComponentRecord&) const = default;
};

struct ComponentCodec {
    static constexpr std::size_t kMaxIdBytes = 128;
    static constexpr std::size_t kMaxRecordBytes = 64u * 1024u;
    static constexpr std::size_t kMaxRecords = 65536;

    // Permanent and unique in the session: [a-z0-9_.:-], at most kMaxIdBytes. Saves name it.
    std::string id;
    // Changes whenever the bytes change meaning. Zero is refused at registration.
    std::uint32_t version = 0;
    // A required component is simulation authority: it takes part in the world hash, and
    // its bytes are refused where this id and version are not registered. An optional one is
    // saved but not hashed, and is dropped where it is unknown.
    bool required = true;
    // Must outlive the registration.
    void* state = nullptr;
    // Writes one record per entity that has the component, in any order. Equal state must
    // give equal bytes. A creature stays in the registry while its region sleeps.
    bool (*encode)(const void*, const entt::registry&, std::vector<ComponentRecord>&) = nullptr;
    // Checks untrusted records, sorted by entity, before anything is restored. Can run on
    // another thread, so it gets no state. Say why in the string on refusal.
    bool (*validate)(std::span<const ComponentRecord>, std::string&) = nullptr;
    // Replaces every value of this component with records that validate accepted. No records
    // means that no entity has it. Runs after the entities exist; ignore an identity that is
    // not in the world.
    void (*decode)(void*, entt::registry&, std::span<const ComponentRecord>) noexcept = nullptr;
    // For a codec whose rules are data: set this in place of validate, never both. It gets
    // `state`, and can run on another thread while the values change, so it must only read
    // what never changes there.
    bool (*validate_with_state)(const void*,
                                std::span<const ComponentRecord>,
                                std::string&) = nullptr;
    // For values kept outside the registry, by identity: drops the value of an entity that is
    // gone for good. Called on the simulation thread for every such entity, with or without a
    // value, while the entity is being destroyed. It must not touch the entity registry.
    void (*forget)(void*, std::uint64_t entity) noexcept = nullptr;
    // For a saved world only: the one earlier version that is still read, and the conversion
    // of its records into the current layout. It runs before `version` is compared, writes
    // records that `validate` then checks as any other, and refuses what the earlier layout
    // would have refused. Live peers never use it: they must agree on `version` exactly.
    std::uint32_t previous_version = 0;
    bool (*upgrade)(std::vector<ComponentRecord>&, std::string&) = nullptr;
    // The most that all its records together can need: the bytes of each, and
    // kRecordOverheadBytes for each. The codec must keep to it. Zero means not stated, which
    // a session with script packages refuses, because it could not promise that it can save.
    std::size_t max_record_bytes = 0;
    static constexpr std::size_t kRecordOverheadBytes = 12;
    bool operator==(const ComponentCodec&) const = default;
};

// The records of one component, without a codec.
struct ComponentBlock {
    std::string id;
    std::uint32_t version = 0;
    bool required = false;
    std::vector<ComponentRecord> records;
    bool operator==(const ComponentBlock&) const = default;
};

enum class ComponentResult {
    Ok,
    Invalid,
    Duplicate,
    LimitExceeded
};

enum class ComponentScope {
    All,
    Required, // what the world hash and replication cover
};

// The registered codecs, ascending by id. Copies are cheap enough to hand to a worker.
class ComponentRegistry {
public:
    static constexpr std::size_t kMaxComponents = 256;
    // For the encoded values of all components together.
    static constexpr std::size_t kMaxBytes = 8u * 1024u * 1024u;
    // At least what a save adds around the records of one component.
    static constexpr std::size_t kEnvelopeBytes = 256;

    // All or nothing: a refused codec leaves the registry as it was. LimitExceeded if the
    // stated sizes of all components together go over kMaxBytes.
    [[nodiscard]] ComponentResult Add(std::span<const ComponentCodec> codecs);
    void Remove(std::string_view id);
    // Whether a copy of this registry still holds the codec. A save or a world preparation
    // can call it from a worker then, so its module must stay loaded.
    [[nodiscard]] bool InUse(std::string_view id) const noexcept;
    bool operator==(const ComponentRegistry&) const = default;
    [[nodiscard]] bool empty() const noexcept {
        return m_codecs.empty();
    }
    [[nodiscard]] const std::vector<ComponentCodec>& codecs() const noexcept {
        return m_codecs;
    }
    // The most that a save can need for the components that state max_record_bytes.
    [[nodiscard]] std::size_t max_saved_bytes() const noexcept;
    // The first component that does not state it, or nullptr.
    [[nodiscard]] const ComponentCodec* FirstUnsized() const noexcept;
    // Sorted "id@version" and whether it is required, for peers that must agree before
    // they exchange bytes. Empty when nothing in the scope is registered.
    [[nodiscard]] std::string Schema(ComponentScope scope = ComponentScope::All) const;

    // Canonical bytes of the current values, or nothing when no entity has a component.
    // Refuses a value that its own codec could not restore.
    [[nodiscard]] bool Encode(const entt::registry& entities,
                              ComponentScope scope,
                              std::string& bytes,
                              std::string& error) const;
    // Decides whether these blocks can be restored here and removes unknown optional ones.
    // Refuses an unknown or incompatible required component and any record that its codec
    // rejects. Reads no live state.
    // `saved` lets a block of the previous version of a codec that can convert it become one
    // of the current version. Only a world read from disk passes it.
    [[nodiscard]] bool
    Admit(std::vector<ComponentBlock>& blocks, std::string& error, bool saved = false) const;
    // Restores admitted blocks and clears every registered component that has none.
    void Restore(entt::registry& entities,
                 std::span<const ComponentBlock> blocks,
                 ComponentScope scope = ComponentScope::All) const noexcept;
    // Tells every codec that asked that this identity is gone for good.
    void Forget(std::uint64_t entity) const noexcept;

private:
    [[nodiscard]] const ComponentCodec* Find(std::string_view id) const noexcept;
    std::vector<ComponentCodec> m_codecs;
    // One per codec, shared by every copy that holds it.
    std::map<std::string, std::shared_ptr<const int>, std::less<>> m_leases;
};

// Little-endian, no padding:
//   "CMP1" | u16 format (1) | u32 count | blocks ascending by id | u64 FNV-1a
//   block:  u16 id size | id | u32 version | u8 required | u32 record count | records
//   record: u64 entity, strictly ascending | u32 size | bytes
// Blocks without records are left out, and no blocks encode to zero bytes.
[[nodiscard]] std::string EncodeComponentBlocks(std::span<const ComponentBlock> blocks);
// Checks the framing only. `out` changes only on success. Zero bytes are no blocks.
[[nodiscard]] bool
DecodeComponentBlocks(std::string_view bytes, std::vector<ComponentBlock>& out, std::string& error);

} // namespace Luminumbra
