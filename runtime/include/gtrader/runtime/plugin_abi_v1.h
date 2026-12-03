#ifndef GTRADER_RUNTIME_PLUGIN_ABI_V1_H
#define GTRADER_RUNTIME_PLUGIN_ABI_V1_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { GTRADER_PLUGIN_ABI_V1 = 1, GTRADER_PLUGIN_OK = 0 };

typedef struct gtrader_plugin_capability_v1 {
  uint64_t high;
  uint64_t low;
} gtrader_plugin_capability_v1;

/* Input and output are borrowed for this call. A successful evaluation writes
 * no more than output_capacity bytes and sets output_size. The host validates
 * the domain payload and never treats an unknown status as success. */
typedef int32_t (*gtrader_plugin_evaluate_v1)(
    const uint8_t* input, uint32_t input_size,
    uint8_t* output, uint32_t output_capacity, uint32_t* output_size);

typedef struct gtrader_plugin_api_v1 {
  uint32_t abi_version;
  uint32_t struct_size;
  gtrader_plugin_capability_v1 capability;
  uint32_t max_input_bytes;
  uint32_t max_output_bytes;
  gtrader_plugin_evaluate_v1 evaluate;
} gtrader_plugin_api_v1;

/* The module owns this symbol and writes at most capacity bytes to api.
 * Query and evaluation occur only in a supervised helper process. */
int32_t gtrader_plugin_query_v1(
    uint32_t version, uint32_t capacity, gtrader_plugin_api_v1* api);

#ifdef __cplusplus
}
#endif

#endif
