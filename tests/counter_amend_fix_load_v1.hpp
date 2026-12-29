#pragma once
#include "counter_routes_fixture_v1.hpp"

namespace gtrader::execution_projection::counter {

// The simulated peer checks the complete wire request at D. Neither reply
// reads the outbound buffer or the gateway's effective order terms.
struct FixAmendLoadV1 {
  using Lane=RouteFixtureV1<FixRouteFixture>;
  using Bridge=Lane::Bridge;

private:
  static bool expected(const Amend& a,U seq) {
    return seq && seq<=50000 && a.id==700000+seq && a.revision==1 &&
           (a.lots==3 || a.lots==4) && a.limit_ticks==99 &&
           a.reference==Lane::reference(100000+seq);
  }

public:
  static bool received(const Bridge& g,const Amend& a,U seq,U rounds) {
    if (!expected(a,seq) || seq>rounds || rounds>50000) return false;
    const auto original=Lane::reference(seq);
    const fix::View v(g.protocol().outbound());
    // A, c and V precede all D requests. G starts at 4 + rounds.
    return v.valid() && v.size()==23 && v.get(35)=="G" &&
           v.get(49)=="CLIENT" && v.get(56)=="VENUE" && !v.get(34).starts_with('0') &&
           fix::number(v.get(34))==3+rounds+seq && v.get(52)==FixRouteFixture::utc() &&
           v.get(41)==original.view() && v.get(37)==original.view() &&
           v.get(11)==a.reference.view() && v.get(1)=="A" && v.get(55)=="ESZ4" &&
           v.get(167)=="FUT" && v.get(207)=="XCME" && v.get(54)=="1" &&
           v.get(60)==FixRouteFixture::utc() && v.get(38)==(a.lots==3 ? "3" : "4") &&
           v.get(40)=="2" && v.get(44)=="24.75" && v.get(15)=="USD" &&
           v.get(59)=="0" && v.get(77)=="O";
  }

  template<class Apply>
  static bool accept(Bridge& g,const Amend& a,U seq,Apply apply) {
    if (!expected(a,seq)) return false;
    const auto original=Lane::reference(seq),report=Lane::reference(seq,"R");
    const Text lots=a.lots==3 ? "3" : "4";
    const auto f=FixRouteFixture::inbound("8",g.protocol().expected_inbound(),{
        {1,"A"},{37,original.view()},{11,a.reference.view()},{41,original.view()},
        {17,report.view()},{150,"5"},{39,"0"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},
        {54,"1"},{77,"O"},{38,lots},{40,"2"},{44,"24.75"},{59,"0"},{15,"USD"},
        {75,"20241128"},{14,"0"},{151,lots},{6,"0"}});
    return apply(FixProtocol::NativeAmend{f.view()})==AmendResult::Accepted;
  }

  static bool accept(Bridge& g,const Amend& a,U seq,U conn,U now) {
    return accept(g,a,seq,[&](const auto& raw){return g.amend_report(conn,raw,now);});
  }

  static bool fill(Bridge& g,const Amend& a,U seq,U conn,U now) {
    if (!expected(a,seq)) return false;
    // The scenario intentionally gives OrderID and the fill ExecID the
    // same six digits. The replace acknowledgement uses a distinct R ID.
    const auto original=Lane::reference(seq);
    const Text lots=a.lots==3 ? "3" : "4";
    const auto f=FixRouteFixture::inbound("8",g.protocol().expected_inbound(),{
        {1,"A"},{37,original.view()},{11,a.reference.view()},{17,original.view()},
        {150,"F"},{39,"2"},{55,"ESZ4"},{167,"FUT"},{207,"XCME"},{54,"1"},{77,"O"},
        {38,lots},{40,"2"},{44,"24.75"},{59,"0"},{15,"USD"},{75,"20241128"},
        {32,lots},{31,"24.75"},{14,lots},{151,"0"},{6,"24.75"}});
    return g.trade(conn,{f.view()},now)==Outcome::Applied;
  }
};
}
