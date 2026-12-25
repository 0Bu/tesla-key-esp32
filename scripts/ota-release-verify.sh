#!/usr/bin/env bash
# Read-only two-snapshot OTA channel & immutable Release byte verification for $ota-release-verify.
set -euo pipefail

ROOT=$(git rev-parse --show-toplevel)
cd "$ROOT"

# shellcheck source=/dev/null
. "$ROOT/scripts/lib-usb-flash.sh"
guard_github_env

for tool in git gh curl jq python3 esptool; do
  command -v "$tool" >/dev/null || { echo "REFUSING: missing required tool: $tool" >&2; exit 1; }
done

gh run list --workflow build.yml --branch main --limit 5 \
  --json databaseId,headSha,conclusion,displayTitle,createdAt \
  --jq '.[] | "\(.createdAt)  \(.conclusion)  \(.displayTitle)  (run \(.databaseId))"'

select_latest_immutable_release() {
  RELEASE_JSON=$(gh api repos/:owner/:repo/releases/latest)
  RELEASE_TAG=$(printf '%s' "$RELEASE_JSON" | jq -er \
    'select(.draft == false and .prerelease == false and .immutable == true) | .tag_name')
  [[ "$RELEASE_TAG" =~ ^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]] || {
    echo "REFUSING: latest Release tag is not canonical stable vX.Y.Z: $RELEASE_TAG" >&2; exit 1;
  }
  REL=${RELEASE_TAG#v}
  (( ${#REL} <= 31 )) || {
    echo "REFUSING: Release version exceeds the 31-byte app descriptor" >&2; exit 1;
  }
  SOURCE_SHA=$(gh api "repos/:owner/:repo/commits/$RELEASE_TAG" --jq .sha)
  [[ "$SOURCE_SHA" =~ ^[0-9a-f]{40}$ ]] || {
    echo "REFUSING: Release tag did not resolve to a full commit SHA" >&2; exit 1;
  }
  RELEASE_ID=$(printf '%s' "$RELEASE_JSON" | jq -er '.id | select(type == "number")')
}

release_asset_set() {
  jq -ecS --arg v "$REL" '
    ["tesla-key-esp32-" + $v + "-merged.bin",
     "tesla-key-esp32-s3-" + $v + "-merged.bin",
     "tesla-key-esp32-c3-" + $v + "-merged.bin",
     "tesla-key-esp32-c6-" + $v + "-merged.bin"] as $expected |
    [.assets[] | select(.name as $name | $expected | index($name)) |
      {id, name, size, digest}] | sort_by(.name) |
    if length == 4 and ([.[].name] | unique | length) == 4 and all(.[];
      (.id | type == "number") and (.size | type == "number" and . > 0) and
      (.digest | type == "string" and test("^sha256:[0-9a-f]{64}$")))
    then . else error("incomplete/unsafe merged Release asset set") end
  '
}

select_latest_immutable_release
printf 'Release %s -> %s\n' "$RELEASE_TAG" "$SOURCE_SHA"

SNAPSHOT=$(mktemp -d "${TMPDIR:-/tmp}/tesla-ota-snapshot.XXXXXX")
SITE="$SNAPSHOT/pages"
RELEASE="$SNAPSHOT/release"
mkdir -p "$SITE" "$RELEASE"
trap 'rm -rf -- "$SNAPSHOT"' EXIT HUP INT TERM

PAGES_JSON="$SNAPSHOT/pages-api.json"
gh api repos/:owner/:repo/pages > "$PAGES_JSON"
BASE=$(python3 scripts/check-pages-source.py "$PAGES_JSON" --print-url)
BASE=${BASE%/}
curl --connect-timeout 10 --max-time 60 -fsSL --retry 2 --retry-all-errors "$BASE/manifest.json" -o "$SITE/manifest.json"

FILES=(
  bootloader-esp32.bin partition-table-esp32.bin tesla-key-esp32.bin ota_data_initial-esp32.bin
  bootloader-esp32s3.bin partition-table-esp32s3.bin tesla-key-esp32-s3.bin ota_data_initial-esp32s3.bin
  bootloader-esp32c3.bin partition-table-esp32c3.bin tesla-key-esp32-c3.bin ota_data_initial-esp32c3.bin
  bootloader-esp32c6.bin partition-table-esp32c6.bin tesla-key-esp32-c6.bin ota_data_initial-esp32c6.bin
)
for file in "${FILES[@]}"; do
  curl --connect-timeout 10 --max-time 60 -fsSL --retry 2 --retry-all-errors "$BASE/$file" -o "$SITE/$file"
done

START_ASSET_SET=$(printf '%s' "$RELEASE_JSON" | release_asset_set) || {
  echo "REFUSING: Release lacks four unique digest-bound merged assets" >&2; exit 1;
}

download_release_asset() {
  local name="$1" row endpoint digest actual
  row=$(printf '%s' "$RELEASE_JSON" | jq -ec --arg name "$name" '
    [.assets[] | select(.name == $name)] |
    if length == 1 and .[0].size > 0 and
       (.[] | .digest | type == "string" and test("^sha256:[0-9a-f]{64}$")) then .[0]
    else error("missing, duplicate or empty Release asset: " + $name) end
  ') || { echo "REFUSING: invalid Release asset set for $name" >&2; exit 1; }
  endpoint=$(printf '%s' "$row" | jq -er \
    '.url | sub("^https://api.github.com/"; "") | select(length > 0)')
  digest=$(printf '%s' "$row" | jq -r '.digest // ""')
  gh api --allow-escape-sequences -H 'Accept: application/octet-stream' "$endpoint" \
    > "$RELEASE/$name"
  [[ -f "$RELEASE/$name" && ! -L "$RELEASE/$name" ]] || {
    echo "REFUSING: unsafe downloaded Release asset: $name" >&2; exit 1;
  }
  actual="sha256:$(file_sha256 "$RELEASE/$name")"
  [[ "$actual" == "$digest" ]] || {
    echo "REFUSING: GitHub asset digest mismatch for $name" >&2; exit 1;
  }
}

for asset in \
  "tesla-key-esp32-$REL-merged.bin" \
  "tesla-key-esp32-s3-$REL-merged.bin" \
  "tesla-key-esp32-c3-$REL-merged.bin" \
  "tesla-key-esp32-c6-$REL-merged.bin"; do
  download_release_asset "$asset"
done

python3 scripts/check-pages-manifest.py "$SITE" \
  --source-sha "$SOURCE_SHA" --version "$REL" --allow-missing-elf-sha256
python3 scripts/check-release-pages-bytes.py "$SITE" "$RELEASE" --version "$REL"
jq -r '.builds[] | .chipFamily + ": " +
  ([.parts[] | "\(.path)@\(.offset) \(.size)B \(.sha256)"] | join("  "))' \
  "$SITE/manifest.json"

while IFS=: read -r target family boot app; do
  python3 scripts/check-firmware-artifacts.py \
    --target "$target" --version "$REL" --signed-app \
    --bootloader "$SITE/$boot" --app "$SITE/$app" \
    --expected-public-key-digest scripts/ota-signing-public-key.sha256
  INFO=$(esptool image-info "$SITE/$app") || {
    echo "REFUSING: $app is not a valid ESP image" >&2; exit 1;
  }
  printf '%s\n' "$INFO" | grep -Fqx "Detected image type: $family" \
    && printf '%s\n' "$INFO" | grep -Fqx "App version: $REL" || {
      echo "REFUSING: $app target/version does not match $family/$REL" >&2; exit 1;
    }
  printf '%s -> %s / %s\n' "$app" "$family" "$REL"
done <<'APP_IMAGES'
esp32:ESP32:bootloader-esp32.bin:tesla-key-esp32.bin
esp32s3:ESP32-S3:bootloader-esp32s3.bin:tesla-key-esp32-s3.bin
esp32c3:ESP32-C3:bootloader-esp32c3.bin:tesla-key-esp32-c3.bin
esp32c6:ESP32-C6:bootloader-esp32c6.bin:tesla-key-esp32-c6.bin
APP_IMAGES

# Refuse a race in which a newer Release became authoritative or assets changed mid-check.
LATEST_RELEASE_JSON=$(gh api repos/:owner/:repo/releases/latest)
LATEST_RELEASE_TAG=$(printf '%s' "$LATEST_RELEASE_JSON" | jq -er \
  'select(.draft == false and .prerelease == false and .immutable == true) | .tag_name')
[[ "$LATEST_RELEASE_TAG" =~ ^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]] || {
  echo "REFUSING: latest Release tag changed to non-canonical value: $LATEST_RELEASE_TAG" >&2; exit 1;
}
LATEST_REL=${LATEST_RELEASE_TAG#v}
(( ${#LATEST_REL} <= 31 )) || {
  echo "REFUSING: latest Release version exceeds 31 bytes" >&2; exit 1;
}
LATEST_RELEASE_ID=$(printf '%s' "$LATEST_RELEASE_JSON" | jq -er \
  'select(.draft == false and .prerelease == false and .immutable == true) | .id')
END_ASSET_SET=$(printf '%s' "$LATEST_RELEASE_JSON" | release_asset_set) || {
  echo "REFUSING: latest Release asset set became incomplete" >&2; exit 1;
}
[[ "$LATEST_RELEASE_ID" == "$RELEASE_ID" && "$LATEST_REL" == "$REL" ]] || {
  echo "REFUSING: latest GitHub Release changed during verification" >&2; exit 1;
}
[[ "$END_ASSET_SET" == "$START_ASSET_SET" ]] || {
  echo "REFUSING: GitHub Release assets changed during verification" >&2; exit 1;
}
echo "ota-release-verify: PASS ($RELEASE_TAG / $SOURCE_SHA)"
