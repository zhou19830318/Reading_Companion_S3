#!/usr/bin/env bash
# Mirror the latest (or a given) OnePage GitHub Release firmware onto this relay
# server for device OTA:
#   /opt/reading-companion-relay/firmware/manifest.json
#   /opt/reading-companion-relay/firmware/onepage-{s3,c61}-firmware-<tag>.bin
#
# The manifest uses relative /firmware/*.bin paths; the device resolves them
# against the relay host that served manifest.json, so the same mirror works
# over both dev (http://<ip>:8080) and prod (https://<domain>).
#
# GitHub release downloads are often unreachable from mainland China, so the
# script fetches through a configurable proxy prefix (default gh-proxy.com).
# Set OTA_PROXY="" to download directly from github.com, or OTA_DIR to change
# the output directory.
#
# Usage:
#   sudo bash tools/sync-firmware.sh            # latest release
#   sudo bash tools/sync-firmware.sh v1.19.6    # specific tag
#   sudo bash tools/sync-firmware.sh --keep-only # prune old .bin files
set -euo pipefail

REPO=${OTA_REPO:-zhou19830318/Reading_Companion_S3}
OTA_DIR=${OTA_DIR:-/opt/reading-companion-relay/firmware}
PROXY=${OTA_PROXY-https://gh-proxy.com/}
KEEP_OLD=${KEEP_OLD:-0}
TAG=""
for arg in "$@"; do
    case "$arg" in
        --keep-only) KEEP_OLD=1 ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        v*) TAG="$arg" ;;
        *) echo "unknown argument: $arg" >&2; exit 2 ;;
    esac
done

mkdir -p "$OTA_DIR"

if [[ -z "$TAG" ]]; then
    # GitHub's REST API is fine from the server (the 60/h limit is per client
    # IP and this is one call per sync).
    API="https://api.github.com/repos/$REPO/releases/latest"
    TAG=$(curl -fsS --max-time 20 "$API" | python3 -c 'import json,sys; print(json.load(sys.stdin)["tag_name"])')
fi
[[ "$TAG" =~ ^v[0-9]+\.[0-9]+\.[0-9]+ ]] || { echo "invalid tag: $TAG" >&2; exit 1; }
VER=${TAG#v}

fetch() {
    local name=$1
    local url="https://github.com/$REPO/releases/download/$TAG/$name"
    if [[ -n "$PROXY" ]]; then
        url="${PROXY%/}/$url"
    fi
    local tmp="$OTA_DIR/.$name.tmp"
    echo "fetch $name ..."
    curl -fsSL --retry 2 --max-time 600 -o "$tmp" "$url"
    # Basic sanity: merged image starts with the ESP image magic 0xE9.
    python3 - "$tmp" <<'PY'
import sys
b = open(sys.argv[1], "rb").read(1)
if b != b"\xe9":
    raise SystemExit("not an ESP image: " + sys.argv[1])
PY
    mv -f "$tmp" "$OTA_DIR/$name"
}

S3_BIN="onepage-s3-firmware-$TAG.bin"
C61_BIN="onepage-c61-firmware-$TAG.bin"
fetch "$S3_BIN"
fetch "$C61_BIN"

cat > "$OTA_DIR/manifest.tmp" <<EOF
{
  "name": "OnePage",
  "version": "$VER",
  "new_install_prompt_erase": false,
  "builds": [
    {
      "chipFamily": "ESP32-S3",
      "parts": [
        {
          "path": "/firmware/$S3_BIN",
          "offset": 0
        }
      ]
    }
  ]
}
EOF
mv -f "$OTA_DIR/manifest.tmp" "$OTA_DIR/manifest.json"
chmod 644 "$OTA_DIR"/*.bin "$OTA_DIR/manifest.json" 2>/dev/null || true

if [[ "$KEEP_OLD" == "1" ]]; then
    find "$OTA_DIR" -maxdepth 1 -type f -name 'onepage-*-firmware-*.bin' \
        ! -name "$S3_BIN" ! -name "$C61_BIN" -delete
fi

echo "synced $TAG -> $OTA_DIR/manifest.json"
ls -lh "$OTA_DIR"
