/* Linked instead of port/gen when no generated code exists yet: empty function table. */
#include "rt_export.h"
const struct GuestFnEntry g_func_table[1] = { { 0, 0 } };
const uint32_t g_func_count = 0;
const struct GuestDataPatch g_data_patches[1] = { { 0, 0 } };
const uint32_t g_data_patch_count = 0;
