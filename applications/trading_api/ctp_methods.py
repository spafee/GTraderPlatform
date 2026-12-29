"""Generate only unsupported method overrides against the customer's exact SDK."""
from pathlib import Path
import re
import sys

source = Path(sys.argv[1]).read_bytes().decode("latin1")
supported = {
    "Join", "ReqAuthenticate", "ReqUserLogin", "ReqUserLogout",
    "ReqSettlementInfoConfirm", "ReqOrderInsert", "ReqOrderAction",
    "ReqQryOrder", "ReqQryTrade", "ReqQryInvestorPosition",
    "ReqQryTradingAccount", "ReqQryInstrument",
}
methods = dict(re.findall(r"virtual\s+int\s+(\w+)\s*\(([^()]*)\)\s*=\s*0\s*;", source))
if not supported <= methods.keys():
    raise SystemExit("Unknown ThostFtdcTraderApi.h signatures")
with Path(sys.argv[2]).open("w", encoding="ascii") as out:
    if re.search(r"CreateFtdcTraderApi\([^)]*bool", source):
        print("#define GTRADER_CTP_PRODUCTION_FLAG 1", file=out)
    if re.search(r"SubscribePrivateTopic\([^)]*nSeqNo", source):
        print("#define GTRADER_CTP_SEQUENCE 1", file=out)
    for name, parameters in methods.items():
        if name not in supported:
            print(f"int {name}({parameters}) override {{ return -4; }}", file=out)
    # Mark absent financial data explicitly, including version-specific fields.
    structs = Path(sys.argv[1]).with_name("ThostFtdcUserApiStruct.h").read_bytes().decode("latin1")
    for short in ("InvestorPosition", "Instrument"):
        name = f"CThostFtdc{short}Field"
        body = re.search(r"struct\s+" + name + r"\s*\{([^}]*)\}", structs).group(1)
        fields = re.findall(r"TThostFtdc(?:Money|Price|Ratio)Type\s+(\w+)\s*;", body)
        if not fields:
            raise SystemExit("Unknown financial fields in " + name)
        print(f"static void unavailable({name}& row) {{", file=out)
        for field in fields:
            print(f"  row.{field} = DBL_MAX;", file=out)
        print("}", file=out)
