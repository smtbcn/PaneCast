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
    rows = [(k, literal[k], arms["tr"][k], arms["en"][k]) for k in order]
    rows = [win_wording(r) for r in rows]
    rows += [(k, k, f'"{tr}"', f'"{en}"') for k, (tr, en) in WIN_ONLY.items()]
    return rows


# Mac metinleri Apple'e özgü sözcükler taşıyor ("BU MAC'İN KARTI", "bu Mac'ten silindi").
# Windows yayıncısı PC'de koşuyor; aynı metni göstermek kullanıcıya yalan olur. Kaynak
# (Strings.swift) Mac için doğru olduğundan burada dokunulmaz — Windows üretimi sırasında
# anahtar bazında, tam ve denetlenebilir biçimde yeniden yazılır. Değerler Swift kaynak
# biçiminde yazılır (tırnaklı), böylece kaçış kuralları iki tarafta da aynı kalır.
WIN_WORDING: dict[str, tuple[str, str]] = {
    "netCellMac": ("BU BİLGİSAYARIN KARTI", "THIS PC'S NIC"),
    "evtForgetUnreachable": (
        "TV'ye ulaşılamadı (kapalı, adres değişmiş ya da kanal meşgul) — kayıt yalnız bu "
        "bilgisayardan siliniyor: %1$@",
        "Couldn't reach the TV (offline, address changed, or the channel is busy) — the "
        "record is deleted from this computer only: %1$@"),
    "evtForgetLocalOnly": (
        "Eşleşme bu bilgisayardan silindi: %1$@ — TV tarafı hâlâ hatırlıyor olabilir: "
        "TV'de uygulamayı açıp eşleşmeyi oradan da unut",
        "Pairing deleted from this computer: %1$@ — the TV may still remember it: open "
        "the app on the TV and forget the pairing there too"),
    "evtOrphanPairing": (
        "%1$@ TV'de eşleşmiş görünüyor ama bu bilgisayarda anahtarı yok — satıra çift "
        "tıkla, PIN'i yeniden gir",
        "%1$@ looks paired on the TV, but this computer has no key for it — double-click "
        "the row and enter the PIN again"),
    "cellTvThinksPaired": (
        "%1$@:%2$@ · TV eşleşmiş sayıyor, bu bilgisayarda anahtar yok · çift tıkla: PIN",
        "%1$@:%2$@ · the TV counts itself paired, this computer has no key · "
        "double-click: PIN"),
    # Mac metni "ayrı Space" ve TV ekranı modundan söz ediyor; Windows'ta pencere simge durumunda,
    # başka bir sanal masaüstünde ya da gizliyken yayın kesilmez, aynı pencere dönünce sürer.
    "statusWindowNotVisible": (
        "Yayınlanan pencere görünmüyor (simge durumunda ya da başka bir masaüstünde); yayın "
        "sürüyor, pencere geri gelince görüntü güncellenir",
        "The cast window isn't visible (minimized or on another desktop); the stream continues "
        "and the picture updates when the window comes back"),
    "tvPanelBody": (
        "Yayın başlayınca bilgisayara TV için ayrı bir ekran (1920x1080) eklenir. Pencerelerini "
        "bu ekrana taşıdığında TV'de görünür; ana ekranın olduğu gibi kalır. Yayın bitince ekran "
        "kendiliğinden kaldırılır. Ses: Pane Cast dışındaki bütün uygulamaların sesi TV'ye gider.",
        "When the stream starts, a separate display (1920x1080) is added to this computer for "
        "the TV. Move your windows onto it and they show on the TV; your main screen stays as "
        "it is. The display is removed when the stream ends. Audio: every app except Pane Cast "
        "plays on the TV."),
}


