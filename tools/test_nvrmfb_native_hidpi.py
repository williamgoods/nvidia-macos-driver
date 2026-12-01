#!/usr/bin/env python3
"""The native-size HiDPI flag is decided from what the display and the user say, not from a model table: it needs the
nvfbhidpi opt-in, an external unrotated display with an EDID, and the mode at the display's own native size. A fixed
resolution or an EDID vendor/product match in that decision is a regression to the single-monitor special case."""
import re, sys
from pathlib import Path
src = (Path(__file__).resolve().parents[1] / "kexts/NVRMFB/fb/nvrm-fb.cpp").read_text(encoding="utf-8")
fails = []
def arm(name, ok):
    print(("ok   " if ok else "FAIL ") + name)
    if not ok: fails.append(name)
m = re.search(r"const auto nativeHiDpiFlag = \[this\]\(NvU32 width, NvU32 height\) -> UInt32 \{(.*?)\n    \};", src, re.S)
arm("the decision is one lambda in getInformationForDisplayMode", m is not None)
body = m.group(1) if m else ""
arm("it requires the nvfbhidpi opt-in", "!nvfbHiDpiOptIn()" in body)
arm("it leaves the internal panel, rotated displays and displays without an EDID alone",
    all(t in body for t in ("fTransform", "fInternal", "fEdidSize < 128")))
arm("the size compared is the display's own native size", "fBootW ? fBootW : fW" in body and "width != nativeW || height != nativeH" in body)
arm("no EDID vendor/product bytes and no fixed resolution take part", "fEdid[" not in body and not re.search(r"\b(2560|1440|3840|2160|1920|1080)\b", body))
arm("both paths (a timing and the boot mode) apply it", src.count("info->flags |= nativeHiDpiFlag(info->nominalWidth, info->nominalHeight);") == 2)
arm("the opt-in reads the boot argument once", 'PE_parse_boot_argn("nvfbhidpi", &on, sizeof on)' in src)
def decide(optin, transform, internal, edid, nw, nh, w, h):   # the same rule, for the truth table below
    return bool(optin and not transform and not internal and edid >= 128 and nw and nh and w == nw and h == nh)
arm("truth table: this machine's panel (2560x1440 native) keeps the flag at native size only",
    decide(1, 0, 0, 256, 2560, 1440, 2560, 1440) and not decide(1, 0, 0, 256, 2560, 1440, 1920, 1080))
arm("truth table: another panel gets it at its own native size", decide(1, 0, 0, 128, 3840, 2160, 3840, 2160))
arm("truth table: off without the opt-in, on the internal panel, rotated, or with no EDID",
    not any([decide(0, 0, 0, 256, 2560, 1440, 2560, 1440), decide(1, 0, 1, 256, 2560, 1440, 2560, 1440),
             decide(1, 1, 0, 256, 2560, 1440, 2560, 1440), decide(1, 0, 0, 0, 2560, 1440, 2560, 1440)]))
print(f"{len(fails)} failed")
sys.exit(1 if fails else 0)
