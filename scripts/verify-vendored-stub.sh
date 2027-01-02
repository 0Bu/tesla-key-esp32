#!/usr/bin/env bash
# Verify the immutable npm source contract and exact locally served esp-flasher-stub bytes
# across all four supported targets (esp32, esp32c3, esp32c6, esp32s3).
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
version=2.2.0
tarball_url="https://registry.npmjs.org/esp-flasher-stub/-/esp-flasher-stub-${version}.tgz"
expected_sri='sha512-bkoFZf/BJV9cYqZdP4T+ktzGlMr6Y0OpMWEHkhL7BCLqrzjA7pve4PXASIRyYWQlMm7RHkKdrULyrEBJB+llaw=='
expected_esp32_sha256=0ea454861cdbbad67126a96a1231dd8fe86554eda528e1c1ad5740e054576d5d
expected_esp32c3_sha256=f7a743c914f8c79e59f2aa5d534f34216129ef7006d710986390017ad2c3923d
expected_esp32c6_sha256=f377445743bd1a85a479b0901dbc7bba49441a45bc3c4c8a5ff90ababfa1cfbd
expected_esp32s3_sha256=02363c2674ee9d8df3d2087ae3e68a3090b6cba14fa85c7c75c78c5d11e97ede
expected_apache_sha256=3caf7db4e38f3b3a5e6eb3d7004473188e03f2e18129a0da6289a02c012d7277
expected_mit_sha256=de9c9e7b2f939f909b27eea39630893885604c8cde7de4a822b53cb37d0036a0

vendor_dir="$repo_root/docs/vendor"
stub_esp32="$vendor_dir/esp-flasher-stub-${version}-esp32.json"
stub_esp32c3="$vendor_dir/esp-flasher-stub-${version}-esp32c3.json"
stub_esp32c6="$vendor_dir/esp-flasher-stub-${version}-esp32c6.json"
stub_esp32s3="$vendor_dir/esp-flasher-stub-${version}-esp32s3.json"
license_apache="$vendor_dir/esp-flasher-stub-${version}.LICENSE-APACHE"
license_mit="$vendor_dir/esp-flasher-stub-${version}.LICENSE-MIT"
flasher_mjs="$repo_root/docs/esp-serial-flasher.mjs"
improv_serial_mjs="$repo_root/docs/improv-serial.mjs"
bootstrap_mjs="$repo_root/docs/installer-bootstrap.mjs"
web_installer_mjs="$repo_root/docs/web-installer.mjs"
serial_release_mjs="$repo_root/docs/serial-port-release.mjs"
index_html="$repo_root/docs/index.html"
third_party_md="$repo_root/docs/THIRD_PARTY.md"

sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'
  else shasum -a 256 "$1" | awk '{print $1}'; fi
}

[[ -d "$vendor_dir" && ! -L "$vendor_dir" ]] || { echo "missing/unsafe vendor directory: $vendor_dir" >&2; exit 1; }

for path in "$stub_esp32" "$stub_esp32c3" "$stub_esp32c6" "$stub_esp32s3" \
            "$license_apache" "$license_mit" "$flasher_mjs" "$improv_serial_mjs" "$bootstrap_mjs" \
            "$web_installer_mjs" "$serial_release_mjs" "$index_html" "$third_party_md"; do
  [[ -f "$path" && ! -L "$path" ]] || { echo "missing/unsafe vendored or installer file: $path" >&2; exit 1; }
done

[[ "$(sha256 "$stub_esp32")" == "$expected_esp32_sha256" ]] || {
  echo "vendored esp-flasher-stub esp32.json hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$stub_esp32c3")" == "$expected_esp32c3_sha256" ]] || {
  echo "vendored esp-flasher-stub esp32c3.json hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$stub_esp32c6")" == "$expected_esp32c6_sha256" ]] || {
  echo "vendored esp-flasher-stub esp32c6.json hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$stub_esp32s3")" == "$expected_esp32s3_sha256" ]] || {
  echo "vendored esp-flasher-stub esp32s3.json hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$license_apache")" == "$expected_apache_sha256" ]] || {
  echo "vendored esp-flasher-stub Apache license hash mismatch" >&2; exit 1;
}
[[ "$(sha256 "$license_mit")" == "$expected_mit_sha256" ]] || {
  echo "vendored esp-flasher-stub MIT license hash mismatch" >&2; exit 1;
}

# Reject stale stub versions and any leftover esptool-js or pako artifacts in docs/vendor.
expected_vendor_files="$(printf '%s\n' \
  "esp-flasher-stub-${version}-esp32.json" \
  "esp-flasher-stub-${version}-esp32c3.json" \
  "esp-flasher-stub-${version}-esp32c6.json" \
  "esp-flasher-stub-${version}-esp32s3.json" \
  "esp-flasher-stub-${version}.LICENSE-APACHE" \
  "esp-flasher-stub-${version}.LICENSE-MIT" | LC_ALL=C sort)"
