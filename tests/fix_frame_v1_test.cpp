#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/fix_frame_v1.hpp>
#include <cassert>
#include <string>
#include <type_traits>

using namespace gtrader::execution_projection::counter::fix;
static_assert(std::is_trivially_copyable_v<Frame> && std::is_trivially_copyable_v<View>);

namespace {
std::string wire(std::string text) {
  for (auto& c:text) if (c=='|') c=1;
  return text;
}

// Independently reframe malformed input so that semantic errors cannot
// pass just because the original checksum or body length changed.
std::string packet(std::string body,std::string length={}) {
  if (length.empty()) length=std::to_string(body.size());
  auto bytes=wire("8=FIX.4.4|9="+length+"|"+body);
  unsigned char checksum{};
  for (char c:bytes) checksum+=static_cast<unsigned char>(c);
  return bytes+"10="+std::to_string(1000+checksum).substr(1)+'\x01';
}

void reject(std::string_view input) {
  const View v(input);
  assert(!v.valid() && v.size()==0 && v.get(35).empty() && !v.count(8));
  assert(!v.count(268) && v.get(268).empty() && !v.count(9001) && v.get(9001).empty());
  assert(!v.at(0).tag && v.at(0).value.empty());
}

void vectors() {
  auto expected=wire("8=FIX.4.4|9=45|35=0|49=S|56=T|34=1|52=20241128-09:30:00.000|10=108|");
  Frame f;
  assert(!f.finish() && f.view().empty());
  assert(f.start("0") && f.add(49,"S") && f.add(56,"T") && f.add(34,"1") &&
         f.add(52,"20241128-09:30:00.000") && f.view().empty() && f.finish());
  assert(f.view()==expected);
  const auto saved=f;
  const View v(saved.view());
  assert(v.valid() && v.size()==8 && v.get(8)=="FIX.4.4" && v.get(9)=="45");
  assert(v.get(10)=="108" && v.at(5).tag==34 && v.at(5).value=="1" && !v.at(v.size()).tag);
  assert(!f.add(49,"A") && f.view().empty() && saved.view()==expected);
  for (std::size_t n=0;n<expected.size();++n) reject(std::string_view(expected).substr(0,n));
  for (std::size_t n=0;n<expected.size();++n) {
    auto damaged=expected;
    damaged[n]^=1;
    reject(damaged);
  }
  assert(f.start("U99") && f.finish());
  assert(f.view()==wire("8=FIX.4.4|9=7|35=U99|10=060|") && View(f.view()).valid());
  reject(packet("35=0|","4"));
  reject(packet("35=0|","6"));
  reject(expected+expected);
  reject(expected+"x");
  reject(wire("8=FIX.4.4|9=5|35=0|10=1234|"));
  reject(wire("8=FIX.4.4|9=5|35=0|10=999|"));
  reject(wire("8=FIX.4.4|9=4294967296|35=0|10=000|"));
  assert(f.start("AE") && f.add(58,"  x=y  ") && f.finish());
  assert(View(f.view()).get(58)=="  x=y  ");
}

void envelope() {
  // BodyLength is a decimal value. Preserve its spelling and the borrowed
  // slices even when the sender pads the length or uses the maximum tag.
  auto body=std::string("35=U1234567|1= |4294967295=x=y|");
  const auto length=std::string(25,'0')+std::to_string(body.size());
  const auto framed=packet(body,length);
  const View v(framed);
  assert(v.valid() && v.size()==6 && v.at(0).value.data()==framed.data()+2);
  assert(v.get(9)==length && v.get(35)=="U1234567" && v.at(3).value==" ");
  assert(v.get(4294967295U)=="x=y" && v.at(5).tag==10);
  assert(v.get(10).data()==framed.data()+framed.size()-4);
  for (auto wrong:{"-5","+5","5 "," 5","5x","4294967295","4294967296"})
    reject(packet("35=D|",wrong));
  for (auto invalid:{"35=A","35=123456789|","35=A|1=x","35=A|1=|","35=A|10=000|",
                     "35=A|4294967296=x|","35=A|99999999999=y|","35=A|0001=z|",
                     "35=A|1=ok|9=3|","35=A|1=z|8=FIX.4.4|","35=A|35=Z|"})
    reject(packet(invalid));
  // Include every prefix with the correct length and checksum, so a
  // truncated body cannot borrow its delimiter from tag 10.
  for (std::size_t i=0;i<body.size();++i)
    if (!i || body[i-1]!='|') reject(packet(body.substr(0,i)));
}

void groups() {
  auto expected=wire("8=FIX.4.4|9=101|35=W|49=S|56=T|34=17|52=20241128-09:30:00.001|"
                     "55=ES|268=2|269=0|270=24.5|271=2|269=1|270=24.75|271=4|10=240|");
  Frame f;
  f.warm_encode();
  assert(f.start("W") && f.add(49,"S") && f.add(56,"T") && f.add(34,"17") &&
         f.add(52,"20241128-09:30:00.001") && f.add(55,"ES") && f.add(268,"2") &&
         f.add(269,"0") && f.add(270,"24.5") && f.add(271,"2") &&
         f.add(269,"1") && f.add(270,"24.75") && f.add(271,"4") && f.finish());
  f.warm_encode();
  assert(f.view()==expected);
  const View v(expected);
  assert(v.valid() && v.get(35)=="W" && v.get(268)=="2" && v.count(269)==2 &&
         v.count(270)==2 && v.count(271)==2 && v.get(270).empty());
  assert(v.at(9).tag==269 && v.at(10).value=="24.5" && v.at(13).value=="24.75");
  assert(v.first_index(268)==8 && v.first_index(269)==9 && v.first_index(270)==10 &&
         v.first_index(9999)==v.size());
  const View invalid("invalid");
  assert(invalid.first_index(268)==invalid.size());
  const auto extended=packet("35=W|268=1|269=0|270=1|271=2|9001=3|");
  const View single(extended);
  assert(single.valid() && single.count(268)==1 && single.get(268)=="1" &&
         single.count(269)==1 && single.get(269)=="0" && single.count(9001)==1 &&
         single.get(9001)=="3" && single.get(267).empty() && !single.count(267));
  reject(packet("35=W|268=1|269=0|270=1|271=2|9001=3|9001=4|"));
  assert(f.start("V") && f.add(267,"2") && f.add(269,"0") && f.add(269,"1") &&
         f.add(146,"1") && f.add(55,"ES") && f.finish() && View(f.view()).valid());
  assert(f.start("W") && f.add(268,"1") && f.add(269,"0") && !f.finish());
  assert(f.view().empty());
  for (auto malformed:{"35=V|267=2|269=0|269=0|","35=W|268=1|269=0|271=3|270=2|",
                       "35=W|268=2|269=0|270=1|271=2|","35=W|268=1|269=0|270=1|271=2|269=1|",
                       "35=D|268=1|269=1|270=1|271=2|","35=V|267=3|269=0|269=1|269=2|",
                       "35=W|269=0|270=1|271=2|","35=W|268=0|","35=W|268=1|269=3|270=1|271=2|"})
    reject(packet(malformed));
}

void duplicate_tags() {
  // Exercise word boundaries and equal low bits across distinct tags.
  constexpr unsigned tags[]{1,63,64,65,127,128,191,192,255,256,257,266,272,9001,4294967295U};
  Frame f;
  const auto start=[&] {
    assert(f.start("W"));
    for (auto tag:tags) assert(f.add(tag,"x"));
    assert(f.add(268,"1") && f.add(269,"0") && f.add(270,"1") && f.add(271,"2"));
  };
  std::string body="35=W|";
  for (auto tag:tags) body+=std::to_string(tag)+"=x|";
  body+="268=1|269=0|270=1|271=2|";
  for (auto tag:tags) {
    start();
    assert(!f.add(tag,"y") && !f.finish() && f.view().empty());
    reject(packet(body+std::to_string(tag)+"=y|"));
  }
  start();
  assert(!f.add(268,"1"));
  reject(packet(body+"268=1|269=1|270=2|271=3|"));
  reject(packet("35=V|267=1|269=0|267=1|269=1|"));
  start();
  assert(f.finish() && f.view()==packet(body));
  const View v(f.view());
  assert(v.valid());
  for (auto tag:tags) assert(v.count(tag)==1 && v.get(tag)=="x");
}

void bad_fields() {
  for (auto malformed:{"35=A|49=1|49=2|","35=D|34=2|35=F|","35=0|10=000|","35=0|9=10|",
                       "35=D|8=FIX.4.4|","35=D|=3|","35=D|55=|","35=|","35=0|0=x|",
                       "35=D|054=1|","35=0|1a=1|","35=0|+1=2|","35=0|4294967296=1|",
                       "35=0|58=x\ry|","35=D|95=4|96=abcd|","35=0||","35=0|missing|","49=X|35=0|"})
    reject(packet(malformed));
  Frame f;
  assert(!f.start("") && !f.start("D=F"));
  assert(f.start("D") && f.add(11,"ord1") && !f.add(11,"ord2") && !f.finish());
  for (auto tag:{0U,8U,9U,10U,35U,95U,96U,270U})
    assert(f.start("D") && !f.add(tag,"x") && !f.finish());
  for (int byte:{0,1,9,10,13,31,127,128,255}) {
    auto value=std::string("ES")+char(byte)+"54=1";
    assert(f.start("D") && !f.add(55,value) && !f.finish() && f.view().empty());
    if (byte!=1) reject(packet("35=D|55="+value+"|"));
  }
}

void tag_boundaries() {
  // Exercise each digit and the separator on both sides of the
  // three-digit boundary. BodyLength and CheckSum stay valid.
  for (std::string digits:{"1","12","123","1234","4294967295"}) {
    const auto bytes=packet("35=D|"+digits+"=x|");
    const View v(bytes);
    assert(v.valid() && std::to_string(v.at(3).tag)==digits && v.at(3).value=="x");
    for (std::size_t i=0;i<digits.size();++i) {
      auto broken=digits;
      broken[i]=':';
      reject(packet("35=D|"+broken+"=x|"));
    }
    reject(packet("35=D|"+digits+"x|"));
    reject(packet("35=D|"+digits));
  }
  reject(packet("35=D|"+std::string(4000,'9')+"=x|"));
}

void checksums() {
  std::string bytes(max_bytes+1,'x');
  unsigned sum{};
  for (std::size_t n=0;n<=max_bytes;++n) {
    bytes[n]=static_cast<char>(n);
    if (n) sum+=static_cast<unsigned char>(bytes[n]);
    assert(detail::checksum({bytes.data()+1,n})==sum%256);
  }
}

// Compare against an independently formatted wire image, including the
// last legal character of the frame and the transition to extension tags.
void tag_widths() {
  Frame f;
  for (unsigned tag:{1U,7U,11U,49U,99U,100U,101U,207U,262U,272U,999U,
                     1000U,9001U,10000U,4294967295U}) {
    const auto digits=std::to_string(tag);
    const auto tail=digits+"=x|";
    const std::string fill(max_bytes-33-tail.size(),'p');
    assert(f.start("D") && f.add(58,fill) && f.add(tag,"x") && f.finish());
    const auto expected=packet("35=D|58="+fill+"|"+tail);
    assert(expected.size()==max_bytes && f.view()==expected);
    const View v(f.view());
    assert(v.valid() && v.at(4).tag==tag && v.get(tag)=="x");
    assert(f.start("D") && f.add(58,fill+"q") && !f.add(tag,"x"));
    assert(!f.finish() && f.view().empty());
  }
}

void limits() {
  Frame f;
  std::string value(max_bytes-33,'x');
  assert(f.start("D") && f.add(58,value) && f.finish());
  assert(f.view().size()==max_bytes && View(f.view()).valid());
  const View full(f.view());
  const auto copy=full;
  assert(copy.get(58)==value && copy.at(3).value==value);
  assert(copy.at(copy.size()-1).value.data()+4==f.view().data()+max_bytes);
  assert(copy.at(copy.size()).value.empty());
  const auto saved=f;
  assert(f.start("0") && f.view().empty() && f.finish());
  assert(f.view()==packet("35=0|") && saved.view()==packet("35=D|58="+value+"|"));
  value.push_back('x');
  assert(f.start("D") && !f.add(58,value) && !f.finish() && f.view().empty());
  reject(packet("35=D|58="+value+"|"));
  std::string body="35=D|";
  for (unsigned i=0;i<max_fields-4;++i) body+=std::to_string(5000+i)+"=x|";
  auto complete=packet(body);
  assert(View(complete).valid() && View(complete).size()==max_fields);
  reject(packet(body+"6000=x|"));
  assert(f.start("D"));
  for (unsigned i=0;i<max_fields-4;++i) assert(f.add(5000+i,"x"));
  assert(!f.add(6000,"x") && !f.finish());
}

void copy_written_prefix() {
  Frame original;
  assert(original.start("D") && original.add(55,"ES") &&
         original.add(9001,"one"));
  original.warm_encode();
  Frame copied=original;
  assert(!copied.add(9001,"duplicate"));
  copied=original;
  assert(copied.add(9002,"two") && copied.finish());
  const View view(copied.view());
  assert(view.valid() && view.get(9001)=="one" && view.get(9002)=="two");
  View assigned("invalid");
  assigned=view;
  assert(assigned.valid() && assigned.at(4).value=="one" &&
         assigned.get(9002)=="two");
  assert(original.add(9003,"three") && original.finish());
  assert(View(original.view()).get(9002).empty());
}
}

int main() {
  vectors();
  envelope();
  groups();
  duplicate_tags();
  bad_fields();
  tag_boundaries();
  checksums();
  tag_widths();
  limits();
  copy_written_prefix();
}
