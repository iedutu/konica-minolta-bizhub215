#!/bin/sh
#
# Install bizhub215-app for the current user; no administrator rights needed.
#
#   scripts/install.sh build/bizhub215.app [~/Applications]
#
# 1. copies the app to ~/Applications,
# 2. registers it as a login item (SMAppService), which starts the service,
# 3. adds the "bizhub_215" print queue (driverless IPP Everywhere).
#
# The scanner needs no setup: Image Capture and Preview find it by themselves.
#
set -eu

SRC="${1:?usage: install.sh path/to/bizhub215.app [prefix]}"
PREFIX="${2:-$HOME/Applications}"
APP="$PREFIX/bizhub215.app"
EXE="$APP/Contents/MacOS/bizhub215-app"
QUEUE=bizhub_215
URI=ipp://localhost:8215/ipp/print

[ -d "$SRC/Contents" ] || { echo "No app bundle at $SRC" >&2; exit 1; }

# Stop a running copy (any location) so the new one can take the USB device and ports.
# macOS ties a login item to the exact code signature of the build that
# registered it; an ad-hoc signed rebuild must be unregistered first, and
# Background Task Management needs a moment to forget it, else launchd
# refuses the new build ("Launch Constraint Violation").
if [ -x "$EXE" ]; then
  "$EXE" unregister >/dev/null 2>&1 || true
  sleep 5
fi
pkill -f '/bizhub215.app/Contents/MacOS/bizhub215-app' 2>/dev/null || true
for i in 1 2 3 4 5 6 7 8 9 10; do
  pgrep -f '/bizhub215.app/Contents/MacOS/bizhub215-app' >/dev/null 2>&1 || break
  sleep 1
done

mkdir -p "$PREFIX"
rm -rf "$APP"
ditto "$SRC" "$APP"
touch "$APP"	# so Finder and the Dock refresh the cached icon
echo "Installed $APP"

# Register the copied bundle (it must stay in place from now on).  launchd
# sometimes keeps a stale record of a replaced bundle; one more
# unregister/register round fixes that.
wait_service() {
  for i in $(seq 1 "$1"); do
    curl -s -o /dev/null -m 2 http://localhost:8215/ && return 0
    printf '.'
    sleep 1
  done
  return 1
}

"$EXE" unregister >/dev/null 2>&1 || true
sleep 3
if ! "$EXE" register; then
  echo "Turn on \"bizhub 215\" in System Settings > General > Login Items, then run this script again." >&2
  exit 2
fi

printf 'Waiting for the service'
if ! wait_service 15; then
  "$EXE" unregister >/dev/null 2>&1 || true
  sleep 5
  "$EXE" register >/dev/null
  wait_service 20 || true
fi
echo
if ! curl -s -o /dev/null -m 2 http://localhost:8215/; then
  echo
  echo "The service did not start; see: log show --last 5m --predicate 'process == \"bizhub215-app\"'" >&2
  exit 1
fi

if lpstat -v "$QUEUE" >/dev/null 2>&1; then
  echo "Print queue $QUEUE already exists."
else
  lpadmin -p "$QUEUE" -D "KONICA MINOLTA bizhub 215" -L "USB" -v "$URI" -m everywhere -E
  echo "Added print queue $QUEUE."
fi

echo "Done. Print from any app; scan with Image Capture or Preview (File > Import from Scanner)."
