#pragma once
// Included only by the offline five-counter driver. Probe timestamps are
// collected only in independent mixed and joint-retention diagnostics.
struct MixedTrace:ThreadTrace {
  U frame{},reserved{};
};

void mixed_tail(std::span<const Sample> samples,U route,U per_segment,
                std::span<const unsigned char> warm,std::span<const MixedTrace> traces) {
  const U n=samples.size()/route_count;
  require(n && n*route_count==samples.size() && route<route_count && per_segment &&
          warm.size()==samples.size() && (traces.empty() || traces.size()==n),"mixed tail size");
  const auto sample=[&](U i)->const Sample& { return samples[i*route_count+route]; };
  const auto bc=[&](U i) { return sample(i).c-sample(i).b; };
  std::vector<U> order(n);
  U warmed{},slow{},slow_warm{},spikes{},crossed{};
#if defined(__linux__)
  U switched{},faults{},slow_switch{},slow_fault{},spike_switch{},spike_fault{};
#endif
  for (U i=0;i<n;++i) {
    order[i]=i;
    const auto& m=sample(i);
    require(m.a<=m.b && m.b<=m.c && m.c<=m.d,"mixed tail clock");
    warmed+=warm[i*route_count+route];
    const bool late=CorePhase::over(m.b,m.c);
    slow+=late;
    slow_warm+=late && warm[i*route_count+route];
    spikes+=bc(i)>100000;
    crossed+=m.b/1000000!=m.c/1000000;
    if (traces.empty()) continue;
    const auto& t=traces[i];
    require(m.b<=t.frame && t.frame<=t.reserved && t.reserved<=m.c &&
            t.cpu_end>=t.cpu_start,"mixed probe clock");
#if defined(__linux__)
    const bool interrupted=t.after.ru_nivcsw!=t.before.ru_nivcsw || t.after.ru_nvcsw!=t.before.ru_nvcsw;
    const bool fault=t.after.ru_minflt!=t.before.ru_minflt || t.after.ru_majflt!=t.before.ru_majflt;
    switched+=interrupted;
    faults+=fault;
    slow_switch+=late && interrupted;
    slow_fault+=late && fault;
    spike_switch+=bc(i)>100000 && interrupted;
    spike_fault+=bc(i)>100000 && fault;
#endif
  }
  // Descending with deterministic ties. Match the existing ascending
  // floor(n*p) definition, including exact integer and tiny sample ranks.
  const auto p99=n-1-n*99/100;
  const auto p999=n-1-n*999/1000;
  const auto p9999=n-1-n*9999/10000;
  const auto limit=std::min<U>(10,n);
  std::partial_sort(order.begin(),order.begin()+std::max(limit,p99+1),order.end(),[&](U a,U b) {
    return bc(a)!=bc(b) ? bc(a)>bc(b) : a<b;
  });
  std::cout<<"fix_mixed_samples="<<n<<" traced="<<!traces.empty()
           <<" p99_ns="<<bc(order[p99])<<" p999_ns="<<bc(order[p999])
           <<" p9999_ns="<<bc(order[p9999])<<" max_ns="<<bc(order.front())
           <<" over_10us="<<slow<<" over_100us="<<spikes<<" cross_ms="<<crossed
           <<" warm="<<warmed<<" ready="<<n-warmed<<" slow_warm="<<slow_warm;
#if defined(__linux__)
  if (!traces.empty()) std::cout<<" with_switch="<<switched<<" with_fault="<<faults
                               <<" slow_switch="<<slow_switch<<" slow_fault="<<slow_fault
                               <<" spike_switch="<<spike_switch<<" spike_fault="<<spike_fault;
#endif
  std::cout<<'\n';
  for (U rank=0;rank<limit;++rank) {
    const auto i=order[rank],index=i*route_count+route;
    const auto& m=sample(i);
    std::cout<<"fix_mixed_rank="<<rank+1<<" index="<<index<<" route="<<route
             <<" routes="<<route_count<<" segment="<<index/per_segment+1<<" seq="<<i+1
             <<" warm="<<U(warm[index])<<" ab_ns="<<m.b-m.a<<" bc_ns="<<bc(i)
             <<" cd_ns="<<m.d-m.c<<" ad_ns="<<m.d-m.a<<" b_phase_ns="<<m.b%1000000
             <<" b_phase_10ms_ns="<<m.b%10000000
             <<" cross_ms="<<(m.b/1000000!=m.c/1000000);
    if (index) std::cout<<" prev_bc_ns="<<samples[index-1].c-samples[index-1].b;
    if (index+1<samples.size()) std::cout<<" next_ab_ns="<<samples[index+1].b-samples[index+1].a;
    if (!traces.empty()) {
      const auto& t=traces[i];
      std::cout<<" frame_ns="<<t.frame-m.b<<" reserve_ns="<<t.reserved-t.frame
               <<" submit_ns="<<m.c-t.reserved;
      t.print();
    }
    std::cout<<'\n';
  }
}
