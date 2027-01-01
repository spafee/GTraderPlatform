#pragma once
#include <gtrader/execution_projection/counter_model_v1.hpp>
#include <gtrader/execution_projection/fix_frame_v1.hpp>
#include <limits>
#include <type_traits>

namespace gtrader::execution_projection::counter::fix {

inline std::optional<U> number(Text value) {
  if (value.empty()) return {};
  U n{};
  auto end=value.data()+value.size();
  auto r=std::from_chars(value.data(),end,n);
  if (r.ec!=std::errc{} || r.ptr!=end) return {};
  return n;
}
inline bool timestamp(Text t) {
  if ((t.size()!=17 && t.size()!=21) || t[8]!='-' || t[11]!=':' || t[14]!=':') return false;
  // Fixed-width decimal pairs. Check both digits before combining them:
  // an out-of-range byte must never carry into a neighbouring field.
  const auto pair=[&](unsigned i) {
    const auto a=unsigned(t[i]-'0'), b=unsigned(t[i+1]-'0');
    return a<10 && b<10 ? 10*a+b : 100u;
  };
  const auto century=pair(0), year=pair(2), month=pair(4), day=pair(6);
  if (century==100 || year==100 || month==100 || day==100 ||
      pair(9)>=24 || pair(12)>=60 || pair(15)>=60) return false;
  if (t.size()==21 && (t[17]!='.' || pair(18)==100 || unsigned(t[20]-'0')>=10)) return false;
  const auto date=((century*100+year)*100+month)*100+day;
  return contracts::TradingDayV1{1,1,date}.valid();
}

// FIX Qty/Price here are plain decimal strings. No exponent, locale,
// rounding or fallback to the nearest tick for an out-of-grid value.
inline std::optional<Amount> scaled(Text s,unsigned scale) {
  if (s.empty() || scale>9) return {};
  bool negative=s.front()=='-';
  if (negative) s.remove_prefix(1);
  auto dot=s.find('.');
  auto whole=number(s.substr(0,dot));
  if (!whole) return {};
  U value=*whole;
  Text fraction;
  if (dot!=Text::npos) {
    fraction=s.substr(dot+1);
    if (fraction.empty()) return {};
    while (fraction.ends_with('0')) fraction.remove_suffix(1);
    if (fraction.size()>scale) return {};
  }
  for (unsigned i=0;i<scale;++i) {
    char digit=i<fraction.size() ? fraction[i] : '0';
    if (digit<'0' || digit>'9' || value>(U(INT64_MAX)-U(digit-'0'))/10) return {};
    value=value*10+U(digit-'0');
  }
  if (value>U(INT64_MAX)) return {};
  return negative ? -Amount(value) : Amount(value);
}
inline std::optional<Amount> price(const Binding& b,Text s) {
  const auto& tick=b.reference.instrument.price_tick;
  auto n=scaled(s,tick.scale);
  if (!n || *n<=0 || tick.coefficient<=0 || *n%tick.coefficient) return {};
  auto units=*n/tick.coefficient;
  return units<=1'000'000'000 ? std::optional<Amount>(units) : std::nullopt;
}

inline bool add(Frame& f,unsigned tag,U value,Text prefix={}) {
  char digits[32]{};
  if (prefix.size()>10) return false;
  std::copy(prefix.begin(),prefix.end(),digits);
  auto out=std::to_chars(digits+prefix.size(),digits+sizeof(digits),value);
  return out.ec==std::errc{} && f.add(tag,{digits,std::size_t(out.ptr-digits)});
}
inline bool add_price(Frame& f,const Binding& b,Amount ticks) {
  const auto& d=b.reference.instrument.price_tick;
  if (!d.positive() || ticks<=0 || ticks>INT64_MAX/d.coefficient) return false;
  U n=U(ticks*d.coefficient);
  char buf[32]{};
  char* end=buf+sizeof(buf);
  auto p=end;
  for (unsigned i=0;i<d.scale;++i) {
    *--p=char('0'+n%10);
    n/=10;
  }
  if (d.scale) *--p='.';
  do { *--p=char('0'+n%10); n/=10; } while (n);
  return f.add(44,{p,std::size_t(end-p)});
}

// The peer profile and clocks are pinned by the offline driver. Input is
// borrowed only during login. No private credential material is accepted.
struct Login {
  Text response;
  Text (*utc)() noexcept{};
  U first_in{},first_out{},heartbeat{};
  unsigned tick_tag{},tradable_tag{}; // Negotiated FIX.4.4 security extensions.
};

class Session {
  Id sender_,target_;
  Text (*utc_)() noexcept{};
  U in_{},out_{};
  bool active_{};
  // Encode into the inactive buffer. A failed replace preserves both
  // the previous outbound bytes and the session sequence.
  std::array<Frame,2> frames_;
  unsigned current_frame_{};
protected:
  unsigned tick_tag_{},tradable_tag_{};
  void warm_output() const noexcept { frames_[current_frame_^1].warm_encode(); }
  bool inbound(const View& v,Text type) {
    if (!active_ || !v.valid() || v.get(35)!=type ||
        v.get(49)!=target_.view() || v.get(56)!=sender_.view() ||
        v.count(43) || v.count(97) || v.count(141) || v.count(115) || v.count(128) ||
        !timestamp(v.get(52)) || in_>=INT32_MAX || number(v.get(34))!=in_) {
      active_=false;
      return false;
    }
    ++in_;
    return true;
  }
  template<class Encode,class Commit=std::true_type>
  bool build(Text type,Encode encode,Commit commit={}) {
    if (!active_ || out_>=INT32_MAX) return false;
    const Text now=utc_();
    auto& tmp=frames_[current_frame_^1];
    if (!timestamp(now) || !tmp.start(type) || !tmp.add(49,sender_.view()) ||
        !tmp.add(56,target_.view()) || !add(tmp,34,out_) || !tmp.add(52,now) ||
        !encode(tmp,now) || !tmp.finish() || !commit()) return false;
    current_frame_^=1;
    ++out_;
    return true;
  }
  bool open(const Binding& b,const Login& l) {
    active_=false;
    if (b.vendor!=Vendor::Fix || !b.valid() || b.user==b.broker || b.cash_account!=b.investor ||
        !l.utc || !l.first_in || !l.first_out || !l.heartbeat || l.heartbeat>3600 ||
        l.tick_tag<5000 || l.tradable_tag<5000 || l.tick_tag==l.tradable_tag) return false;
    sender_=b.user;
    target_=b.broker;
    utc_=l.utc;
    in_=l.first_in;
    out_=l.first_out;
    tick_tag_=l.tick_tag;
    tradable_tag_=l.tradable_tag;
    active_=true;
    View v(l.response);
    if (!inbound(v,"A") || v.get(98)!="0" || number(v.get(108))!=l.heartbeat ||
        !build("A",[&](Frame& f,Text){ return f.add(98,"0") && add(f,108,l.heartbeat); }))
      active_=false;
    return active_;
  }
public:
  // Only a successful request produces a new observation. The previous
  // bytes remain available until the next accepted request.
  Text outbound() const { return active_ ? frames_[current_frame_].view() : Text{}; }
  U expected_inbound() const { return in_; }
};
}
