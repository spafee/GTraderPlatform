"""Bind each SDK request to an implemented handler or a typed negative reply."""
from pathlib import Path
import re
import sys

from ctp_contract import check_values, playback

header, output = map(Path, sys.argv[1:])
source = header.read_bytes().decode("latin1")
src = Path(__file__).parent / "src"
handlers = "\n".join((src / name).read_text(encoding="utf-8") for name in (
    "ctp_trader.cpp", "ctp_parked.inc", "ctp_notices.inc", "ctp_empty_queries.inc", "ctp_reference.inc"))
empty = {"Req" + suffix for suffix in re.findall(
    r"^\s*REQUEST\((\w+),", (src / "ctp_empty_queries.inc").read_text(), re.M)}
implemented = {"Req" + suffix for suffix in re.findall(r"^\s*REQUEST\((\w+),", handlers, re.M)}
api = dict(re.findall(r"virtual\s+(?:int|void|const char\s*\*)\s*(\w+)\s*\(([^()]*)\)\s*=\s*0\s*;", source))
spi = dict(re.findall(r"virtual\s+void\s+(On\w+)\s*\(([^()]*)\)\s*\{", source))
if implemented - api.keys() - {"ReqQryUserSession"} or "OnRspUserLogin" not in spi:
    raise SystemExit("Unrecognized CTP SDK declarations")
requests = {k: v for k, v in api.items() if k.startswith("Req")}
login = {"ReqUserLoginWithCaptcha", "ReqUserLoginWithText", "ReqUserLoginWithOTP"}
replies = {k: "OnRspUserLogin" if k in login else "OnRsp" + k[3:] for k in requests}
unsupported = requests.keys() - implemented
system_info = {k for k in api if k.endswith("UserSystemInfo")}
with output.open("w", encoding="ascii") as out:
    if re.search(r"CreateFtdcTraderApi\([^)]*bool", source):
        print("#define GTRADER_CTP_PRODUCTION_FLAG 1", file=out)
    if re.search(r"SubscribePrivateTopic\([^)]*nSeqNo", source):
        print("#define GTRADER_CTP_SEQUENCE 1", file=out)
    if "ReqQryUserSession" in requests:
        print("#define GTRADER_CTP_USER_SESSION 1", file=out)
    for name in sorted(system_info):
        param = api[name].split("*")[0].strip()
        print(f"int {name}({param}*) override {{ return -4; }}", file=out)
    for name in sorted(unsupported):
        param = requests[name].split("*")[0].strip()
        callback = replies[name]
        if callback not in spi:
            raise SystemExit(f"Missing response for {name}")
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

# Exercise every rejected request through the published SDK, including the
# three alternative login methods sharing the same response type.
with output.with_name("ctp_negative.inc").open("w", encoding="ascii") as out:
    callbacks = sorted({replies[k] for k in unsupported})
    print("void submitAll() {", file=out)
    for index, name in enumerate(sorted(unsupported), 1):
        param = requests[name].split("*")[0].strip()
        print(f"  {{ {param} r{{}}; assert(api->{name}(&r, {index}) == 0); }}", file=out)
    print("}", file=out)
    print(f"const int expected[{len(unsupported)}] = {{", file=out)
    print(",".join(str(callbacks.index(replies[k])) for k in sorted(unsupported)), "};", file=out)
    for index, method in enumerate(callbacks):
        param = spi[method].split("*")[0].strip()
        print(f"""void {method}({param}* r, CThostFtdcRspInfoField* e, int id, bool last) override {{
  assert(!r && e && e->ErrorID && last && id == next && expected[next-1] == {index});
  if (++next == {len(unsupported)+1}) done.set_value();
}}""", file=out)

check_values(header, output)
replay = playback(spi, output)

with output.with_name("ctp_interfaces.md").open("w", encoding="utf-8") as out:
    print(f"# CTP 离线接口清单\n\n{len(api)} 个 API 虚方法，{len(spi)} 个原版 SPI 回调。"
          f"{len(requests)} 个请求中，{len(requests)-len(unsupported)} 个处理离线请求（含 {len(empty)} 个空集合查询），"
          f"{len(unsupported)} 个明确返回异步不可用。\n", file=out)
    print("| API | 输入结构体 | SPI | 输出结构体 | 离线行为 | 只读回放 |\n|---|---|---|---|---|---|", file=out)
    for name, method in replies.items():
        state = "异步不可用" if name in unsupported else "空集合查询" if name in empty else "离线处理"
        print(f"| {name} | {api[name].split('*')[0]} | {method} | {spi[method].split('*')[0]} | {state} | Replay{method[2:]} |", file=out)
    print("\n## 其他 API 方法\n", file=out)
    for name in sorted(api.keys() - requests.keys()):
        print("- " + name + ("（不支持）" if name in system_info else ""), file=out)
    print("\n## 其他 SPI 方法\n", file=out)
    for name in sorted(spi.keys() - set(replies.values())):
        status = "离线事件" if "->" + name + "(" in handlers else "仅 SDK 声明"
        if name in replay:
            status = ("离线事件及回放" if status == "离线事件" else "仅回放") + " · Replay" + name[2:]
        print(f"- {name}（{status}）", file=out)
    print("\n## 扩展 SPI\n\n- OnRtnTradingAccount\n- OnRtnInvestorPosition", file=out)