actual_vendor_files="$(find "$vendor_dir" -mindepth 1 -maxdepth 1 -exec basename {} \; | LC_ALL=C sort)"
[[ "$actual_vendor_files" == "$expected_vendor_files" ]] || {
  echo "unexpected files in docs/vendor:" >&2
  printf '%s\n' "$actual_vendor_files" >&2
  exit 1;
}

grep -Fq "export const ESP_FLASHER_STUB_VERSION = \"${version}\";" "$flasher_mjs" || {
  echo "docs/esp-serial-flasher.mjs ESP_FLASHER_STUB_VERSION differs from ${version}" >&2; exit 1;
}
verify_chip_pin() {
  local chip="$1" pin="$2"
  awk -v path="stubPath: \`./vendor/esp-flasher-stub-\${ESP_FLASHER_STUB_VERSION}-${chip}.json\`," \
      -v sha="stubSha256: \"${pin}\"" '
    index($0, path) { expect_sha = 1; next }
    expect_sha {
      if (index($0, sha)) { found = 1; exit 0 }
      exit 1
    }
    END { exit(found ? 0 : 1) }
  ' "$flasher_mjs" || {
    echo "docs/esp-serial-flasher.mjs missing bound (stubPath, stubSha256) pair for ${chip}" >&2; exit 1;
  }
}
verify_chip_pin esp32 "$expected_esp32_sha256"
verify_chip_pin esp32c3 "$expected_esp32c3_sha256"
verify_chip_pin esp32c6 "$expected_esp32c6_sha256"
verify_chip_pin esp32s3 "$expected_esp32s3_sha256"
if grep -Fq "esptool-js" "$bootstrap_mjs" "$flasher_mjs" "$improv_serial_mjs" "$web_installer_mjs" "$serial_release_mjs" "$index_html" "$third_party_md"; then
  echo "installer modules and notices must not reference or bundle esptool-js" >&2; exit 1;
fi
grep -Fq "esp-flasher-stub ${version}" "$third_party_md" || {
  echo "docs/THIRD_PARTY.md does not list esp-flasher-stub ${version}" >&2; exit 1;
}
grep -Fq "$expected_sri" "$third_party_md" || {
  echo "docs/THIRD_PARTY.md missing npm tarball SRI ${expected_sri}" >&2; exit 1;
}
grep -Fq "(vendor/esp-flasher-stub-${version}.LICENSE-APACHE)" "$third_party_md" || {
  echo "docs/THIRD_PARTY.md missing Apache license link for ${version}" >&2; exit 1;
}
grep -Fq "(vendor/esp-flasher-stub-${version}.LICENSE-MIT)" "$third_party_md" || {
  echo "docs/THIRD_PARTY.md missing MIT license link for ${version}" >&2; exit 1;
}

if [[ "$#" -gt 1 ]] || { [[ "$#" -eq 1 ]] && [[ "$1" != "--source" ]]; }; then
  echo "usage: verify-vendored-stub.sh [--source]" >&2; exit 2
fi

if [[ "$#" -eq 1 ]]; then
  command -v curl >/dev/null 2>&1 || { echo "curl required for --source" >&2; exit 1; }
  command -v openssl >/dev/null 2>&1 || { echo "openssl required for --source" >&2; exit 1; }
  temp="$(mktemp -d)"
  trap 'rm -rf "$temp"' EXIT
  curl -fsSL --proto =https --proto-redir =https --max-filesize 2097152 \
    --retry 3 --retry-delay 2 --retry-all-errors --connect-timeout 10 --max-time 45 \
    "$tarball_url" -o "$temp/stub.tgz"
  actual_sri="sha512-$(openssl dgst -sha512 -binary "$temp/stub.tgz" | openssl base64 -A)"
  [[ "$actual_sri" == "$expected_sri" ]] || {
    echo "esp-flasher-stub tarball SRI mismatch: expected $expected_sri, got $actual_sri" >&2; exit 1;
  }
  for chip in esp32 esp32c3 esp32c6 esp32s3; do
    tar -xOf "$temp/stub.tgz" "package/stubs/${chip}.json" > "$temp/${chip}.json"
    cmp "$temp/${chip}.json" "$vendor_dir/esp-flasher-stub-${version}-${chip}.json" || {
      echo "vendored ${chip}.json differs from npm tarball" >&2; exit 1;
    }
  done
  tar -xOf "$temp/stub.tgz" package/LICENSE-APACHE > "$temp/stub.LICENSE-APACHE"
  tar -xOf "$temp/stub.tgz" package/LICENSE-MIT > "$temp/stub.LICENSE-MIT"
  cmp "$temp/stub.LICENSE-APACHE" "$license_apache" || {
    echo "vendored esp-flasher-stub Apache license differs from npm tarball" >&2; exit 1;
  }
  cmp "$temp/stub.LICENSE-MIT" "$license_mit" || {
    echo "vendored esp-flasher-stub MIT license differs from npm tarball" >&2; exit 1;
  }
fi

echo "vendored esp-flasher-stub $version (esp32, esp32c3, esp32c6, esp32s3): PASS"
