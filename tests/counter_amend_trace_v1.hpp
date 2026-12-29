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
struct FixTrace:ThreadTrace { U checked{},encoded{}; };

// Use raw D and E from the same order. The CPU and rusage observations
// enclose this interval; never subtract their overhead from the gate.
void confirmation_tail(std::span<const Sample> samples,U route,
                       std::span<const FixTrace> traces) {
  const auto n=samples.size()/route_count;
  const auto sample=[&](U i)->const Sample& { return samples[i*route_count+route]; };
  const auto latency=[&](U i) { return sample(i).ack-sample(i).d; };
  require(n && (traces.empty() || traces.size()==n),"invalid confirmation sample count");
  std::vector<U> order(n);
  U crossed{},above{},switched{},faults{},slowest{};
  for (U i=0;i<n;++i) {
    order[i]=i;
    const auto& m=sample(i);
    require(m.ack>=m.d,"invalid confirmation");
    if (m.ack-m.a>sample(slowest).ack-sample(slowest).a) slowest=i;
    crossed+=m.d/1000000!=m.ack/1000000;
    above+=latency(i)>10000;
    if (traces.empty()) continue;
    const auto& t=traces[i];
    require(m.d<=t.checked && t.checked<=t.encoded && t.encoded<=m.ack &&
            t.cpu_end>=t.cpu_start,"invalid confirmation trace");
#if defined(__linux__)
    switched+=t.after.ru_nivcsw!=t.before.ru_nivcsw || t.after.ru_nvcsw!=t.before.ru_nvcsw;
    faults+=t.after.ru_minflt!=t.before.ru_minflt || t.after.ru_majflt!=t.before.ru_majflt;
#endif
  }
  const U limit=std::min<U>(n,traces.empty()?1:10);
  std::partial_sort(order.begin(),order.begin()+limit,order.end(),[&](U a,U b) {
    return latency(a)!=latency(b) ? latency(a)>latency(b) : a<b;
  });
  std::cout<<"fix_confirmation_samples="<<n<<" traced="<<!traces.empty()
           <<" cross_ms="<<crossed<<" over_10us="<<above;
#if defined(__linux__)
  if (!traces.empty()) std::cout<<" with_switch="<<switched<<" with_fault="<<faults;
#else
  (void)switched;
  (void)faults;
#endif
  std::cout<<'\n';
  // The slowest end-to-end sample may have waited before it reached D.
  const auto& peak=sample(slowest);
  std::cout<<"fix_end_to_end_peak="<<slowest+1<<" ae_ns="<<peak.ack-peak.a
           <<" ab_ns="<<peak.b-peak.a<<" bc_ns="<<peak.c-peak.b
           <<" cd_ns="<<peak.d-peak.c<<" de_ns="<<peak.ack-peak.d<<'\n';
  for (U rank=0;rank<limit;++rank) {
    const auto i=order[rank];
    const auto& m=sample(i);
    std::cout<<"fix_confirmation_rank="<<rank+1<<" seq="<<i+1<<" de_ns="<<latency(i)
             <<" ae_ns="<<m.ack-m.a<<" d_phase_ns="<<m.d%1000000
             <<" cross_ms="<<(m.d/1000000!=m.ack/1000000);
    if (!traces.empty()) {
      const auto& t=traces[i];
      std::cout<<" check_ns="<<t.checked-m.d<<" frame_ns="<<t.encoded-t.checked
               <<" apply_ns="<<m.ack-t.encoded;
      t.print();
    }
    std::cout<<'\n';
  }
}
