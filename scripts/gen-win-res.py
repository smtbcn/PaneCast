#!/usr/bin/env python3
"""PaneCast — Windows kaynak dosyasını (ikon + VERSIONINFO) VERSION'dan üretir.

Sürüm tek kaynakta duruyor (kökteki VERSION); rc'ye makro geçirmek PowerShell alıntısında
kırılgan olduğu için dosya burada üretiliyor. `--check` ile diskteki hali VERSION ile
karşılaştırılır (bayat kalırsa CI/commit reddetsin).

Kullanım: scripts/gen-win-res.py [--check]
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VERSION = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
OUT = ROOT / "src/sender-windows/res/winApp.rc"
HDR = ROOT / "src/sender-windows/res/appRes.h"

if not re.fullmatch(r"\d+\.\d+\.\d+", VERSION):
    raise SystemExit(f"beklenmeyen VERSION içeriği: {VERSION!r}")
num = ",".join(f"{int(x)}" for x in VERSION.split(".")) + ",0"

# İkimiz de (rc derleyicisi ve C++ kodu) aynı numarayı kullanmak zorunda: kod `LoadIconW`
# ile kaynağı adlandırmak istiyor. Numara iki yere yazılıp sapmasın diye tek üretimin çıktısı.
HEADER = """// PaneCast — Windows kaynak kimlikleri (ÜRETİLMİŞ DOSYA — elle düzenleme).
//
// Üreten: scripts/gen-win-res.py. res/winApp.rc ve C++ kodu aynı numarayı buradan okur.
#pragma once

#define IDI_PANECAST 101
"""

BODY = f"""// PaneCast — Windows sürüm kaynağı: ikon + VERSIONINFO (ÜRETİLMİŞ DOSYA — elle düzenleme).
//
// Üreten: scripts/gen-win-res.py, tek kaynak kökteki VERSION. AGENTS.md kuralı: sürüm
// basılmadan Windows artefaktı "etiketli" sayılmaz — bu dosya o eksiği kapatır.
#include <windows.h>
#include "appRes.h"

IDI_PANECAST ICON "PaneCast.ico"

VS_VERSION_INFO VERSIONINFO
 FILEVERSION {num}
 PRODUCTVERSION {num}
 FILEFLAGSMASK 0x3fL
 FILEFLAGS 0x0L
 FILEOS VOS_NT_WINDOWS32
 FILETYPE VFT_APP
 FILESUBTYPE 0x0L
BEGIN
    BLOCK "StringFileInfo"
    BEGIN
        BLOCK "040904b0"
        BEGIN
            VALUE "CompanyName",      "Pane Cast"
            VALUE "FileDescription",  "Pane Cast Windows sender"
            VALUE "FileVersion",      "{VERSION}"
            VALUE "InternalName",     "PaneCast"
            VALUE "OriginalFilename", "PaneCast.exe"
            VALUE "ProductName",      "Pane Cast"
            VALUE "ProductVersion",   "{VERSION}"
        END
    END
    BLOCK "VarFileInfo"
    BEGIN
        VALUE "Translation", 0x0409, 1200
    END
END
"""


def main() -> int:
    if "--check" in sys.argv:
        stale = (not OUT.exists() or OUT.read_text(encoding="utf-8") != BODY
                 or not HDR.exists() or HDR.read_text(encoding="utf-8") != HEADER)
        if stale:
            print("winApp.rc/appRes.h bayat: scripts/gen-win-res.py koş", file=sys.stderr)
            return 1
        print(f"güncel: {VERSION}")
        return 0
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(BODY, encoding="utf-8")
    HDR.write_text(HEADER, encoding="utf-8")
    print(f"{OUT.relative_to(ROOT)} üretildi: sürüm {VERSION}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
