#include <luminumbra/abi/body_feature.h>
#include <luminumbra/abi/luminumbra_abi.h>

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Function-local storage also permits the successful NULL-context fixture. */
static const LumHostApi** Host(void) {
    static const LumHostApi* host = NULL;
    return &host;
}

LUM_EXPORT bool LUM_CALL luminumbra_plugin_query(LumPluginInfo* out_info) {
    if (out_info == NULL || out_info->struct_size < sizeof(LumPluginInfo)) {
        return false;
    }
    out_info->struct_size = (uint32_t)sizeof(LumPluginInfo);
    out_info->required_abi_major = LUM_ABI_MAJOR;
    out_info->min_abi_minor = LUM_ABI_MINOR;
    out_info->rules_revision = 0;
    out_info->residency = 0;
#if defined(LUM_TEST_BODY_FEATURE)
    out_info->rules_revision = 7;
    out_info->residency = 1;
#endif
    out_info->mod_id = "test:dummy";
    out_info->version = "1.0.0";
#if defined(LUM_TEST_BAD_MAJOR)
    out_info->required_abi_major += 1;
#elif defined(LUM_TEST_BAD_MINOR)
    out_info->min_abi_minor += 1;
#elif defined(LUM_TEST_BAD_SIZE)
    out_info->struct_size = 1;
#elif defined(LUM_TEST_QUERY_FAILURE)
    return false;
#endif
    return true;
}

/* Body feature fixture. The host selects a mode through "test_body_mode" and
 * observes callbacks through "test_body_report"; without them nothing registers.
 * The feature mirrors the built-in walk in the loader test byte for byte. */
enum {
    BODY_NONE = 0,
    BODY_NORMAL = 1,
    BODY_SHORT_TABLE = 2,
    BODY_NULL_CALLBACK = 3,
    BODY_RETAIN = 4,
    BODY_BAD_API = 5,
    BODY_DUPLICATE = 6,
    BODY_LARGE_STATE = 7, /* walk declares 1500 state bytes */
    BODY_FIVE = 8,        /* four extra features, then walk: five in all */
    BODY_MANY = 9,        /* thirty-two extra features, then walk: thirty-three */
    BODY_LONG_ID = 10     /* walk's ID is 80 bytes long */
};
enum {
    REPORT_PROPOSE = 1,
    REPORT_RETAINED_CAST = 2,
    REPORT_LATE_REGISTER = 3,
    REPORT_REGISTER = 4
};

typedef int32_t(LUM_CALL* BodyModeFn)(void);
typedef void(LUM_CALL* BodyReportFn)(int32_t kind, int32_t value);

typedef struct BodyFixture {
    int32_t mode;
    BodyReportFn report;
    LumBodyFeatureRegisterFn register_feature;
    LumBodyQueries retained;
} BodyFixture;

static BodyFixture* Body(void) {
    static BodyFixture fixture;
    return &fixture;
}

static void Report(int32_t kind, int32_t value) {
    if (Body()->report != NULL) {
        Body()->report(kind, value);
    }
}

