"""Bind each SDK request to an implemented handler or a typed negative reply."""
from pathlib import Path
import re
import sys

from ctp_contract import check_values, playback

header, output = map(Path, sys.argv[1:])
source = header.read_bytes().decode("latin1")
src = Path(__file__).parent / "src"
handlers = "\n".join(path.read_text(encoding="utf-8") for path in
                     [src / "ctp_trader.cpp", *sorted(src.glob("ctp_*.inc"))])
implemented = {"Req" + suffix for pair in re.findall(
    r"^\s*(?:REQUEST\((\w+),|// CUSTOM_REQUEST\((\w+)\))", handlers, re.M)
    for suffix in pair if suffix}
api = dict(re.findall(r"virtual\s+(?:int|void|const char\s*\*)\s*(\w+)\s*\(([^()]*)\)\s*=\s*0\s*;", source))
spi = dict(re.findall(r"virtual\s+void\s+(On\w+)\s*\(([^()]*)\)\s*\{", source))
optional = {"ReqQryUserSession", "ReqGenSMSCode", "ReqSpdApply", "ReqSpdApplyAction", "ReqQrySpdApply",
            "ReqHedgeCfm", "ReqHedgeCfmAction", "ReqQryHedgeCfm"}
if implemented - api.keys() - optional or "OnRspUserLogin" not in spi:
    raise SystemExit("Unrecognized CTP SDK declarations")
requests = {k: v for k, v in api.items() if k.startswith("Req")}
login = {"ReqUserLoginWithCaptcha", "ReqUserLoginWithText", "ReqUserLoginWithOTP"}
replies = {k: "OnRspUserLogin" if k in login else "OnRsp" + k[3:] for k in requests}
for request, callback in replies.items():
    if callback not in spi:
        raise SystemExit(f"Missing response for {request}")
unsupported = requests.keys() - implemented
system_info = {k for k in api if k.endswith("UserSystemInfo")}
with output.with_name("ctp_features.inc").open("w", encoding="ascii") as out:
    for req, feature in [("ReqQryUserSession", "USER_SESSION"), ("ReqGenSMSCode", "SMS"), ("ReqSpdApply", "SPD")]:
        if req in requests:
            print(f"#define GTRADER_CTP_{feature} 1", file=out)
with output.open("w", encoding="ascii") as out:
    print('#include "ctp_features.inc"', file=out)
    if re.search(r"CreateFtdcTraderApi\([^)]*bool", source):
        print("#define GTRADER_CTP_PRODUCTION_FLAG 1", file=out)
    if re.search(r"SubscribePrivateTopic\([^)]*nSeqNo", source):
        print("#define GTRADER_CTP_SEQUENCE 1", file=out)
    for name in sorted(system_info):
        param = api[name].split("*")[0].strip()
        print(f"int {name}({param}*) override {{ return -4; }}", file=out)
    for name in sorted(unsupported):
        param = requests[name].split("*")[0].strip()
        callback = replies[name]
        print(f"""int {name}({param}* r, int id) override {{
  return rejectRequest(r, id, [](CThostFtdcTraderSpi& s, CThostFtdcRspInfoField* e, int n) {{
    s.{callback}(nullptr, e, n, true);
  }});
}}""", file=out)
    structs = header.with_name("ThostFtdcUserApiStruct.h").read_bytes().decode("latin1")
    body = re.search(r"struct\s+CThostFtdcInstrumentField\s*\{([^}]*)\}", structs).group(1)
    fields = re.findall(r"TThostFtdc(?:Money|Price|Ratio)Type\s+(\w+)\s*;", body)
    if not fields:
        raise SystemExit("Unknown financial fields in CThostFtdcInstrumentField")
    print("static void unavailable(CThostFtdcInstrumentField& row) {", file=out)
    for field in fields:
        print(f"  row.{field} = DBL_MAX;", file=out)
    print("}", file=out)

# Every empty request before login must fail on the matching SPI, including
# the three alternative login methods sharing one response type.
with output.with_name("ctp_negative.inc").open("w", encoding="ascii") as out:
    callbacks = sorted({replies[k] for k in requests})
    print("void submitAll() {", file=out)
    for name in requests:
        print(f"  assert(api->{name}(nullptr, 1) == -1);", file=out)
    for index, name in enumerate(sorted(requests), 1):
        param = requests[name].split("*")[0].strip()
        print(f"  {{ {param} r{{}}; assert(api->{name}(&r, {index}) == 0); }}", file=out)
    print("}", file=out)
    print(f"const int expected[{len(requests)}] = {{", file=out)
    print(",".join(str(callbacks.index(replies[k])) for k in sorted(requests)), "};", file=out)
    for index, method in enumerate(callbacks):
        param = spi[method].split("*")[0].strip()
        print(f"""void {method}({param}*, CThostFtdcRspInfoField* e, int id, bool last) override {{
  assert(e && e->ErrorID && last && id == next && expected[next-1] == {index});
  if (++next == {len(requests)+1}) done.set_value();
}}""", file=out)

check_values(header, output)
replay = playback(spi, output)

with output.with_name("ctp_interfaces.md").open("w", encoding="utf-8") as out:
    print(f"# CTP 离线接口清单\n\n{len(api)} 个 API 虚方法，{len(spi)} 个原版 SPI 回调。"
          f"{len(requests)} 个请求中，{len(requests)-len(unsupported)} 个有离线处理逻辑，"
          f"{len(unsupported)} 个明确返回异步不可用。\n", file=out)
    print("| API | 输入结构体 | SPI | 输出结构体 | 离线行为 | 只读回放 |\n|---|---|---|---|---|---|", file=out)
    for name, method in replies.items():
        state = "异步不可用" if name in unsupported else "离线处理"
        print(f"| {name} | {api[name].split('*')[0]} | {method} | {spi[method].split('*')[0]} | {state} | Replay{method[2:]} |", file=out)
    print("\n## 其他 API 方法\n", file=out)
    for name in sorted(api.keys() - requests.keys()):
        print("- " + name + ("（不支持）" if name in system_info else ""), file=out)
    print("\n## 其他 SPI 方法\n", file=out)
    for name in sorted(spi.keys() - set(replies.values())):
        event = "->" + name + "(" in handlers or "&CThostFtdcTraderSpi::" + name in handlers
        status = "离线事件" if event else "仅 SDK 声明"
        if name in replay:
            status = ("离线事件及回放" if status == "离线事件" else "仅回放") + " · Replay" + name[2:]
        print(f"- {name}（{status}）", file=out)
    print("\n## 扩展 SPI\n\n- OnRtnTradingAccount\n- OnRtnInvestorPosition", file=out)
