#!/usr/bin/env python3
"""PaneCast — Windows ikon kaynağını Mac ikonundan üretir (marka çift kopya olmasın).

Girdi: src/sender-macos/Resources/AppIcon.icns (izlenen tek ikon kaynağı).
Çıktı: src/sender-windows/res/PaneCast.ico — tek 256x256 girdi, PNG gömülü ICO.
ICO'nun PNG taşıyan biçimi geçerlidir ve 256 kare için önerilen yoldur (BMP+maske yerine).

Kullanım: scripts/gen-win-icon.py [--check]
"""
from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ICNS = ROOT / "src/sender-macos/Resources/AppIcon.icns"
OUT = ROOT / "src/sender-windows/res/PaneCast.ico"
SIZE = 256


def png_from_icns() -> bytes:
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "icon.png"
        subprocess.run(
            ["sips", "-s", "format", "png", "-Z", str(SIZE), str(ICNS), "--out", str(p)],
            check=True, capture_output=True,
        )
        return p.read_bytes()


def wrap_ico(png: bytes) -> bytes:
    # ICONDIR: ayırt edici 0, tür 1 (ikon), bir girdi.
    # Girdi: genişlik/yükseklik 0 = 256; renk 0; planes/bpp 1/32; ofset 6+16.
    w = h = 0 if SIZE == 256 else SIZE
    entry = struct.pack("<BBBBHHII", w, h, 0, 0, 1, 32, len(png), 6 + 16)
    return struct.pack("<HHH", 0, 1, 1) + entry + png


def main() -> int:
    if not ICNS.exists():
        print(f"ikon kaynağı yok: {ICNS}", file=sys.stderr)
        return 1
    ico = wrap_ico(png_from_icns())
    if "--check" in sys.argv:
        if not OUT.exists() or OUT.read_bytes() != ico:
            print("PaneCast.ico bayat: scripts/gen-win-icon.py koş", file=sys.stderr)
            return 1
        print("güncel")
        return 0
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(ico)
    print(f"{OUT.relative_to(ROOT)} üretildi: {len(ico)} bayt ({SIZE}x{SIZE} PNG gömülü)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
