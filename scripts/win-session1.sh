#!/usr/bin/env bash
# PaneCast — Windows teşhis aracını kullanıcının masaüstü oturumunda (Session 1) koşar.
#
# Neden bu betik var: SSH ile açılan süreç Session 0'da kalıyor; orada WGC yakalama
# `0x80070424` veriyor, D2D hedefleri açılamıyor ve EnumWindows boş dönüyor (ölçüldü).
# Dolayısıyla gerçek pencere yayını ve arayüz yalnız kullanıcının oturumunda ölçülebilir.
#
# Kullanım: scripts/win-session1.sh <exe-adi> ["<argümanlar>"]
#   scripts/win-session1.sh mediaProbe "600 --codec 1"
#   scripts/win-session1.sh winApp "--autocast"
# Çalıştırma %USERPROFILE%\panecast-build içindeki exe'yi hedefler; stdout geri döner.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
[[ -f "$ROOT/scripts/env.local.sh" ]] && source "$ROOT/scripts/env.local.sh"
HOST="${WIN_HOST:-}"
[[ -n "$HOST" ]] || { echo "WIN_HOST tanımsız: scripts/env.local.sh (gitignore) içine yaz."; exit 2; }
[[ $# -ge 1 ]] || { echo "kullanım: $0 <exe-adi> [\"<argümanlar>\"]"; exit 2; }

NAME="$1"
shift
# "cmd:<komut>" biçiminde çağrılırsa exe değil verilen komut koşar (medya açmak gibi).
CMDLINE=""
if [[ "$NAME" == cmd:* ]]; then CMDLINE="${NAME#cmd:}"; fi
ARGS="${1:-''}"
if [[ $# -gt 0 ]]; then shift; fi
TIMEOUT="${TIMEOUT:-150}"

scp -q "$ROOT/src/sender-windows/tools/run-session1.ps1" "$HOST:run-session1.ps1"
if [[ -n "$CMDLINE" ]]; then
  ssh "$HOST" "powershell -NoProfile -ExecutionPolicy Bypass -File \$env:USERPROFILE\\run-session1.ps1 -Exe C:\\Users\\default.exe -CmdLine \"$CMDLINE\" -TimeoutSec $TIMEOUT"
else
  ssh "$HOST" "powershell -NoProfile -ExecutionPolicy Bypass -File \$env:USERPROFILE\\run-session1.ps1 -Exe \"\$env:USERPROFILE\\panecast-build\\$NAME.exe\" -CmdArgs \"$ARGS\" -TimeoutSec $TIMEOUT"
fi
