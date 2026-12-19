"""只核对恢复字段文档，不验证柜台查询能力或程序行为。"""
import csv
from io import StringIO
from pathlib import Path


def verify(fields, adapter):
    header, *rows = csv.reader(StringIO(fields))
    if len(header) != 7 or header[:2] != ["分类", "业务数据"] or len(rows) != 44:
        raise ValueError("CSV 应有 7 列、44 项，前两列为分类和业务数据")
    categories = ["柜台恢复"] * 17 + ["可重建"] * 12 + ["独立保存"] * 11 + ["可舍弃"] * 4
    section = adapter.partition("## 44 项逐项复核\n")[2].partition("\n## ")[0]
    count, category = 0, ""
    for line in section.splitlines():
        if not line.startswith("|"):
            continue
        number, name, note = (cell.strip() for cell in line.strip("|").split("|"))
        if number == "编号":
            category = name
            continue
        if number == "---":
            continue
        count += 1
        if count > 44 or number != str(count):
            raise ValueError(f"第 {count} 项编号异常，读到 {number}")
        row = rows[count - 1]
        expected = categories[count - 1]
        if (len(row) != 7 or not name or not note or row[:2] != [expected, name]
                or category != expected + "的业务数据"):
            raise ValueError(f"第 {count} 项应属{expected}，CSV {row[:2]}，说明表 {category} / {name}")
        if count == 25:
            for key in ("STR2", "STP2", "intent_id", "event_id"):
                if key not in row[5] or key not in note:
                    raise ValueError(f"第 25 项收据键说明缺少 {key}")
    if count != 44:
        raise ValueError(f"说明表应有 44 项，读到 {count} 项")


if __name__ == "__main__":
    docs = Path(__file__).resolve().parents[2]
    verify((docs / "interfaces/COUNTER_RECOVERY_FIELDS_V1.csv").read_text(encoding="utf-8"),
           (docs / "architecture/COUNTER-RECOVERY-ADAPTER.md").read_text(encoding="utf-8"))
    print("仅文档核对通过，44 项业务数据的编号、名称、分类一致。")
