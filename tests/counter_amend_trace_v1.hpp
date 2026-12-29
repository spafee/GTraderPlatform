#pragma once
// Included by the offline load driver only. No clock or resource probes
// from this diagnostic run in the ordinary --amend specialization.
struct ThreadTrace {
  U cpu_start{},cpu_end{};
#if defined(__linux__)
  rusage before{},after{};
  static U cpu() {
    timespec t{};
    require(!clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t),"thread clock");
    return U(t.tv_sec)*1000000000+U(t.tv_nsec);
  }
  void begin() {
    require(!getrusage(RUSAGE_THREAD,&before),"thread resources before probe");
    cpu_start=cpu();
  }
  void end() {
    cpu_end=cpu();
    require(!getrusage(RUSAGE_THREAD,&after),"thread resources after probe");
  }
#else
  void begin() {}
  void end() {}
#endif
  void print() const {
#if defined(__linux__)
      std::cout<<" cpu_enclosing_ns="<<cpu_end-cpu_start
               <<" voluntary="<<after.ru_nvcsw-before.ru_nvcsw
               <<" involuntary="<<after.ru_nivcsw-before.ru_nivcsw
               <<" minor="<<after.ru_minflt-before.ru_minflt
               <<" major="<<after.ru_majflt-before.ru_majflt;
#endif
  }
};
struct FixTrace:ThreadTrace { U checked{},encoded{},decoded{},located{}; };

// Use raw D and E from the same order. The CPU and rusage observations
// enclose this interval; never subtract their overhead from the gate.
void confirmation_tail(std::span<const Sample> samples,U route,
                       std::span<const FixTrace> traces) {
  const auto n=samples.size()/route_count;
  const auto sample=[&](U i)->const Sample& { return samples[i*route_count+route]; };
  const auto latency=[&](U i) { return sample(i).ack-sample(i).d; };
  require(n && n*route_count==samples.size() && route<route_count &&
          (traces.empty() || traces.size()==n),"invalid confirmation sample count");
  std::vector<U> order(n);
  // Align each route's slow confirmations with its own D clock, after
  // trading. Crossing a millisecond is an observation, not a cause.
  struct Phase { U crossed{},above{},slow_crossed{},seq{},max_ns{},d_phase_ns{}; };
  std::array<Phase,route_count> phases{};
  U slowest{};
#if defined(__linux__)
  U switched{},faults{},slow_switch{},slow_fault{};
#endif
  for (U index=0;index<samples.size();++index) {
    const auto i=index/route_count,k=index%route_count;
    const auto& m=samples[index];
    require(m.ack>=m.d,"invalid confirmation");
    const auto de=m.ack-m.d;
    const bool cross=m.d/1000000!=m.ack/1000000,slow=de>10000;
    auto& phase=phases[k];
    phase.crossed+=cross;
    phase.above+=slow;
    phase.slow_crossed+=slow && cross;
    if (!i || de>phase.max_ns) {
      phase.seq=i+1;
      phase.max_ns=de;
      phase.d_phase_ns=m.d%1000000;
    }
    if (k!=route) continue;
    order[i]=i;
    if (m.ack-m.a>sample(slowest).ack-sample(slowest).a) slowest=i;
    if (traces.empty()) continue;
    const auto& t=traces[i];
    require(m.d<=t.checked && t.checked<=t.encoded && t.encoded<=t.decoded &&
            t.decoded<=t.located && t.located<=m.ack && t.cpu_end>=t.cpu_start,
            "invalid confirmation trace");
#if defined(__linux__)
    const bool interrupted=t.after.ru_nivcsw!=t.before.ru_nivcsw || t.after.ru_nvcsw!=t.before.ru_nvcsw;
    const bool fault=t.after.ru_minflt!=t.before.ru_minflt || t.after.ru_majflt!=t.before.ru_majflt;
    switched+=interrupted;
    faults+=fault;
    slow_switch+=slow && interrupted;
    slow_fault+=slow && fault;
#endif
  }
  const U limit=std::min<U>(n,traces.empty()?1:10);
  std::partial_sort(order.begin(),order.begin()+limit,order.end(),[&](U a,U b) {
    return latency(a)!=latency(b) ? latency(a)>latency(b) : a<b;
  });
  const auto& fix=phases[route];
  std::cout<<"fix_confirmation_samples="<<n<<" traced="<<!traces.empty()
           <<" cross_ms="<<fix.crossed<<" over_10us="<<fix.above;
#if defined(__linux__)
  if (!traces.empty()) std::cout<<" with_switch="<<switched<<" with_fault="<<faults
                               <<" slow_switch="<<slow_switch<<" slow_fault="<<slow_fault;
#endif
  std::cout<<" slow_cross_ms="<<fix.slow_crossed<<'\n';
  // The slowest end-to-end sample may have waited before it reached D.
  const auto& peak=sample(slowest);
  std::cout<<"fix_end_to_end_peak="<<slowest+1<<" ae_ns="<<peak.ack-peak.a
           <<" ab_ns="<<peak.b-peak.a<<" bc_ns="<<peak.c-peak.b
           <<" cd_ns="<<peak.d-peak.c<<" de_ns="<<peak.ack-peak.d
           <<" d_phase_ns="<<peak.d%1000000<<'\n';
  for (U rank=0;rank<limit;++rank) {
    const auto i=order[rank];
    const auto& m=sample(i);
    std::cout<<"fix_confirmation_rank="<<rank+1<<" seq="<<i+1<<" de_ns="<<latency(i)
             <<" ae_ns="<<m.ack-m.a<<" d_phase_ns="<<m.d%1000000
             <<" cross_ms="<<(m.d/1000000!=m.ack/1000000);
    if (!traces.empty()) {
      const auto& t=traces[i];
      std::cout<<" check_ns="<<t.checked-m.d<<" frame_ns="<<t.encoded-t.checked
               <<" apply_ns="<<m.ack-t.encoded<<" decode_ns="<<t.decoded-t.encoded
               <<" locate_ns="<<t.located-t.decoded<<" commit_ns="<<m.ack-t.located;
      t.print();
    }
    std::cout<<'\n';
  }
  for (U k=0;k<route_count;++k) {
    const auto& p=phases[k];
    std::cout<<"confirmation_phase_route="<<k<<" n="<<n<<" over_10us="<<p.above
             <<" cross_ms="<<p.crossed<<" slow_cross_ms="<<p.slow_crossed
             <<" seq="<<p.seq<<" max_ns="<<p.max_ns<<" d_phase_ns="<<p.d_phase_ns<<'\n';
  }
}
