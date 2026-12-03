#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <gtrader/strategy_sim/quote_signal_plugin.h>
#include <dlfcn.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#ifdef FIXTURE_no_symbol
int gtrader_unrelated_fixture(void) {
  return 0;
}
#else
#ifdef FIXTURE_replace_self
static int fixture_anchor;
#endif
static int32_t evaluate_quote(const gtrader_quote_signal_input_v1* input,
                              uint32_t* signal) {
#ifdef FIXTURE_replace_self
  Dl_info location;
  char next_path[PATH_MAX];
  if (!dladdr(&fixture_anchor,&location) || !location.dli_fname)
    return GTRADER_QUOTE_SIGNAL_ERROR;
  const int written=snprintf(next_path,sizeof(next_path),"%s.next",
                             location.dli_fname);
  if (written<0 || (size_t)written>=sizeof(next_path) ||
      rename(next_path,location.dli_fname)!=0)
    return GTRADER_QUOTE_SIGNAL_ERROR;
#endif
#ifdef FIXTURE_eval_crash
  abort();
#endif
#ifdef FIXTURE_eval_hang
  for (;;) pause();
#endif
  if (!input || !signal || input->struct_size!=sizeof(*input) ||
      !input->sequence || !input->evaluation_time_ns ||
      (input->side!=GTRADER_QUOTE_SIGNAL_BUY &&
       input->side!=GTRADER_QUOTE_SIGNAL_SELL))
    return GTRADER_QUOTE_SIGNAL_ERROR;
  const uint32_t builtin=input->side==GTRADER_QUOTE_SIGNAL_BUY
      ? input->ask_ticks<=input->threshold_ticks
      : input->bid_ticks>=input->threshold_ticks;
#if defined(FIXTURE_inverted)
  *signal=!builtin;
#elif defined(FIXTURE_bad_signal)
  *signal=builtin+2;
#else
  *signal=builtin;
#endif
  return GTRADER_QUOTE_SIGNAL_OK;
}

int32_t gtrader_quote_signal_query_v1(uint32_t version,uint32_t capacity,
                                      gtrader_quote_signal_api_v1* api) {
#ifdef FIXTURE_malformed_output
  if (write(STDOUT_FILENO,"Q1Yx",4)!=4) return GTRADER_QUOTE_SIGNAL_ERROR;
#endif
#ifdef FIXTURE_early_close
  if (close(STDOUT_FILENO)!=0) return GTRADER_QUOTE_SIGNAL_ERROR;
#endif
#ifdef FIXTURE_query_crash
  abort();
#endif
#ifdef FIXTURE_query_hang
  for (;;) pause();
#endif
  if (!api || capacity<sizeof(*api) || version!=GTRADER_QUOTE_SIGNAL_ABI_V1)
    return GTRADER_QUOTE_SIGNAL_ERROR;
  api->abi_version=GTRADER_QUOTE_SIGNAL_ABI_V1;
  api->struct_size=sizeof(*api);
  api->evaluate=evaluate_quote;
#ifdef FIXTURE_wrong_abi
  api->abi_version+=1;
#endif
#ifdef FIXTURE_short_table
  api->struct_size=sizeof(uint32_t);
#endif
  return GTRADER_QUOTE_SIGNAL_OK;
}
#endif
