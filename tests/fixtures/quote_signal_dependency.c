#include <gtrader/strategy_sim/quote_signal_plugin.h>

/* Keep the library containing the query in this module's link dependencies. */
int32_t gtrader_quote_dependency_probe(gtrader_quote_signal_api_v1* api) {
  return gtrader_quote_signal_query_v1(GTRADER_QUOTE_SIGNAL_ABI_V1,sizeof(*api),api);
}
