#!/bin/sh
#
# Remove bizhub215-app for the current user.
#
#   scripts/uninstall.sh [~/Applications] [--purge]
#
# --purge also deletes the saved settings and spool
# (~/Library/Application Support/bizhub215).
#
set -u

PREFIX="$HOME/Applications"
PURGE=no
for arg in "$@"; do
  case "$arg" in
    --purge) PURGE=yes ;;
    *) PREFIX="$arg" ;;
  esac
done
APP="$PREFIX/bizhub215.app"
EXE="$APP/Contents/MacOS/bizhub215-app"

if lpstat -v bizhub_215 >/dev/null 2>&1; then
  lpadmin -x bizhub_215 && echo "Removed print queue bizhub_215."
fi

[ -x "$EXE" ] && "$EXE" unregister
pkill -f '/bizhub215.app/Contents/MacOS/bizhub215-app' 2>/dev/null || true

if [ -d "$APP" ]; then
  rm -rf "$APP"
  echo "Removed $APP"
fi

if [ "$PURGE" = yes ]; then
  rm -rf "$HOME/Library/Application Support/bizhub215"
  echo "Removed saved settings."
fi