static uint32_t ReadCounter(const uint8_t* data) {
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static void WriteCounter(uint8_t* data, uint32_t value) {
    data[0] = (uint8_t)(value & 0xFFu);
    data[1] = (uint8_t)((value >> 8) & 0xFFu);
    data[2] = (uint8_t)((value >> 16) & 0xFFu);
    data[3] = (uint8_t)((value >> 24) & 0xFFu);
}

static LumBodyStatus LUM_CALL WalkValidate(void* ctx, const LumBodyDeclared* declared) {
    (void)ctx;
    return declared->desc->module == 1u && declared->desc->state_bytes == 4u ? LUM_BODY_OK
                                                                             : LUM_BODY_REFUSED;
}

static LumBodyStatus LUM_CALL WalkInitialize(void* ctx,
                                             const LumBodySpawn* spawn,
                                             LumBodyBuffer* state) {
    (void)ctx;
    if (state->capacity < 4u) {
        return LUM_BODY_FAULT;
    }
    WriteCounter(state->data, (uint32_t)(spawn->seed & 0xFFu) + spawn->tick);
    state->size = 4;
    return LUM_BODY_OK;
}

static LumBodyStatus LUM_CALL WalkPropose(void* ctx,
                                          const LumBodyTick* tick,
                                          const LumBodyView* state,
                                          const LumBodyQueries* queries,
                                          LumBodyProposal* out_proposal) {
    uint32_t counter;
    LumBodyQuery query;
    LumBodyHit hit;
    (void)ctx;
    Report(REPORT_PROPOSE, (int32_t)tick->tick);
    if (state->size != 4u) {
        return LUM_BODY_REFUSED;
    }
    counter = ReadCounter(state->data);
    if (Body()->mode == BODY_RETAIN) {
        Body()->retained = *queries;
    }
    out_proposal->writes = LUM_BODY_WRITE_ROOT | LUM_BODY_WRITE_COST;
    out_proposal->root_priority = 1;
    out_proposal->root_velocity_mm_s[0] = 1500 + (int32_t)counter * 10;
    out_proposal->root_velocity_mm_s[1] = 0;
    out_proposal->root_velocity_mm_s[2] = (int32_t)tick->tick;
    out_proposal->cost = 2;
    memset(&query, 0, sizeof(query));
    memset(&hit, 0, sizeof(hit));
    query.origin_mm[2] = (int32_t)counter;
    query.direction_mm[2] = -1000;
    if (queries->cast(queries->gate, &query, &hit) == LUM_BODY_OK && hit.hit != 0u) {
        out_proposal->root_velocity_mm_s[1] = hit.distance_mm;
    }
    return LUM_BODY_OK;
}

static LumBodyStatus LUM_CALL WalkSettle(void* ctx,
                                         const LumBodyResult* result,
                                         const LumBodyView* state,
                                         LumBodyBuffer* next,
                                         LumBodyEvents* events) {
    uint32_t counter;
    LumBodyQuery query;
    LumBodyHit hit;
    (void)ctx;
    if (Body()->mode == BODY_RETAIN && Body()->retained.cast != NULL) {
        memset(&query, 0, sizeof(query));
        memset(&hit, 0, sizeof(hit));
        Report(REPORT_RETAINED_CAST, Body()->retained.cast(Body()->retained.gate, &query, &hit));
        Report(REPORT_LATE_REGISTER, Body()->register_feature(NULL));
    }
    if (state->size != 4u || next->capacity < 4u) {
        return LUM_BODY_FAULT;
    }
    counter = ReadCounter(state->data);
    WriteCounter(next->data, counter + (result->accepted != 0u ? 1u : 0u));
    next->size = 4;
    if (result->accepted != 0u) {
        if (events->capacity < 1u) {
            return LUM_BODY_FAULT;
        }
        events->data[0].code = 1;
        events->data[0].value = (int32_t)counter;
        events->count = 1;
    }
    return LUM_BODY_OK;
}

static LumBodyStatus LUM_CALL WalkEncode(void* ctx,
                                         const LumBodyView* state,
                                         LumBodyBuffer* canonical) {
    (void)ctx;
    if (state->size != 4u || canonical->capacity < 4u) {
        return LUM_BODY_FAULT;
    }
    memcpy(canonical->data, state->data, 4);
    canonical->size = 4;
    return LUM_BODY_OK;
}

static LumBodyStatus LUM_CALL WalkRestore(void* ctx,
                                          const LumBodyView* canonical,
                                          LumBodyBuffer* scratch,
                                          uint16_t* out_consumed) {
    (void)ctx;
    if (canonical->size != 4u || scratch->capacity < 4u) {
        return LUM_BODY_REFUSED;
    }
    memcpy(scratch->data, canonical->data, 4);
    scratch->size = 4;
    *out_consumed = 4;
    return LUM_BODY_OK;
}

/* Registers `count` features that differ from walk only by ID ("fNN") and
 * module (2..count+1), reporting each status. */
static void RegisterExtra(const LumBodyFeatureTable* walk, int count) {
    LumBodyFeatureTable extra = *walk;
    char id[4] = {'f', '0', '0', '\0'};
    int i;
    extra.desc.id = id;
    for (i = 0; i < count; ++i) {
        id[1] = (char)('0' + i / 10);
        id[2] = (char)('0' + i % 10);
        extra.desc.module = (uint16_t)(2 + i);
        Report(REPORT_REGISTER, Body()->register_feature(&extra));
    }
}

static void RegisterBody(const LumHostApi* host) {
    static const char kLongId[] =
        "walk_with_a_deliberately_long_identifier_that_is_eighty_bytes_long_0123456789abc";
    LumProc mode = host->get_proc_address("test_body_mode");
    LumProc report = host->get_proc_address("test_body_report");
    LumProc register_proc = host->get_proc_address(LUM_BODY_FEATURE_REGISTER_PROC);
    LumBodyFeatureTable table;
    memset(Body(), 0, sizeof(BodyFixture));
    if (mode == NULL || report == NULL || register_proc == NULL) {
        return;
    }
    Body()->mode = ((BodyModeFn)mode)();
    Body()->report = (BodyReportFn)report;
    Body()->register_feature = (LumBodyFeatureRegisterFn)register_proc;
    memset(&table, 0, sizeof(table));
    table.struct_size = (uint32_t)sizeof(table);
    table.ctx = Body();
    table.desc.struct_size = (uint32_t)sizeof(LumBodyFeatureDesc);
    table.desc.api_major = LUM_BODY_FEATURE_API_MAJOR;
    table.desc.api_minor = LUM_BODY_FEATURE_API_MINOR;
    table.desc.id = "walk";
    table.desc.module = 1;
    table.desc.state_schema = 1;
    table.desc.state_bytes = 4;
    table.desc.residency = LUM_BODY_RESIDENCY_AUTHORITY;
    table.desc.phase = LUM_BODY_PHASE_MOTION;
    table.desc.writes = LUM_BODY_WRITE_ROOT | LUM_BODY_WRITE_COST;
    table.validate = WalkValidate;
    table.initialize = WalkInitialize;
    table.propose = WalkPropose;
    table.settle = WalkSettle;
    table.encode = WalkEncode;
    table.restore = WalkRestore;
    switch (Body()->mode) {
        case BODY_SHORT_TABLE:
            table.struct_size = (uint32_t)offsetof(LumBodyFeatureTable, restore);
            break;
        case BODY_NULL_CALLBACK:
            table.settle = NULL;
            break;
        case BODY_BAD_API:
            table.desc.api_major = LUM_BODY_FEATURE_API_MAJOR + 1u;
            break;
        case BODY_DUPLICATE:
            Report(REPORT_REGISTER, Body()->register_feature(&table));
            break;
        case BODY_LARGE_STATE:
            table.desc.state_bytes = 1500;
            break;
        case BODY_FIVE:
            RegisterExtra(&table, 4);
            break;
        case BODY_MANY:
            RegisterExtra(&table, 32);
            break;
        case BODY_LONG_ID:
            table.desc.id = kLongId;
            break;
        default:
            break;
    }
    if (Body()->mode != BODY_NONE) {
        /* The status is reported but deliberately ignored: the host fails closed. */
        Report(REPORT_REGISTER, Body()->register_feature(&table));
    }
}

LUM_EXPORT LumStatus LUM_CALL luminumbra_plugin_init(const LumHostApi* host, void** out_ctx) {
    LumProc initialized;
    if (host == NULL || out_ctx == NULL || host->struct_size < sizeof(LumHostApi) ||
        host->abi_major != LUM_ABI_MAJOR || host->get_proc_address == NULL) {
        return LUM_STATUS_ERROR;
    }
    initialized = host->get_proc_address("test_initialized");
    if (initialized == NULL || host->get_proc_address("test_unknown") != NULL) {
        return LUM_STATUS_ERROR;
    }
    *Host() = host;
    initialized();
    *out_ctx = NULL;
#if !defined(LUM_TEST_NULL_CONTEXT) && !defined(LUM_TEST_CLEAN_INIT_FAILURE)
    *out_ctx = malloc(1);
    if (*out_ctx == NULL) {
        return LUM_STATUS_ERROR;
    }
#endif
    RegisterBody(host);
#if defined(LUM_TEST_INIT_FAILURE) || defined(LUM_TEST_CLEAN_INIT_FAILURE)
    return LUM_STATUS_ERROR;
#else
    return LUM_STATUS_OK;
#endif
}

LUM_EXPORT void LUM_CALL luminumbra_plugin_shutdown(void* ctx) {
    const LumHostApi* host = *Host();
    LumProc stopped = NULL;
    if (host != NULL) {
        stopped = host->get_proc_address("test_stopped");
    }
    if (stopped != NULL) {
        stopped();
    }
    free(ctx);
    *Host() = NULL;
}
