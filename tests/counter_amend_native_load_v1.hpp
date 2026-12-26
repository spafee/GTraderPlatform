#pragma once
#include "counter_routes_fixture_v1.hpp"
#include <initializer_list>
#include <span>

namespace gtrader::execution_projection::counter {

// Offline receiver for the amendment workload. The initial batch issues
// exactly one insert per order before the first modify request.
template<class F> struct NativeAmendLoadV1 {
  using Lane=RouteFixtureV1<F>;
  using Bridge=typename Lane::Bridge;
  static constexpr Vendor vendor=Lane::vendor;

private:
  static bool expected(const Amend& a,U seq) {
    return seq && seq<=50000 && a.id==700000+seq && a.revision==1 &&
        (a.lots==3 || a.lots==4) && a.limit_ticks==99 &&
        a.reference==Lane::reference(vendor==Vendor::Cqg ? 100000+seq : seq);
  }

  // RouteFixtureV1::binding(i) pairs instrument 99+i with account DU(i+1).
  // Use the normalized input, never the adapter's output, for this identity.
  static Id ibkr_account(const Bridge& g) {
    const auto* q=g.latest();
    if (!q || q->instrument<99 || q->instrument-99>=999999) return {};
    return Lane::reference(1+(q->instrument-99),"DU");
  }

  // Validate an entire WebAPI 2.303 ClientMsg independently of CqgMessage.
  // All lengths fit one byte. Only the request ID uses a variable width.
  static bool cqg_received(std::span<const std::uint8_t> wire,U request,
                           Text original,Text next,U lots) {
    std::size_t i=0;
    const auto byte=[&](U n) { return i<wire.size() && wire[i++]==n; };
    const auto bytes=[&](std::initializer_list<unsigned> values) {
      for (auto v:values) if (!byte(v)) return false;
      return true;
    };
    const auto field=[&](unsigned tag,Text value) {
      if (!byte(tag) || !byte(value.size())) return false;
      for (unsigned char c:value) if (!byte(c)) return false;
      return true;
    };
    if (wire.size()<3 || !byte(26) || !byte(wire.size()-2) || !byte(8)) return false;
    while (request>=128) {
      if (!byte((request&127)|128)) return false;
      request>>=7;
    }
    // OrderRequest.modify_order: order ID, signed account 17, old and new
    // client IDs, signed price 2475, timestamp 1732800600 and changed qty.
    return byte(request) && byte(26) && byte(lots==3 ? 43 : 38) &&
        field(10,original) && bytes({16,34}) && field(26,original) && field(34,next) &&
        bytes({72,214,38,146,1,6,8,216,224,161,186,6}) &&
        (lots==4 || bytes({186,1,2,8,6})) &&
        bytes({184,1,1}) && i==wire.size(); // is_automated and no other operation
  }

public:
  static bool received(const Bridge& g,const Amend& a,U seq,U rounds) {
    if (!expected(a,seq) || seq>rounds || rounds>50000) return false;
    const auto& ref=a.reference;
    const auto& p=g.protocol();
    if constexpr (vendor==Vendor::Cqg) {
      const auto original=Lane::reference(seq);
      return cqg_received(p.outgoing.data(),rounds+seq,original.view(),ref.view(),a.lots);
    } else if constexpr (vendor==Vendor::Ibkr) {
      const auto& r=p.amendment;
      return r.order_ref==ref && r.order_id==int(seq) &&
          r.client_id==17 && r.account && r.account==ibkr_account(g) && r.contract==F::contract() &&
          r.action.view()=="BUY" && r.order_type.view()=="LMT" && r.tif.view()=="DAY" &&
          r.total==a.lots && r.limit==24.75 && !p.action.order_id;
#ifdef GTRADER_COUNTER_ALL_NATIVE
    } else if constexpr (vendor==Vendor::Ctp) {
      const auto& r=p.amendment;
      return r.ActionFlag==THOST_FTDC_AF_Modify &&
          r.RequestID==int(rounds+seq) && r.OrderActionRef==int(a.id) &&
          r.FrontID==3 && r.SessionID==4 && offline::read(r.BrokerID)=="9999" &&
          offline::read(r.InvestorID)=="invest" && offline::read(r.UserID)=="user" &&
          offline::read(r.ExchangeID)=="SHFE" && offline::read(r.InstrumentID)=="rb2501" &&
          offline::read(r.OrderRef)==ref.view() && offline::read(r.OrderSysID)==ref.view() &&
          r.LimitPrice==19.8 && r.VolumeChange==int(a.lots)-4 && !p.action.ActionFlag;
    } else if constexpr (vendor==Vendor::Tap) {
      const auto& x=p.amendment;
      const auto& r=x.ReqData;
      return x.ServerFlag=='S' && offline::read(x.OrderNo)==ref.view() &&
          offline::read(r.RefString)==ref.view() && offline::read(r.AccountNo)=="invest" &&
          offline::read(r.ExchangeNo)=="CME" && offline::read(r.CommodityNo)=="ES" &&
          r.CommodityType==ITapTrade::TAPI_COMMODITY_TYPE_FUTURES &&
          offline::read(r.ContractNo)=="2412" && r.OrderSide==ITapTrade::TAPI_SIDE_BUY &&
          r.PositionEffect==ITapTrade::TAPI_PositionEffect_OPEN &&
          r.OrderType==ITapTrade::TAPI_ORDER_TYPE_LIMIT &&
          r.TimeInForce==ITapTrade::TAPI_ORDER_TIMEINFORCE_GFD &&
          r.OrderQty==a.lots && r.OrderPrice==24.75 && !p.action.ServerFlag;
#endif
    } else return false;
  }

  static bool accept(Bridge& g,const Amend& a,U seq,U conn,U now) {
    if (!expected(a,seq)) return false;
    const auto original=Lane::reference(seq);
    auto row=F::order(a.reference.view(),original.view(),State::Working,0);
    if constexpr (vendor==Vendor::Cqg) {
      row.order_id=Lane::reference(200000+seq);
      row.orig_cl_order_id=original;
      row.qty={static_cast<Amount>(a.lots),0};
      row.scaled_limit_price=2475;
      return g.amend_report(conn,{row,9,original,a.reference,0,a.id},now)==AmendResult::Accepted;
    } else if constexpr (vendor==Vendor::Ibkr) {
      row.terms.account=ibkr_account(g);
      row.terms.total=row.remaining=a.lots;
      row.terms.limit=24.75;
      return g.amend_report(conn,{a.id,row},now)==AmendResult::Accepted;
#ifdef GTRADER_COUNTER_ALL_NATIVE
    } else if constexpr (vendor==Vendor::Ctp) {
      row.VolumeTotalOriginal=row.VolumeTotal=int(a.lots);
      row.LimitPrice=19.8;
      return g.amend_report(conn,{int(a.id),row,0},now)==AmendResult::Accepted;
    } else if constexpr (vendor==Vendor::Tap) {
      row.OrderQty=static_cast<ITapTrade::TAPIUINT32>(a.lots);
      row.OrderPrice=24.75;
      return g.amend_report(conn,{a.id,ITapTrade::APIORDER_MODIFY,row,0},now)==AmendResult::Accepted;
#endif
    } else return false;
  }

  static bool fill(Bridge& g,const Amend& a,U seq,U conn,U now) {
    if (!expected(a,seq)) return false;
    const auto ref=Lane::reference(seq);
    // Fixture trade prices are 99 ticks on all four instruments.
    auto row=F::trade(a.reference.view(),ref.view(),ref.view(),a.lots);
    if constexpr (vendor==Vendor::Cqg) row.order_id=Lane::reference(200000+seq);
    if constexpr (vendor==Vendor::Ibkr) row.account=ibkr_account(g);
    return g.trade(conn,row,now)==Outcome::Applied;
  }
};
}
