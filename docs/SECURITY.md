# Security

Owns exposure, secrets, signing and publication trust. Runtime recovery is in [Architecture](ARCHITECTURE.md); API fields/errors are in [API](API.md).

## Threat model

NVS holds the P-256 Tesla **Charging Manager** key, WiFi credentials, VIN and MQTT settings. The key grants vehicle reads, wake and charging; protect it as a vehicle credential.

| Boundary | Risk and control |
|---|---|
| USB/JTAG | Physical access can read secrets and replace firmware. [Hardware protection](#enabling-flash-encryption--secure-boot-recommended-irreversible) |
| LAN/API | Plain HTTP control is unauthenticated. [Network isolation](#http-api-exposure) |
| BLE | Encrypted replies are authenticated and replay-checked; UUID/address and one-response checks on accepted plaintext replies do not authenticate the sender. SMP and bonding are compiled out. [Protocol departures](adr/0005-tesla-ble-seam.md#2-platform-forced-departures-and-reference-deviations) |
| Build/publication | Pinned source, independent rebuild, protected signing and byte-bound artifacts. [Publication pipeline](#release-pipeline-and-trust-boundaries) |

First-boot generation enables hardware entropy before WiFi/BLE, and IDF6 PSA uses the hardware RNG (pre-fix keys need deliberate re-key/re-pair). Remote faults cannot authorize identity rotation or session erase. Private-key RAM buffers are wiped via RAII across normal and exception unwinds; HTTP identity mutations seal `OtaIdentityMutationGuard` on committed/ambiguous unwind so the operation gate stays held until reboot ([pairing lifecycle](ARCHITECTURE.md#pairing-lifecycle--invalidation), [established peer binding](adr/0005-tesla-ble-seam.md#established-session-continuity-2026-10-23)).

## Unencrypted-flash reality (factory devices)

Factory units normally ship with Flash Encryption/Secure Boot off and ROM download/JTAG open, exposing flash secrets to physical access. A read-only `espefuse --port <PORT> summary` identifies per-unit protection (do not infer it from signed OTA support). Keep NVS backups private—never log, commit, upload, attach or casually inspect them.

### NVS retention

[`nvs_contract.hpp`](../main/logic/nvs_contract.hpp) owns application and library namespaces, keys, APIs, owners, retention and secret classification. The adapter rejects unknown records, colliding aliases, invalid APIs and names >15 bytes; secret classification neither encrypts nor redacts. The NVS partition (`0x9000/0x6000`) also stores SDK WiFi/PHY data; legacy display keys are ignored and retained.

OTA and verified app-only USB preserve NVS and leave the partition table intact ([layout proof](DEVELOPMENT.md#installed-layout-proof)). Runtime expects OTA slots at `0x20000` and `0x210000` (`0x1f0000` each); historical layouts need key-preserving USB recovery.

Web Serial **Flash** checks the boot candidate's project and the name, type and range of the default NVS partition before offering to keep configuration. If the read is inconclusive, choose **Flash** only for a known `tesla-key-esp32` unit. Always use the flasher stub—the ROM loader's 16 KiB erase blocks can overlap NVS during a partition-table write, and a foreign NVS can prevent boot. **Clean flash**, merged writes and whole-chip erase destroy NVS; take a private backup first. Firmware rollback never restores keys/settings, and identity/NVS mutations require separate explicit authorization ([installer operation](USER_GUIDE.md#updates-and-recovery)).

## MQTT transport

Broker URIs accept optional case-insensitive `mqtt://` or `mqtts://` schemes and reject all others; new saves reject embedded `user:pass@` userinfo in favor of separate `username` (≤`64 B`) and `password` (≤`128 B`, requiring `username`) fields. Any authentication requires TLS (`mqtts://`): schemeless entries with credentials or port `8883` select `mqtts://`, while explicit `mqtt://` with credentials is rejected at save time (`400`) and fails closed at boot (existing stored `mqtts://` or schemeless URIs with legacy userinfo keep working across OTA upgrades, whereas legacy `mqtt://` userinfo fails closed). Explicit schemes normalize to lowercase while preserving authority case and default an omitted port to `8883` (`mqtts://`) or `1883` (`mqtt://`). TLS verifies bundled CA roots with SNI and no plaintext fallback. Status reports transport (`tls`), credential presence (`auth`) and connection error without exposing username or password. See [User Guide](USER_GUIDE.md#home-assistant-mqtt) for setup and [Architecture](ARCHITECTURE.md#home-assistant-mqtt-bridge) for admission/retries.

## HTTP API exposure

Port 80 has no authentication or TLS: any LAN peer can send vehicle commands, alter configuration/identity, trigger updates or delete crash evidence (the key role limits car privileges, not device control). Never port-forward the device.

- **Setup AP & USB Improv:** The open network serves plaintext HTTP. While retrying WiFi or waiting for Ethernet, the AP closes on either lease, after 10 min without an AP client, or after 30 min total. Boot retries failed closes with backoff. The AP stays open until the setup form or physical USB Improv Wi-Fi Serial (`provisioning_run()`) saves credentials when neither interface can retry, or when boot cannot confirm a WiFi rollback and has seen no lease. mDNS advertises the firmware version and omits the VIN.
- **Host/Origin & CSRF defense (not authentication):** Socket policy is IPv4-only (IPv6 enablement fails compilation). Owned Hosts are the DHCP boot name, live mDNS name (bare or `.local`, including conflict renames; failed mDNS grants no alias), active lease IPv4 and socket-local IPv4; router DNS suffixes are untrusted.
  - All mutations (POSTs and legacy mutating GETs for update check, diag verbosity/clear, coredump clear; POST aliases exist for `ota/check`, `diag`, `coredump`) require an owned Host, matching Origin when present, and no cross-site fetch (headerless POSTs work; mutating GETs additionally require matching Origin/Referer, allowed Fetch Metadata, or `X-Requested-With`, else `403`). Query keys are case-insensitive, values exact, literal `#` fragments terminate queries.
  - Diagnostic GETs (`/status`, `/diag`, `/heap`, `/coredump`, `/ota/status`, `/ota/changelog`, including `?redact=1`) and `body_controller_state` require an owned Host (evcc clients without Origin/Referer remain supported, so a direct cross-site request to a known IP can still trigger a foreground BLE read). evcc version and cache-only vehicle-data routes keep compatibility behavior; `GET /mcp` returns `405`.
  - `/` and `/index.html` send `X-Frame-Options: DENY` and `Content-Security-Policy: frame-ancestors 'none'` (framing unsupported; scripts/styles unrestricted). A reverse proxy must pass the device IP or `.local` Host and strip/rewrite Origin, or browser saves via router FQDN return `403`.
  - Identity guards, update conflicts and typed bounded intake reject invalid requests before mutation ([request contract](ARCHITECTURE.md#http-request-body-and-allocator-failure-contract)). WiFi rollback restores trial credentials once, but cannot defend against a hostile network that grants a DHCP lease.

## Syslog and diagnostic export

UDP Syslog is cleartext and unauthenticated. HTTP request logs emit fixed route names (no VINs, queries or headers) and command logs use registered names, but other logs can contain VINs, SSIDs or MACs—keep raw logs, Syslog and core dumps private (use trusted collectors). Known MQTT URI parse-error lines are replaced before Serial, RAM and Syslog even if the RAM-ring mutex fails, though arbitrary driver/library output is not sanitized. `/status?redact=1` and `/diag?redact=1` redact known identifiers while keeping the physical board MAC; the RAM ring flattens embedded line breaks in recognized identifier-bearing records (which also alters raw RAM exports) and fails closed on overlong/truncated logical lines without joining partial generations. Core dumps omit general DRAM, may hold transient task-stack secrets, require the exact ELF to decode, and should be exported before dismissal/deletion.

## OTA self-update

Fixed HTTPS URLs, bundled CA verification, channel rules and app-descriptor version floors protect feeds (no eFuse anti-rollback; a LAN peer can switch channels or start signed previews, not supply a custom URL). Opaque `offer_id` values bind confirmation to channel, PR, notes/version and image hash/size to prevent substitution—treat neither `offer_id` nor the unsigned manifest as auth/CSRF tokens ([Runtime OTA](ARCHITECTURE.md#ota-self-update), [Offer API](API.md#management)).

Saved `dev` opts into direct signed app upload without feed publication; any LAN peer can enable `dev`, and HTTP does not attest source SHA, review or PR gates. Verify exact image/target first and never retry an uncertain upload ([Upload API](API.md#direct-signed-firmware-upload), [Local OTA](DEVELOPMENT.md#local-ota-test-before-merge)).

The Web Serial installer validates schema-v2 `sourceSha`, roles and offsets for all four targets, bounds each target's four downloads to declared sizes and 60 s, rejects redirects, verifies lengths/hashes before writing, and activates `otadata` last. Unsigned manifests do not authenticate source/bodies; trust the Pages origin. `script-src 'self'` and `connect-src 'self'` restrict scripts and stub fetches to the site, `improv-serial.mjs` restricts post-Clean-flash redirect URLs to credential-free `http:`/`https:`, and the standalone flasher SHA-256-verifies each [vendored target stub](THIRD_PARTY.md) before uploading it to ESP32 RAM.

## Signed OTA images

Secure Boot v2 RSA-3072 signatures are verified without hardware eFuse Secure Boot; the compile step outputs unsigned bytes and never touches the production key. **Unsigned local images cannot boot** (startup checks loop before `app_main`); use a verified signed artifact and authorized delivery path.

### Trust anchor (trust-on-first-use)

Without an eFuse key digest, the running signed app supplies the trusted key; later OTA must use that same authority. Classic `esp32` needs ECO3/v3.0+ ([user guide](USER_GUIDE.md) lists all floors). USB can establish a different authority; ordinary OTA cannot.

`scripts/ota-signing-public-key.sha256` independently pins production authority. Every production app passes RSA-PSS/SHA-256 verification against it after signing, during publication/reuse and before physical delivery (chip, size, version and byte equality do not authenticate the signer; this pin is not a second device trust anchor).

### Create the signing key

Authorized key setup uses a dedicated offline RSA-3072 key (exponent `65537`, unencrypted PKCS#1/PKCS#8 PEM)—never generate production keys in CI or reuse a GPG key. Run **one** option in a private offline directory outside the repo (`umask 077`, without overwriting an existing key):

With `esptool` v5+:

```bash
umask 077
espsecure generate-signing-key --version 2 --scheme rsa3072 ota_signing_key.pem
```

Or with [OpenSSL](https://docs.openssl.org/3.6/man1/openssl-genpkey/) (writes unencrypted PKCS#8 PEM accepted directly by `espsecure`):

```bash
umask 077
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:3072 \
  -pkeyopt rsa_keygen_pubexp:65537 -out ota_signing_key.pem
```

Validate with a disposable payload, keep at least two offline backups (loss forces fleet USB recovery; compromise defeats signed OTA), and never pass the real key through agent tools, logs, repo files or tests (tests use throwaway keys only).

### Release pipeline and trust boundaries

Enforced inventories: `53` unsigned payloads, `12` signed root firmware files, `28` diagnostics, `40` stable Release assets and `16` manifest parts.

| Phase | Proof and authority |
|---|---|
| Unprivileged build | Exact source SHA/fingerprint, four locked targets, size/stack/layout/effective-build gates and key-free output |
| Independent rebuild | Fresh exact-source target legs and cache-free inventory with no producer artifact access |
| Protected publish | Both host jobs and artifact joins complete; compare inventories/bytes before `firmware-signing` key use. Stage regular single-link files with `O_NOFOLLOW`, rehash, sign, remove key, then verify RSA-PSS pin and signed size |
| Deploy | Key-free consumer validates named artifact, signature/layout/site bytes and live authority before Pages writes ([served acceptance](DEVELOPMENT.md#served-pages-acceptance)) |

On `main`, cumulative relevance admits host suites; for publishing candidates, producer and independent matrices run alongside both host jobs. Protected publish and deploy alone use a blobless checkout (`filter: blob:none`) with full history/tags and hydrate the exact source tree before any key use—no lazy Git fetch or history read runs while the key is provisioned. Dev signing overlaps a pinned-image prefetch with key-free admission and requires a successful pull and refreshed source/version before provisioning ([build inputs](DEVELOPMENT.md#build-and-evidence-contracts)).

Relevance is a scheduling decision; mutation boundaries recheck current authority. Top-level `docs/*.md` ships to Pages (`build-pages.sh`) and therefore triggers `release-relevance.sh` (running four-target Dev publication so served bytes stay bound to their source SHA); root Markdown and nested `docs/adr/*.md` do not. Ordinary PRs skip builds (`current-head-records` checks exact-head operator records); publication requires its own GitHub build and acceptance.

Build display versions accept numeric `X.Y.Z` (no leading zeroes) plus an optional nonempty ASCII alphanumeric/dot/hyphen suffix (`<=31` bytes total); Stable requires exact `X.Y.Z`. Main publishes to `dev/` without a Release; Stable requires manual `release: true` dispatch (without it, dispatch is test-only); Dev retries may sign fresh RSA-PSS bytes.

- **Stable creation:** Bind current `main`/tag and require Release API `404` before signing (an existing matching tag is allowed). Upload exact assets to a numeric draft ID; verify aliases, ELF checksums, merged layout, erased gaps/NVS and EOF; recheck authority before publishing and confirm the immutable Release.
- **Stable reuse:** Only the current immutable Release for the exact same SHA qualifies. Read each asset once via `O_NOFOLLOW`, bind digest/size to the snapshot, and compare diagnostics/apps/merged images against the rebuild. Key-free; leaves the Release intact.
- **Root recovery:** Authority rules require authenticating the original unexpired Actions ZIP, all `40` immutable Release assets/signatures, tag/source and `main` ancestry while preserving the original site; any expired, changed or unauthenticated input stops recovery ([recovery procedure](DEVELOPMENT.md#recover-a-published-stable-site)).

- **Pages binding & markers:** All `16` Pages parts bind to the verified merged images. First stable publication and Dev recheck staged `SOURCE_SHA` against live `main` on every branch push or unchanged-byte build request without relabeling older bytes with a newer source SHA. Publisher maintains one empty, regular single-link root `.nojekyll` (rejecting nonempty, linked or nonregular markers before/after staging; legacy recovery allows only this extra control file).
- **Channel relevance:** Relevance reads manifest and changelog from one exact commit—Stable binds to immutable Release/tag, and Dev binds declared size/hash (missing Dev authority falls back to stable; mismatches hold reconciliation open).
- **PR previews:** Previews require an open labeled same-repo PR, exact live head/label, complete host/protocol checks, independent byte equality and production signatures. Trusted code selects the version from `releases/latest` (immutable canonical tag with four uniquely named merged assets) without scanning for substitutes, and full byte and signature checks run during build/signing and acceptance.
- **Preview cleanup:** Live default-branch head is rechecked before key use, upload and Pages writes. Per-PR concurrency couples publication with cleanup on close, force-push or label removal (cleanup runs current default-branch code), and daily reconciliation removes stale manifests ([served preview acceptance](DEVELOPMENT.md#served-pr-preview-acceptance)).

Serving authority is branch-backed `gh-pages:/` at root, `dev/` and `PR/<N>/`; check Pages mode/source/URL before signing, branch mutation and served acceptance (checks do not lock repo settings or run on ordinary branch retries; environment approval, required checks, source review and bench acceptance remain independent).

### Key rotation

Software TOFU reads one signature block at position zero: adding a second block or changing the CI key/pin cannot rotate an installed fleet. Plan key and pin together, retain old-key recovery, USB-install new-key signed apps on explicitly authorized boards while preserving NVS, verify new authority, then retire the old key (cross-authority rollback is USB-only).

## Enabling Flash Encryption + Secure Boot (recommended, IRREVERSIBLE)

Hardware protection requires a separate per-unit migration; eFuse burns are permanent and can disable USB recovery. Read target-specific [Flash Encryption](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/security/flash-encryption.html) and [Secure Boot](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/security/secure-boot-v2.html) docs first (example `esp32s3` links; open the page for your target chip).

Use release-mode encryption, hardware Secure Boot v2 and NVS encryption with a reviewed `nvs_keys` partition migration preserving NVS offsets. Prepare signed/encrypted delivery and recovery before burning eFuses—Web Serial writes plaintext and is no longer valid afterward. The stock partition table and build flow do not perform this migration.

## Development tooling trust boundary

[AGENTS.md](../AGENTS.md) owns authorization; read-only reviewers and lexical hooks do not replace sandboxing, protected environments or human approval. GitHub Actions are full-SHA pinned with bounded permissions/timeouts; runner OS and orchestration remain trusted infrastructure. Bench ingest hashes the report without proving physical firmware/signature/NVS observations.

`.agents/agents/*.md` and `.agents/hooks.json` are validated by `tools/agent-config/selftest.sh`. The synchronous `PreToolUse` hook guards file, shell, MCP, and `run_workflow` tool calls for secrets, partitions, invariants and protected GitHub actions (Antigravity reviewers declare read tools only and disable shell/MCP inheritance—verify in the running client before relying on a reviewer).

## Configuration-only physical maintenance

The [default-off maintenance role](CONFIG_RECOVERY.md) can write only the recognized corrupt `tesla_cfg/cfg` blob under independent full board/key/VIN authority, absent identity journals and non-cfg logical retention; uncertain commits park without retry. Admit the signed maintenance artifact separately from normal app/channel pipelines ([qualification and physical limits](CONFIG_RECOVERY.md#qualification-and-physical-use-boundaries)).
