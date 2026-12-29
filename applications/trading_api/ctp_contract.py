"""Generate C++ checks and read-only push playback for the selected client SDK."""
import re


def check_values(header, output):
    text = header.with_name("ThostFtdcUserApiDataType.h").read_bytes().decode("latin1")
    values = dict(re.findall(r"^\s*#define\s+(THOST_FTDC_\w+)[ \t]+('[^']+')", text, re.M))
    resume = re.search(r"enum\s+THOST_TE_RESUME_TYPE\s*\{([^}]*)\}", text).group(1)
    modes = re.findall(r"THOST_TERT_\w+", resume)
    if not values or modes[:4] != ["THOST_TERT_RESTART", "THOST_TERT_RESUME",
                                  "THOST_TERT_QUICK", "THOST_TERT_NONE"]:
        raise SystemExit("Unrecognized SDK value declarations")
    with output.with_name("ctp_values.inc").open("w", encoding="ascii") as out:
        # Compare multi-character literals as tokens. Evaluating them as
        # integers would make the result implementation-defined.
        print("#define CTP_STRING_INNER(x) #x\n#define CTP_STRING(x) CTP_STRING_INNER(x)", file=out)
        for name, value in values.items():
            if len(value) == 3:
                print(f"static_assert({name} == {value});", file=out)
            else:
                print(f'static_assert(std::string_view(CTP_STRING({name})) == "{value}");', file=out)
        print("#undef CTP_STRING\n#undef CTP_STRING_INNER", file=out)
        for i, mode in enumerate(modes):
            print(f"static_assert({mode} == {i});", file=out)
    with output.with_name("ctp_values.tsv").open("w", encoding="ascii") as out:
        print("Name\tValue", file=out)
        for key, value in sorted(values.items()):
            print(f"{key}\t{value}", file=out)
        for i, mode in enumerate(modes):
            print(f"{mode}\t{i}", file=out)


def playback(spi, output):
    # A separate interface avoids changing either original CTP vtable.
    events = {k: v for k, v in spi.items()
              if k.startswith(("OnRtn", "OnErrRtn", "OnRsp")) or k == "OnHeartBeatWarning"}
    with output.with_name("ThostFtdcTraderReplay.h").open("w", encoding="ascii") as public, \
            output.with_name("ctp_replay.inc").open("w", encoding="ascii") as impl, \
            output.with_name("ctp_replay_test.inc").open("w", encoding="ascii") as test:
        print("""#pragma once
#include <ThostFtdcTraderApi.h>
// Obtain via dynamic_cast from a matching sim://replay API. Borrowed object.
class CThostFtdcTraderReplay {
protected:
  ~CThostFtdcTraderReplay() = default;
public:""", file=public)
        calls = []
        for i, (name, params) in enumerate(events.items(), 1):
            method = "Replay" + name[2:]
            args, captures, forward, fixtures, inputs, checks = [], [], [], [], [], []
            for j, param in enumerate(params.split(",")):
                key = f"p{j}"
                match = re.fullmatch(r"\s*(CThostFtdc\w+Field)\s*\*\s*\w+\s*", param)
                if match:
                    typ = match.group(1)
                    args.append(f"{typ}* {key}")
                    captures.append(f"{key} = snapshot({key})")
                    forward.append(f"{key} ? &*{key} : nullptr")
                    fixtures.append(f"{typ} {key}{{}};")
                    inputs.append("&" + key)
                    checks.append(key)
                    if typ == "CThostFtdcRspInfoField":
                        fixtures.append(f"{key}.ErrorID = {i};")
                        checks.append(f"{key}->ErrorID == {i}")
                    if name == "OnRtnTrade":
                        fixtures.append(f"{key}.Volume = 7;")
                        checks.append(f"{key}->Volume == 7")
                else:
                    typ = param.strip().split()[0]
                    if typ not in ("int", "bool"):
                        raise ValueError(param)
                    args.append(f"{typ} {key}")
                    captures.append(key)
                    forward.append(key)
                    inputs.append("true" if typ == "bool" else str(i))
                    checks.append(key if typ == "bool" else f"{key} == {i}")
            signature = ", ".join(args)
            print(f"  virtual int {method}({signature}) = 0;", file=public)
            print(f"""int {method}({signature}) override {{
  return enqueue([this, {', '.join(captures)}]() mutable {{
    spi->{name}({', '.join(forward)});
  }}, true);
}}""", file=impl)
            calls.append(f"  {{ {' '.join(fixtures)} submit([&] {{ return replay->{method}({', '.join(inputs)}); }}); }}")
            print(f"""void {name}({signature}) override {{
  assert(++received == {i} && {' && '.join(checks)});
  if (received == {len(events)}) done.set_value();
}}""", file=test)
        print("};", file=public)
        print("void feed(CThostFtdcTraderReplay* replay) {", *calls, "}", sep="\n", file=test)
    return events
