#!/bin/sh
# Drops to PUID:PGID (or 10420:10420 when neither is set). Only the config
# folder is chowned and written; music folders are never touched.
set -eu
CONFIG=${FIDENNE_CONFIG_DIR:-/config}

# Existing install: no FIDENNE_MUSIC_ROOTS, no settings.json yet, but the old
# config folder (library.db) and /music are there. Keep its folder.
if [ -z "${FIDENNE_MUSIC_ROOTS:-}" ] && [ ! -e "$CONFIG/settings.json" ] &&
   [ -f "$CONFIG/library.db" ] && [ -d /music ]; then
  export FIDENNE_MUSIC_ROOTS=/music
  echo "fidenne-core: existing install found; using FIDENNE_MUSIC_ROOTS=/music"
fi

if [ "$(id -u)" = "0" ]; then
  HAS_PUID=0
  if [ -n "${PUID:-}" ]; then HAS_PUID=1; fi
  if [ -n "${PUID:-}" ] || [ -n "${PGID:-}" ]; then
    UID_VAL=${PUID:-1000}
    GID_VAL=${PGID:-1000}
    case "$UID_VAL$GID_VAL" in *[!0-9]*) echo "PUID and PGID must be numbers" >&2; exit 64 ;; esac
  else
    UID_VAL=10420
    GID_VAL=10420
  fi
  mkdir -p "$CONFIG"
  OWNER=$(stat -c '%u:%g' "$CONFIG" 2>/dev/null || true)
  if [ "$OWNER" != "$UID_VAL:$GID_VAL" ]; then
    chown -R "$UID_VAL:$GID_VAL" "$CONFIG"
  fi
  # CAP_DAC_READ_SEARCH is capability 2 (0x04): the last hex digit of CapBnd has bit 2.
  CAPBND=$(sed -n 's/^CapBnd:[[:space:]]*//p' /proc/self/status 2>/dev/null | tr -d '[:space:]' || true)
  CAP_READ_SEARCH=0
  case "$CAPBND" in
    *[4567cdefCDEF]) CAP_READ_SEARCH=1 ;;
  esac
  if [ "$CAP_READ_SEARCH" = "1" ] && [ "$HAS_PUID" = "0" ]; then
    exec setpriv --reuid="$UID_VAL" --regid="$GID_VAL" --clear-groups \
      --inh-caps=+dac_read_search --ambient-caps=+dac_read_search \
      --no-new-privs -- "$@"
  fi
  exec setpriv --reuid="$UID_VAL" --regid="$GID_VAL" --clear-groups --no-new-privs -- "$@"
fi
exec "$@"
