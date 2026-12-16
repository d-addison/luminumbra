#include "PropSolverCodec.h"

#include <Jolt/Jolt.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/StateRecorder.h>

#include <cstring>
#include <set>

namespace Luminumbra::Systems::PropSolver {
using namespace Props::Codec;
namespace {
// Temporary bridge inside the pinned Jolt build. Never persist this buffer.
// Jolt holds locks during SaveState, so the recorder must not allocate or throw.
struct Native final : JPH::StateRecorder {
    std::unique_ptr<char[]> data = std::make_unique_for_overwrite<char[]>(PropIsland::kMaxBytes);
    std::size_t size{}, cursor{};
    bool failed{};
    void WriteBytes(const void* p, std::size_t n) override {
        if (n > PropIsland::kMaxBytes - size) {
            failed = true;
            return;
        }
        std::memcpy(data.get() + size, p, n);
        size += n;
    }
    void ReadBytes(void* p, std::size_t n) override {
        if (n > size - cursor) {
            failed = true;
            std::memset(p, 0, n);
            return;
        }
        std::memcpy(p, data.get() + cursor, n);
        cursor += n;
    }
    bool IsFailed() const override {
        return failed;
    }
    bool IsEOF() const override {
        return cursor == size;
    }
};

// Transcode both directions through one explicit scalar schema. Validate the
// entire topology, counts and finite fields before calling RestoreState.
struct Schema {
    Native& native;
    std::span<const Owner> owners;
    Writer* out;
    Reader* in;
    std::set<std::array<std::uint32_t, 4>> contacts;

    template<class T>
    T field() {
        T value{};
        if (out) {
            native.Read(value);
            Require(!native.failed);
            out->put(value);
        } else {
            value = in->get<T>();
            native.Write(value);
            Require(!native.failed);
        }
        return value;
    }
    std::uint32_t word() {
        return field<std::uint32_t>();
    }
    bool flag() {
        const auto value = field<std::uint8_t>();
        Require(value <= 1);
        return value != 0;
    }
    float scalar() {
        const auto v = std::bit_cast<float>(word());
        Require(std::isfinite(v) && std::abs(v) <= 1.0e20f);
        return v;
    }
    void floats(unsigned n) {
        for (unsigned i = 0; i < n; ++i)
            static_cast<void>(scalar());
    }
    void position() {
        for (unsigned i = 0; i < 3; ++i) {
#ifdef JPH_DOUBLE_PRECISION
            const auto v = std::bit_cast<double>(field<std::uint64_t>());
#else
            const auto v = scalar();
#endif
            Require(std::isfinite(v) && std::abs(v) <= 100000.0);
        }
    }
    float norm(unsigned n) {
        float sum = 0;
        for (unsigned i = 0; i < n; ++i) {
            const auto f = scalar();
            sum += f * f;
        }
        return sum;
    }
    std::uint32_t owner() {
        std::uint32_t index{};
        if (out) {
            std::uint32_t handle{};
            native.Read(handle);
            index = handle & JPH::BodyID::cMaxBodyIndex;
            Require(!native.failed && index < owners.size() && owners[index].handle == handle);
            out->put(index);
        } else {
            index = in->get<std::uint32_t>();
            Require(index < owners.size());
            native.Write(owners[index].handle);
        }
        return index;
    }
    std::uint32_t solid(std::uint32_t index) {
        const auto id = word();
        const auto count = owners[index].solids;
        const auto mask = std::bit_ceil(count) - 1u;
        Require((id | mask) == UINT32_MAX && (id & mask) < count);
        return id;
    }
    std::pair<std::uint32_t, std::uint32_t> contact() {
        const auto a = owner(), x = solid(a), b = owner(), y = solid(b);
        Require(a < b && contacts.insert({a, x, b, y}).second &&
                contacts.size() <= PropIsland::kContacts);
        return {a, b};
    }

    void run(std::size_t links) {
        static_assert(JPH_VERSION_MAJOR == 5 && JPH_VERSION_MINOR == 3 && JPH_VERSION_PATCH == 0);
        static_assert(sizeof(bool) == 1 && sizeof(float) == 4 &&
                      std::numeric_limits<float>::is_iec559);
        Require(field<std::uint8_t>() == static_cast<std::uint8_t>(JPH::EStateRecorderState::All));
        Require(scalar() >= 0);
        floats(3); // previous dt and gravity
        Require(word() == owners.size());
        std::size_t awake = 0;
        for (std::size_t i = 0; i < owners.size(); ++i) {
            Require(owner() == i);
            if (flag())
                Require(i != 0 && ++awake <= PropIsland::kAwake);
            position();
            Require(std::abs(norm(4) - 1.0f) < 0.0001f);
            if (i == 0)
                continue; // static support
            floats(12);   // linear and angular velocity, force and torque
#ifdef JPH_DOUBLE_PRECISION
            position(); // sleep-test offset
#endif
            for (int s = 0; s < 3; ++s) {
                floats(3);
                Require(scalar() >= 0);
            }
            Require(scalar() >= 0);
            static_cast<void>(flag()); // timer, allow sleeping
        }
        const auto pairs = word();
        Require(pairs <= PropIsland::kPairs);
        std::set<std::pair<std::uint32_t, std::uint32_t>> seen;
        for (std::uint32_t i = 0; i < pairs; ++i) {
            const auto a = owner(), b = owner();
            Require(a < b && seen.emplace(a, b).second);
            floats(3);
            Require(norm(3) <= 1.0001f); // relative pose
            const auto manifolds = word();
            Require(manifolds <= PropIsland::kContacts - contacts.size());
            for (std::uint32_t m = 0; m < manifolds; ++m) {
                Require(contact() == std::pair{a, b});
                const auto points = field<std::uint16_t>();
                Require(points > 0 && points <= 4 && std::abs(norm(3) - 1.0f) < 0.0001f);
                floats(9u * points); // local witnesses and three warm-start impulses
            }
        }
        const auto ccd = word();
        Require(ccd <= PropIsland::kContacts - contacts.size());
        for (std::uint32_t i = 0; i < ccd; ++i)
            static_cast<void>(contact());
        Require(word() == links);
        for (std::size_t i = 0; i < links; ++i) {
            Require(word() == i && flag());
            floats(3); // point constraint accumulated lambda
        }
    }
};
} // namespace

void Save(JPH::PhysicsSystem& system,
          std::span<const Owner> owners,
          std::size_t links,
          Writer& out) {
    Native buffer;
    system.SaveState(buffer);
    Schema{buffer, owners, &out, nullptr, {}}.run(links);
    Require(buffer.IsEOF() && !buffer.failed);
}
void Validate(std::span<const Owner> owners, std::size_t links, Reader& in) {
    Native buffer;
    Schema{buffer, owners, nullptr, &in, {}}.run(links);
    in.finish();
}
void Load(JPH::PhysicsSystem& system,
          std::span<const Owner> owners,
          std::size_t links,
          Reader& in) {
    Native buffer;
    Schema{buffer, owners, nullptr, &in, {}}.run(links);
    in.finish();
    Require(system.RestoreState(buffer) && !buffer.failed && buffer.IsEOF());
}
} // namespace Luminumbra::Systems::PropSolver
