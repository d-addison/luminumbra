#pragma once

// Plugin-side C++ helper for the body feature procedure table
// (luminumbra/abi/body_feature.h). It adds no ABI: MakeFeatureTable fills a
// LumBodyFeatureTable whose callbacks forward to member functions of `Impl`,
// and RegisterFeature passes it to the host from inside luminumbra_plugin_init.
//
// `Impl` provides, all noexcept and deterministic:
//   LumBodyStatus validate(const LumBodyDeclared&) const;
//   LumBodyStatus initialize(const LumBodySpawn&, LumBodyBuffer& state) const;
//   LumBodyStatus propose(const LumBodyTick&, const LumBodyView& state,
//                         const LumBodyQueries&, LumBodyProposal&) const;
//   LumBodyStatus settle(const LumBodyResult&, const LumBodyView& state,
//                        LumBodyBuffer& next, LumBodyEvents&) const;
//   LumBodyStatus encode(const LumBodyView& state, LumBodyBuffer& canonical) const;
//   LumBodyStatus restore(const LumBodyView& canonical, LumBodyBuffer& scratch,
//                         std::uint16_t& consumed) const;
// The instance must outlive the plugin context; the host never calls the table
// after shutdown begins.

#include <luminumbra/abi/body_feature.h>

#include <cstdint>

namespace luminumbra::body::native {

namespace detail {

template<typename Impl>
struct FeatureThunks {
    static const Impl& Self(void* ctx) noexcept {
        return *static_cast<const Impl*>(ctx);
    }
    static LumBodyStatus LUM_CALL Validate(void* ctx, const LumBodyDeclared* declared) noexcept {
        return declared == nullptr ? LUM_BODY_FAULT : Self(ctx).validate(*declared);
    }
    static LumBodyStatus LUM_CALL Initialize(void* ctx,
                                             const LumBodySpawn* spawn,
                                             LumBodyBuffer* state) noexcept {
        return spawn == nullptr || state == nullptr ? LUM_BODY_FAULT
                                                    : Self(ctx).initialize(*spawn, *state);
    }
    static LumBodyStatus LUM_CALL Propose(void* ctx,
                                          const LumBodyTick* tick,
                                          const LumBodyView* state,
                                          const LumBodyQueries* queries,
                                          LumBodyProposal* proposal) noexcept {
        if (tick == nullptr || state == nullptr || queries == nullptr || proposal == nullptr) {
            return LUM_BODY_FAULT;
        }
        return Self(ctx).propose(*tick, *state, *queries, *proposal);
    }
    static LumBodyStatus LUM_CALL Settle(void* ctx,
                                         const LumBodyResult* result,
                                         const LumBodyView* state,
                                         LumBodyBuffer* next,
                                         LumBodyEvents* events) noexcept {
        if (result == nullptr || state == nullptr || next == nullptr || events == nullptr) {
            return LUM_BODY_FAULT;
        }
        return Self(ctx).settle(*result, *state, *next, *events);
    }
    static LumBodyStatus LUM_CALL Encode(void* ctx,
                                         const LumBodyView* state,
                                         LumBodyBuffer* canonical) noexcept {
        return state == nullptr || canonical == nullptr ? LUM_BODY_FAULT
                                                        : Self(ctx).encode(*state, *canonical);
    }
    static LumBodyStatus LUM_CALL Restore(void* ctx,
                                          const LumBodyView* canonical,
                                          LumBodyBuffer* scratch,
                                          std::uint16_t* consumed) noexcept {
        if (canonical == nullptr || scratch == nullptr || consumed == nullptr) {
            return LUM_BODY_FAULT;
        }
        return Self(ctx).restore(*canonical, *scratch, *consumed);
    }
};

} // namespace detail

// `desc.id` must stay valid for the registration call; the host copies it.
template<typename Impl>
[[nodiscard]] LumBodyFeatureTable MakeFeatureTable(const Impl& impl,
                                                   const LumBodyFeatureDesc& desc) noexcept {
    using Thunks = detail::FeatureThunks<Impl>;
    LumBodyFeatureTable table{};
    table.struct_size = sizeof(LumBodyFeatureTable);
    table.ctx = const_cast<Impl*>(&impl);
    table.desc = desc;
    table.desc.struct_size = sizeof(LumBodyFeatureDesc);
    table.desc.api_major = LUM_BODY_FEATURE_API_MAJOR;
    table.desc.api_minor = LUM_BODY_FEATURE_API_MINOR;
    table.validate = &Thunks::Validate;
    table.initialize = &Thunks::Initialize;
    table.propose = &Thunks::Propose;
    table.settle = &Thunks::Settle;
    table.encode = &Thunks::Encode;
    table.restore = &Thunks::Restore;
    return table;
}

// Registers one feature; valid only inside luminumbra_plugin_init.
inline LumStatus RegisterFeature(const LumHostApi& host,
                                 const LumBodyFeatureTable& table) noexcept {
    if (host.get_proc_address == nullptr) {
        return LUM_STATUS_ERROR;
    }
    const LumProc proc = host.get_proc_address(LUM_BODY_FEATURE_REGISTER_PROC);
    if (proc == nullptr) {
        return LUM_STATUS_ERROR;
    }
    // The host resolves this name to a LumBodyFeatureRegisterFn.
    const auto register_feature = reinterpret_cast<LumBodyFeatureRegisterFn>(proc);
    return register_feature(&table);
}

} // namespace luminumbra::body::native
