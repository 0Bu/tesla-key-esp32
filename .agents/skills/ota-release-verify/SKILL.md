---
name: ota-release-verify
description: Read-only verification that the published tesla-key-esp32 GitHub Pages OTA channel matches the latest immutable GitHub Release across all four targets (manifest, all 16 part bytes, RSA-PSS production pin, and ESP descriptors), with an optional explicitly approved live-device check.
---

Invoke `$ota-release-verify`. Read [AGENTS.md](../../../AGENTS.md) first; this skill is strictly read-only and never edits files, publishes Pages, modifies Releases, flashes hardware, or triggers `POST /ota/update`. Canonical skills live under `.agents/skills/`.

# ota-release-verify — is the published OTA channel actually flashable?

Verifies that the latest immutable, non-draft, non-prerelease GitHub Release (`vX.Y.Z`, `<= 31` bytes) and the branch-backed `gh-pages:/` site match byte-for-byte across all 4 targets (`esp32`, `esp32s3`, `esp32c3`, `esp32c6`) and all 16 published parts.

## Scope boundary

- **Read-only verification only.** For local builds use [`$flash-esp32`](../flash-esp32/SKILL.md); for PR merge/delivery use [`$ship`](../ship/SKILL.md); for emergency USB recovery use [`$usb-recovery`](../usb-recovery/SKILL.md).
- For a damaged Pages site with a valid immutable Release, follow [published-site recovery](../../../docs/DEVELOPMENT.md#recover-a-published-stable-site) (`--publish` requires separate authorization).

## 1. Run the two-snapshot channel & Release verification

```bash
scripts/ota-release-verify.sh
```

This script atomically:
1. Selects the latest immutable stable Release (`vX.Y.Z`, `<= 31` bytes) and resolves its 40-hex tag commit (`SOURCE_SHA`).
2. Verifies the GitHub Pages API source (`scripts/check-pages-source.py`), downloads `manifest.json` and all 16 fixed part files plus the 4 digest-bound Release `*-merged.bin` assets.
3. Runs `scripts/check-pages-manifest.py`, `scripts/check-release-pages-bytes.py`, `scripts/check-firmware-artifacts.py --expected-public-key-digest scripts/ota-signing-public-key.sha256`, and `esptool image-info` on all 4 apps.
4. Re-queries the latest Release to reject mid-check race conditions or asset replacement.

## 2. Optional live board confirmation (separate explicit approval required)

Only with explicit user approval for the exact board `IP` and named endpoints (`POST /ota/check` mutates cached check state and never authorizes `POST /ota/update`):

```bash
curl -fsS "http://$IP/api/proxy/1/version"
curl -fsS "http://$IP/status" | jq -r .version
curl -fsS -X POST "http://$IP/ota/check?ms=$(date +%s000)" && sleep 3 && curl -fsS "http://$IP/ota/status" | jq .
```

## Interpreting failures

| Symptom | Cause | Next step |
|---|---|---|
| Pages source ≠ `legacy` + `gh-pages:/` | Serving authority drifted | Do not OTA; restore Pages source contract and rerun |
| Missing file (≠ 200), manifest SHA/length mismatch, or `sourceSha` ≠ tag commit | Incomplete/stale Pages publish or cache race | Do not OTA; reconcile Pages from exact Release commit and rerun |
| Pages part ≠ Release merged asset slice | Regenerated manifest around non-Release bytes | Do not OTA; republish exclusively from signed Release staging tree |
| App descriptor target/version mismatch | Cross-target or stale app binary | Do not OTA; verify immutable Release and original CI archive |
| `/ota/status` `state:"error"` `"download or image validation failed"` (after a separately authorized update) | Transport error, corrupt image, or TOFU trust-anchor mismatch | Rule out transport and step 1 checks; inspect evidence before proposing separately authorized [`$usb-recovery`](../usb-recovery/SKILL.md) (see [Security](../../../docs/SECURITY.md#trust-anchor-trust-on-first-use)) |
| `/ota/status` `"no newer version available"` or `update_available:false` | Channel/version eligibility gate ([`main/logic/ota_contract.hpp`](../../../main/logic/ota_contract.hpp)) | Confirm current version and selected channel/PR |
| `installed bootloader ESP-IDF unknown` / `app ESP-IDF predates installed bootloader` | Retained bootloader incompatibility | Use compatible signed app or full USB installer |