# Mac'te karşılığı olmayan, yalnız Windows arayüzünün gösterdiği metinler (anahtar sırası Mac
# anahtarlarından sonra gelir). Process loopback yalnız Windows'ta var: uygulama sesinin neden TV'ye
# gitmediğini söyleyen uyarılar burada tanımlanır.
WIN_ONLY: dict[str, tuple[str, str]] = {
    "audioUnavailable": (
        "Uygulama sesi yakalanamıyor (Windows sürümü desteklemiyor olabilir); yayın sessiz",
        "Can't capture app audio (this Windows version may not support it); the stream is silent"),
    "audioShell": (
        "Bu pencerenin sesi ayrılamıyor (Windows kabuğu); yayın sessiz",
        "This window's audio can't be isolated (Windows shell); the stream is silent"),
    "audioMixerMuted": (
        "Uygulama ses karıştırıcıda susturulmuş; TV de sessiz kalır",
        "The app is muted in the volume mixer; the TV stays silent too"),
    "pinRejected": (
        "PIN tutmadı — TV'de görünen YENİ kodu girin",
        "The PIN didn't match — enter the NEW code shown on the TV"),
    "pinBadFormat": (
        "PIN 6 rakam olmalı",
        "The PIN must be 6 digits"),
    "pinLocked": (
        "Çok fazla hatalı deneme: TV %1$@ sn kilitli",
        "Too many wrong attempts: the TV is locked for %1$@ s"),
    "pinExpired": (
        "PIN süresi doldu, TV bağlantıyı kapattı",
        "The PIN expired and the TV closed the connection"),
    "castConnectFailed": (
        "TV'ye bağlanılamadı: %1$@:%2$@",
        "Couldn't connect to the TV: %1$@:%2$@"),
    "castHelloRejected": (
        "Selamlama kabul edilmedi: %1$@",
        "The greeting was not accepted: %1$@"),
    "castProofFailed": (
        "Kanıt doğrulanamadı: %1$@",
        "Couldn't verify the proof: %1$@"),
    "castStartNotSent": (
        "Başlat komutu gönderilemedi",
        "Couldn't send the start command"),
    "castTvNoAnswer": (
        "TV yayını açmadı: yanıt yok",
        "The TV didn't open the stream: no answer"),
    "castTvNotOpened": (
        "TV yayını açmadı: %1$@",
        "The TV didn't open the stream: %1$@"),
    "evtPairRefusedCasting": (
        "Eşleşme reddi: yayın sürüyor",
        "Pairing refused: a stream is running"),
    "evtPairRefusedStarting": (
        "Eşleşme reddi: yayın kuruluyor",
        "Pairing refused: a stream is starting"),
    "statusSourceClosedHold": (
        "Kaynak pencere kapandı; son kare yayında",
        "The source window closed; the last frame stays on air"),
    "evtFindTvDone": (
        "TV Bul: %1$@ TV bulundu",
        "Find TV: %1$@ found"),
    "tvVirtualRow": (
        "Sanal TV ekranı · %1$@x%2$@ (yayında belirir)",
        "Virtual TV display · %1$@x%2$@ (appears when streaming)"),
    "tvVirtualRowOn": (
        "Sanal TV ekranı · %1$@ · %2$@x%3$@ (yayında)",
        "Virtual TV display · %1$@ · %2$@x%3$@ (streaming)"),
    "tvMapPending": (
        "TV ekranı %1$@x%2$@ (yayında belirir)",
        "TV display %1$@x%2$@ (appears when streaming)"),
    "tvMapList": (
        "Ekranlar soldan sağa: %1$@",
        "Displays left to right: %1$@"),
    "tvMapOff": (
        "TV ekranı şu an kapalı: Başlat'a bastığında bilgisayarda ayrı 1920x1080 bir ekran açılır, konumu buraya yazılır.",
        "The TV display is off right now: pressing Start adds a separate 1920x1080 display to this computer and its position is shown here."),
    "tvMapOnRight": (
        "%1$@ açık: tüm ekranların sağında. Pencereyi o ekrana sürükle (tam ekran da olur).",
        "%1$@ is on: to the right of all displays. Drag a window onto it (full screen works too)."),
    "tvMapOnLeft": (
        "%1$@ açık: tüm ekranların solunda. Pencereyi o ekrana sürükle (tam ekran da olur).",
        "%1$@ is on: to the left of all displays. Drag a window onto it (full screen works too)."),
    "tvMapOnTop": (
        "%1$@ açık: tüm ekranların üstünde. Pencereyi o ekrana sürükle (tam ekran da olur).",
        "%1$@ is on: above all displays. Drag a window onto it (full screen works too)."),
    "tvMapOnBottom": (
        "%1$@ açık: tüm ekranların altında. Pencereyi o ekrana sürükle (tam ekran da olur).",
        "%1$@ is on: below all displays. Drag a window onto it (full screen works too)."),
    "tvMapOnBetween": (
        "%1$@ açık: ekranların arasında (x=%2$@, y=%3$@). Pencereyi o ekrana sürükle (tam ekran da olur).",
        "%1$@ is on: between the displays (x=%2$@, y=%3$@). Drag a window onto it (full screen works too)."),
    "evtVdispOn": (
        "Sanal ekran açıldı: %1$@ %2$@x%3$@ @%4$@,%5$@",
        "Virtual display on: %1$@ %2$@x%3$@ @%4$@,%5$@"),
    "evtVdispOff": (
        "Sanal ekran kapandı",
        "Virtual display off"),
    "evtVdispFailed": (
        "Sanal ekran açılamadı (hata %1$@)",
        "Couldn't turn the virtual display on (error %1$@)"),
    "evtVdispCloned": (
        "Sanal ekran yinelenmiş düzende kaldı (ayrı ekran olmadı)",
        "The virtual display stayed in a duplicate layout (no separate display)"),
    "evtVdispFallback": (
        "Sanal ekran açılamadı; seçili monitör yayınlanıyor",
        "The virtual display couldn't be turned on; the selected monitor is cast instead"),
    "evtTaskbarHint": (
        "Görev çubuğu TV ekranında da görünüyor; Ayarlar › Görev çubuğu bölümünde "
        "'Görev çubuğunu tüm ekranlarda göster' kapatılabilir",
        "The taskbar also shows on the TV screen; you can turn off 'Show my taskbar on all "
        "displays' in Settings › Taskbar"),
    "tvScreenNoDriver": (
        "Sanal ekran sürücüsü kurulu değil; kurulum: README › TV ekranı sürücüsü. Şimdilik seçili monitör yayınlanır",
        "The virtual display driver isn't installed; setup: README › TV screen driver. The selected monitor is cast for now"),
}


def win_wording(row: tuple[str, str, str, str]) -> tuple[str, str, str, str]:
    key, lit, tr, en = row
    if key not in WIN_WORDING:
        return row
    new_tr, new_en = WIN_WORDING[key]
    return key, lit, f'"{new_tr}"', f'"{new_en}"'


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
