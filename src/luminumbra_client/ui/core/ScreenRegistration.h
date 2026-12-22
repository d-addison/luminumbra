#pragma once

#include <luminumbra/abi/luminumbra_abi.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Registration is synchronous on the UI thread. The host copies all views.
 * The mount is a host-assigned name, the document a relative RML path.
 * The logical id, back target and body element id may all differ. */
typedef struct LumUiScreenDesc {
    uint32_t struct_size;
    LumStrView id;
    LumStrView mount;
    LumStrView document;
    LumStrView title;
    LumStrView first_focus;
    LumStrView back;
    const LumStrView* elements;
    uint32_t element_count;
} LumUiScreenDesc;

/* Borrowed only during host composition. No C++ object crosses the interface. */
typedef LumStatus(LUM_CALL* LumUiRegisterScreenFn)(void* host, const LumUiScreenDesc* screen);
typedef struct LumUiScreenRegistrar {
    uint32_t struct_size;
    void* host;
    LumUiRegisterScreenFn register_screen;
} LumUiScreenRegistrar;

#ifdef __cplusplus
}
#endif
