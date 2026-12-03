#ifndef GTRADER_STRATEGY_SIM_QUOTE_SIGNAL_PLUGIN_H
#define GTRADER_STRATEGY_SIM_QUOTE_SIGNAL_PLUGIN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  GTRADER_QUOTE_SIGNAL_ABI_V1 = 1,
  GTRADER_QUOTE_SIGNAL_OK = 0,
  GTRADER_QUOTE_SIGNAL_ERROR = -1,
  GTRADER_QUOTE_SIGNAL_BUY = 1,
  GTRADER_QUOTE_SIGNAL_SELL = 2
};

typedef struct gtrader_quote_signal_input_v1 {
  uint32_t struct_size;
  uint32_t side;
  uint64_t sequence;
  uint64_t evaluation_time_ns;
  int64_t bid_ticks;
  int64_t ask_ticks;
  int64_t threshold_ticks;
  uint64_t bid_lots;
  uint64_t ask_lots;
} gtrader_quote_signal_input_v1;

/* Synchronous, deterministic, and stateless. Input storage is borrowed for
 * this call. On success the function writes 0 or 1 to signal. */
typedef int32_t (*gtrader_quote_signal_evaluate_v1)(
    const gtrader_quote_signal_input_v1* input, uint32_t* signal);

typedef struct gtrader_quote_signal_api_v1 {
  uint32_t abi_version;
  uint32_t struct_size;
  gtrader_quote_signal_evaluate_v1 evaluate;
} gtrader_quote_signal_api_v1;

/* A plugin exports this symbol with C linkage. It writes at most capacity
 * bytes to api. A successful V1 response writes the current V1 table size. */
int32_t gtrader_quote_signal_query_v1(
    uint32_t version, uint32_t capacity, gtrader_quote_signal_api_v1* api);

#ifdef __cplusplus
}
#endif

#endif
