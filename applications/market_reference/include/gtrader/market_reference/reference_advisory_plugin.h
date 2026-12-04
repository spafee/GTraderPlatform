#ifndef GTRADER_MARKET_REFERENCE_ADVISORY_PLUGIN_H
#define GTRADER_MARKET_REFERENCE_ADVISORY_PLUGIN_H

#include <stdint.h>

#define GTRADER_REFERENCE_ADVISORY_CAPABILITY_HIGH UINT64_C(0x4d5245465f414456)
#define GTRADER_REFERENCE_ADVISORY_CAPABILITY_LOW UINT64_C(0x49534f52595f5631)

/* Process-native, versioned input to an advisory-only plugin. The host zeroes
 * padding. Output is one byte: 0 = no review flag, 1 = review flag. */
typedef struct gtrader_reference_advisory_input_v1 {
  uint32_t struct_size;
  uint32_t max_tick_scale;
  uint64_t publication_sequence;
  uint64_t tenant_id;
  uint64_t venue_id;
  uint64_t instrument_id;
  int64_t tick_coefficient;
  uint32_t tick_scale;
  uint32_t reserved;
} gtrader_reference_advisory_input_v1;

#endif
