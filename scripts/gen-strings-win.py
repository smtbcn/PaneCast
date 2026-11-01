#!/usr/bin/env python3
"""PaneCast — Windows arayüzü metin kataloğunu Mac kaynağından üretir.

Mac yayıncısı iki dilli metinleri `Strings.swift` içinde tutuyor (her TextKey için `tr` ve
`en` şubesi). Windows arayüzünün **birebir** aynı metni kullanması isteniyor; elle kopyalama
zamanla sapar (aynı nedenle pencere filtresi de tek yere alınmıştı). Bu betik kaynağı
çözüp `src/sender-windows/src/StringsGen.h` üretir: aynı anahtarlar, aynı iki değer.

Kullanım: scripts/gen-strings-win.py [--check]
  --check : üretilen içerik diskteki dosyadan farklıysa 1 ile çık (CI/commit kancağı için).
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src/sender-macos/Sources/ATVMSender/Strings.swift"
OUT = ROOT / "src/sender-windows/src/StringsGen.h"

CASE_RE = re.compile(r'^\s*case\s+(\w+)\s*=\s*"([^"]+)"\s*$', re.M)
# `case .chipSource: return "Kaynak"` — Swift switch kolu; tek satır ya da ayrı satırlarda.
ARM_RE = re.compile(r'case\s+\.(?P<key>\w+)\s*:\s*return\s+(?P<val>"(?:[^"\\]|\\.)*")')
BLOCK_RE = re.compile(r'var\s+(?P<which>tr|en)\s*:\s*String\s*\{(?P<body>.*?)\n\s*\}\n', re.S)


def swift_to_c(s: str) -> str:
    """Swift dize sabitini C++ dize sabitine çevirir (\\n, \\", \\u{XXXX} dahil)."""
    inner = s[1:-1]
    # Swift'teki kaçışlar C++ ile büyük ölçüde aynı; tek fark \\u{XXXX} biçimi.
    def esc_u(m: re.Match[str]) -> str:
        cp = int(m.group(1), 16)
        return "".join(f"\\x{b:02x}" for b in chr(cp).encode("utf-8")) + '" "'

    inner = re.sub(r"\\u\{([0-9a-fA-F]{4,6})\}", esc_u, inner)
    # Swift ara satır birleştirmesi: "a" + "b" gibi ifadeler burada oluşmaz (tek satır).
    return '"' + inner + '"'


def parse(text: str) -> list[tuple[str, str, str, str]]:
    keys = CASE_RE.findall(text)
    order = [k for k, _ in keys]
    literal = dict(keys)
    arms: dict[str, dict[str, str]] = {"tr": {}, "en": {}}
    for block in BLOCK_RE.finditer(text):
        arms[block.group("which")] = {
            m.group("key"): m.group("val") for m in ARM_RE.finditer(block.group("body"))
        }
    missing = [k for k in order if k not in arms["tr"] or k not in arms["en"]]
    if missing:
        raise SystemExit(f"eksik çeviri kolu: {', '.join(missing[:8])}")
    return [(k, literal[k], arms["tr"][k], arms["en"][k]) for k in order]


def render(rows: list[tuple[str, str, str, str]]) -> str:
    entries = ",\n".join(
        "    {{{}, {}}}".format(swift_to_c(tr), swift_to_c(en)) for _, _, tr, en in rows
    )
    enum = ",\n".join(f"    {key}" for key, _, _, _ in rows)
    names = ",\n".join('        "{}"'.format(lit) for _, lit, _, _ in rows)
    return f"""// PaneCast — Windows yayıncısı: iki dilli metin kataloğu (ÜRETİLMİŞ DOSYA — elle düzenleme).
//
// Kaynak: src/sender-macos/Sources/ATVMSender/Strings.swift. Üreten: scripts/gen-strings-win.py
// (`--check` ile diskteki hali kaynakla karşılaştırılır). Amaç: Windows arayüzü Mac ile
// **aynı** metni kullanır; elle kopyalama zamanla sapardı.
#pragma once

#include <cstddef>

namespace atvm {{

enum class TextKey {{
{enum},
    kCount
}};

struct TextPair {{
    const char* tr;
    const char* en;
}};

inline constexpr TextPair kText[] = {{
{entries}
}};

/// `en=false` → Türkçe. Anahtarın ham değeri yalnız tanıda kullanılır (olay günlüğü).
inline const char* T(TextKey k, bool en) {{
    const size_t i = static_cast<size_t>(k);
    return i < std::size(kText) ? (en ? kText[i].en : kText[i].tr) : "?";
}}

inline const char* KeyName(TextKey k) {{
    static const char* const names[] = {{
{names}
    }};
    const size_t i = static_cast<size_t>(k);
    return i < std::size(names) ? names[i] : "?";
}}

}}  // namespace atvm
"""


def main() -> int:
    check = "--check" in sys.argv
    text = SRC.read_text(encoding="utf-8")
    rows = parse(text)
    out = render(rows)
    if check:
        if OUT.read_text(encoding="utf-8") != out:
            print("StringsGen.h bayat: scripts/gen-strings-win.py koş", file=sys.stderr)
            return 1
        print(f"güncel: {len(rows)} anahtar")
        return 0
    OUT.write_text(out, encoding="utf-8")
    print(f"{OUT.name} üretildi: {len(rows)} anahtar")
    return 0


if __name__ == "__main__":
    sys.exit(main())
