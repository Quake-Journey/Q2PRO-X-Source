#!/usr/bin/env python3
"""Guard the UTF-8 <-> CP1251 boundary in the mod-profile modal.

The catalog stores and validates UTF-8.  Q2PRO-X inputField_t deliberately
stores one-byte CP1251 so the classic UI can edit Russian text.  Feeding either
representation directly into the other side produces the exact two player
regressions this guard covers: mojibake on prefill and "invalid characters"
after typing a valid Russian name.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "src/client/ui/modcfg_presets.c"


def fail(message: str) -> None:
    print(f"RED - {message}")
    raise SystemExit(1)


# Executable byte-level oracle for the reported failure, independent of C.
default_utf8 = "Настройки 1".encode("utf-8")
mojibake = default_utf8.decode("cp1251").encode("utf-8")
if mojibake == default_utf8:
    fail("the UTF-8-as-CP1251 mojibake oracle is broken")

typed_cp1251 = "Мои дефолты".encode("cp1251")
try:
    typed_cp1251.decode("utf-8", errors="strict")
except UnicodeDecodeError:
    pass
else:
    fail("the CP1251-as-UTF-8 rejection oracle is broken")

text = SOURCE.read_text(encoding="utf-8")

required = {
    "UTF-8 prefill conversion helper": r"static void mp_field_replace_utf8\s*\(",
    "CP1251 field export helper": r"static void mp_field_to_utf8\s*\(",
    "name validation adapter": r"static q2px_modcfg_result_t mp_validate_name_field\s*\(",
    "path validation adapter": r"static q2px_modcfg_result_t mp_validate_path_field\s*\(",
    "prefill enters through IF_TextEvent":
        r"mp_field_replace_utf8\(&s_name_field,\s*name_initial\)",
    "path prefill enters through IF_TextEvent":
        r"mp_field_replace_utf8\(&s_path_field,\s*path_initial\)",
    "Russian validation errors are localized":
        r"case Q2PX_MODCFG_ERR_NAME_CHARS:\s*return \"Название содержит недопустимые символы\"",
}
for label, pattern in required.items():
    if not re.search(pattern, text, re.S):
        fail(label + " is missing")

if "Q2PROX_ModCfgValidateName(\n            s_name_field.field.text" in text:
    fail("a CP1251 name field is still passed directly to the UTF-8 validator")
if "Q2PROX_ModCfgValidatePath(\n            s_path_field.field.text" in text:
    fail("a CP1251 path field is still passed directly to the UTF-8 validator")

# All three modal name actions (configure, save snapshot, rename) must use the
# same boundary adapter.  This count intentionally catches a future fourth
# direct validator call because the only production call is inside the helper.
if text.count("mp_validate_name_field(name, sizeof(name))") != 3:
    fail("not all three name actions use the UTF-8 validation adapter")
if text.count("Q2PROX_ModCfgValidateName(") != 1:
    fail("name validation bypasses the single encoding adapter")
if text.count("Q2PROX_ModCfgValidatePath(") != 1:
    fail("path validation bypasses the single encoding adapter")

print("GREEN - mod-config modal UTF-8/CP1251 boundary is explicit and complete")
sys.exit(0)
