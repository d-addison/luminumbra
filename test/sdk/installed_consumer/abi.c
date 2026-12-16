#include <luminumbra/abi/body_feature.h>
#include <luminumbra/abi/luminumbra_abi.h>

#include <string.h>

int luminumbra_sdk_abi_valid(void);

int luminumbra_sdk_abi_valid(void) {
    const LumHostApi host = {sizeof(LumHostApi), LUM_ABI_MAJOR, LUM_ABI_MINOR, 0};
    LumBodyFeatureTable table;
    memset(&table, 0, sizeof(table));
    table.struct_size = (uint32_t)sizeof(table);
    table.desc.struct_size = (uint32_t)sizeof(LumBodyFeatureDesc);
    table.desc.api_major = LUM_BODY_FEATURE_API_MAJOR;
    table.desc.api_minor = LUM_BODY_FEATURE_API_MINOR;
    table.desc.writes = LUM_BODY_WRITE_ROOT | LUM_BODY_WRITE_COST;
    return host.struct_size == sizeof(LumHostApi) && host.abi_major == 1u && host.abi_minor == 0u &&
           host.get_proc_address == 0 && table.desc.api_major == 1u && table.desc.writes == 0x81u &&
           strcmp(LUM_BODY_FEATURE_REGISTER_PROC, "luminumbra_body_feature_register_v1") == 0;
}
