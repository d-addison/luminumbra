#ifndef LUMINUMBRA_BODY_FEATURE_H
#define LUMINUMBRA_BODY_FEATURE_H

#include <luminumbra/abi/luminumbra_abi.h>

#include <stdint.h>

/* Body feature procedure table, version 1.0.
 *
 * A trusted native plugin registers body features from inside
 * luminumbra_plugin_init: it resolves LUM_BODY_FEATURE_REGISTER_PROC through
 * LumHostApi::get_proc_address and passes one table per feature. The host
 * copies the table and the feature ID during the call; registration outside
 * init is refused. A refused registration fails the whole load: the host calls
 * shutdown and admits nothing from the plugin.
 *
 * Every argument is a plain sized buffer: no C++ object, allocator ownership or
 * exception crosses this boundary. Buffers belong to the host and are valid only
 * for the duration of the call; writing more than `capacity` bytes, or setting a
 * size beyond it, faults the tick. LumBodyQueries is valid only during propose;
 * casting through a retained copy afterwards is refused. Callbacks must be
 * deterministic and must return normally. Once the host begins shutdown it calls
 * no further table callback.
 */

#define LUM_BODY_FEATURE_API_MAJOR 1u
#define LUM_BODY_FEATURE_API_MINOR 0u
#define LUM_BODY_FEATURE_REGISTER_PROC "luminumbra_body_feature_register_v1"
/* Absolute bound on a feature ID. The session's own caps decide what it admits:
 * by default IDs of at most 64 bytes, state of at most 1024 bytes, 16 events per
 * settle and 32 features per plugin. A session may raise or lower each cap (up to
 * this bound for IDs) and both peers use the same caps. */
#define LUM_BODY_FEATURE_MAX_ID 128u

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t LumBodyStatus;
#define LUM_BODY_OK 0
#define LUM_BODY_REFUSED 1 /* declines: no proposal, query refused, invalid state */
#define LUM_BODY_FAULT 2   /* authoritative failure: the tick is not published */

#define LUM_BODY_RESIDENCY_COSMETIC 0u
#define LUM_BODY_RESIDENCY_AUTHORITY 1u

#define LUM_BODY_PHASE_INTENT 0u
#define LUM_BODY_PHASE_MOTION 1u
#define LUM_BODY_PHASE_ACTION 2u
#define LUM_BODY_PHASE_CONSTRAINT 3u
#define LUM_BODY_PHASE_COST 4u

#define LUM_BODY_WRITE_ROOT 0x01u /* arbitrated: one root proposal per tick */
#define LUM_BODY_WRITE_POSTURE 0x02u
#define LUM_BODY_WRITE_GAIT 0x04u
#define LUM_BODY_WRITE_ACTION 0x08u
#define LUM_BODY_WRITE_CAMERA 0x10u
#define LUM_BODY_WRITE_ADDITIVE 0x20u
#define LUM_BODY_WRITE_CONSTRAINT 0x40u
#define LUM_BODY_WRITE_COST 0x80u

typedef struct LumBodyFeatureDesc {
    uint32_t struct_size;
    uint16_t api_major;
    uint16_t api_minor;
    const char* id; /* NUL-terminated, within the session's ID cap (64 bytes by default) */
    uint16_t module;
    uint16_t state_schema;
    uint16_t state_bytes;
    uint8_t residency;
    uint8_t phase;
    uint32_t writes;
} LumBodyFeatureDesc;

typedef struct LumBodyView {
    const uint8_t* data;
    uint16_t size;
} LumBodyView;

typedef struct LumBodyBuffer {
    uint8_t* data;
    uint16_t capacity;
    uint16_t size;
} LumBodyBuffer;

typedef struct LumBodySpawn {
    uint32_t tick;
    uint64_t seed;
} LumBodySpawn;

typedef struct LumBodyTick {
    uint32_t tick;
    uint16_t module_verb;
    uint64_t verbs_down;
} LumBodyTick;

typedef struct LumBodyProposal {
    uint32_t writes;
    int32_t root_priority;
    int32_t root_velocity_mm_s[3];
    int32_t additive_mm_s2[3];
    int32_t speed_cap_mm_s;
    int32_t cost;
} LumBodyProposal;

typedef struct LumBodyResolved {
    int32_t root_velocity_mm_s[3];
    int32_t additive_mm_s2[3];
    int32_t speed_cap_mm_s;
    uint16_t root_module;
    int64_t cost;
} LumBodyResolved;

typedef struct LumBodyResult {
    uint32_t tick;
    uint8_t proposed;
    uint8_t accepted;
    LumBodyResolved resolved;
} LumBodyResult;

typedef struct LumBodyEvent {
    uint16_t code;
    int32_t value;
} LumBodyEvent;

typedef struct LumBodyEvents {
    LumBodyEvent* data;
    uint16_t capacity;
    uint16_t count;
} LumBodyEvents;

typedef struct LumBodyQuery {
    int32_t origin_mm[3];
    int32_t direction_mm[3];
} LumBodyQuery;

typedef struct LumBodyHit {
    uint8_t hit;
    int32_t distance_mm;
    uint32_t material;
} LumBodyHit;

typedef LumBodyStatus(LUM_CALL* LumBodyCastFn)(void* gate,
                                               const LumBodyQuery* query,
                                               LumBodyHit* out_hit);

typedef struct LumBodyQueries {
    void* gate;
    LumBodyCastFn cast;
} LumBodyQueries;

typedef struct LumBodyParam {
    const char* name; /* unit-suffixed, host-owned */
    int64_t value;
} LumBodyParam;

typedef struct LumBodyDeclared {
    const LumBodyFeatureDesc* desc; /* the profile's declaration */
    const LumBodyParam* params;     /* sorted by name */
    uint32_t param_count;
    uint32_t rig_plan;
    uint32_t rig_capabilities;
} LumBodyDeclared;

typedef struct LumBodyFeatureTable {
    uint32_t struct_size;
    void* ctx; /* plugin-owned, valid until plugin shutdown */
    LumBodyFeatureDesc desc;
    LumBodyStatus(LUM_CALL* validate)(void* ctx, const LumBodyDeclared* declared);
    LumBodyStatus(LUM_CALL* initialize)(void* ctx, const LumBodySpawn* spawn, LumBodyBuffer* state);
    LumBodyStatus(LUM_CALL* propose)(void* ctx,
                                     const LumBodyTick* tick,
                                     const LumBodyView* state,
                                     const LumBodyQueries* queries,
                                     LumBodyProposal* out_proposal);
    LumBodyStatus(LUM_CALL* settle)(void* ctx,
                                    const LumBodyResult* result,
                                    const LumBodyView* state,
                                    LumBodyBuffer* next,
                                    LumBodyEvents* events);
    LumBodyStatus(LUM_CALL* encode)(void* ctx, const LumBodyView* state, LumBodyBuffer* canonical);
    LumBodyStatus(LUM_CALL* restore)(void* ctx,
                                     const LumBodyView* canonical,
                                     LumBodyBuffer* scratch,
                                     uint16_t* out_consumed);
} LumBodyFeatureTable;

typedef LumStatus(LUM_CALL* LumBodyFeatureRegisterFn)(const LumBodyFeatureTable* table);

#ifdef __cplusplus
}
#endif

#endif
