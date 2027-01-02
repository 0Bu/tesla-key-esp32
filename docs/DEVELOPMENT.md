# Development

Build against the checked-out source, not another revision's docs. Before integrating, inspect `git status`, `origin/main`, merge-base and intervening changes; preserve local work. [AGENTS.md](../AGENTS.md) owns authorization and review requirements.

## Build

Use `scripts/idf-docker.sh` with the ESP-IDF tag and pinned digest in [`esp-idf-toolchain.txt`](../esp-idf-toolchain.txt). The wrapper caps each container at `1.5` CPU / `1800 MiB` with `--init` reaping; runners without Docker can execute host checks but cannot establish IDF evidence.

```bash
scripts/idf-docker.sh idf.py -B build set-target esp32s3 build
scripts/idf-docker.sh ./scripts/ci-build-all.sh local
scripts/idf-docker.sh idf.py menuconfig
```

Targets are strictly `esp32`, `esp32s3`, `esp32c3` and `esp32c6`. `main/idf_component.yml` and four `dependencies.lock.*` files pin dependencies; CMake applies the ordered, hash-checked `tesla-ble` patches (never edit managed checkouts or substitute host IDF; see [ADR-0005](adr/0005-tesla-ble-seam.md)). The patch-state manifest binds full before/after digests of every touched file: unknown/mixed source states and environment patch overrides fail closed even if a marker exists (rematerialize deliberately; native harnesses pass an explicit component path to the same verifier). Incremental builds track verifier inputs, postimages, markers and lock/patch inventories; independent fresh rebuilds establish delivery provenance.

Host gates run via `scripts/with-host-python.sh` (resolves Python ≥3.11 for `tomllib` via `exec` on the fast path, or a temporary `PATH` shim when falling back). [AGENTS.md](../AGENTS.md#documentation) owns canonical agent configuration, skills, reviewers and hook policy; see [development tooling trust](SECURITY.md#development-tooling-trust-boundary).

- **Local acceleration:** Wrapper-allowed local acceleration env vars are `IDF_FAST_BUILD=1` (container-native volume), `IDF_PY_BUILD_JOBS`, and `CCACHE_DISABLE=1` (non-authoritative local builds; authoritative gates force `IDF_CCACHE_ENABLE=0` and reject caller `CCACHE_*`).
- **Warm daemon & build volume:** `scripts/idf-docker.sh daemon start|stop|status` manages a warm container under the same limits/toolchain and recreates stale daemons whose mount inventory, image, limits or mount-policy label differ. Each build in that container applies its own job and cache overrides after loading the saved toolchain environment, and starting a new daemon or standalone fast build prepares the build volume (including after an interrupted setup).
- **Mounts & host boundary:** Git metadata mounts read-only (`.git` overlay on primary checkouts; external Git common dir only on linked worktrees), and USB flashing runs on the host rather than inside Docker Desktop.

## Exact dependency source admission

- Root CMake admits the exact Nanopb `0.4.9.3` commit and 7 runtime file digests from [`scripts/nanopb-source.json`](../scripts/nanopb-source.json) before IDF component processing, rechecking inputs even when mtimes/sizes match; alternate provider overrides fail.
- The host harness admits owned `nanopb-pristine`, `tesla-pristine` and `tesla-patched` trees: all four Tesla lockfiles must agree, raw Git objects bind paths/modes/bodies (committed symlinks may target only direct regular tracked files; the 7 Nanopb inputs must be regular), and `tesla-patched` accepts only POSIX zero-fuzz patching with zero extra files. Object namespaces include source/patch identity and compiler selectors (they do not authenticate compiler/object bytes).
- Foreign, modified or partial state fails closed—preserve it for inspection and use a fresh empty cache. Only optional cold-network absence skips the harness; strict mode, unknown commits, provenance mismatches and Git config/hook/filter overrides fail.
- [`dependency_source.py`](../scripts/dependency_source.py) bounds Git data/status channels via a liveness guardian that owns process-group cleanup (including pipe-retaining descendants and Linux `PR_SET_PDEATHSIG`), failing on missing leader status, owner change or unconfirmed cleanup ([dependency tests](../test/README.md#gate-index)).

## Embedded web assets

`main/www/inline_assets.cmake` validates markers, blanks eligible whole-line CSS/JS comments and trims leading indentation via `prune_css_comments.py` (preserving line endings, inline/legal/HTML-sensitive content, and rejecting unsupported multiline JS forms or NUL), inlines bounded UTF-8 CSS/JS, and runs `gzip -9 -n`. The helper rejects input/output aliases, publishes output atomically after removing prior output, and fails the build on startup/generation/timeout errors. Effective-build checks compare emitted HTML/gzip; tests cover incremental generation and [Linux browser CSS/layout](../test/README.md#browser-prerequisites).

## Validate a change

```bash
scripts/check-local.sh                  # host, repository policy, BLE protocol and Linux sanitizers
scripts/check-local.sh --firmware       # also build, sign with a disposable key and compare all four targets
scripts/check-local.sh --candidate      # select checks for the clean committed push candidate
scripts/check-local.sh --verify-receipt # confirm the push receipt without retesting
```

For day-to-day local iteration, the root [`Makefile`](../Makefile) provides a thin GNU-Make facade (`make help`, `make test`, `make test-agent`, `make test-pr-gates`, `make lint`, `make check`, `make build TARGET=esp32s3`, `make build-all`, `make hooks`, `make clean`). Security-sensitive operations (signing, PR create/push/merge, USB flash, OTA, NVS, live E2E) intentionally remain on their explicit CLI/script entrypoints so hooks and approvals stay transparent.

Start with focused [host/runtime/browser checks](../test/README.md#run-it). `--candidate` requires `origin/main` as an ancestor, selects link checks for prose-only diffs (`check-change-scope.py`) and four-target verification for publication inputs, and writes a receipt binding commit, base, profile and `esp-idf-toolchain.txt` (on macOS, sanitizers run in pinned Docker). See [PR review policy](../AGENTS.md#pr-and-review) and [protected publication](SECURITY.md#release-pipeline-and-trust-boundaries).

- **CI scheduling & Dev concurrency:** On `main`, GitHub requires `current-head-records` and an up-to-date branch; ordinary PRs skip `build` (optional for merge alongside CodeQL). Release-relevant merges run parallel Dev host jobs (`logic-harness`, `logic-test`) alongside producer and independent four-target builds before signing/Pages deploy. On `main` pushes, unprivileged `prepare`, host checks and IDF builds recheck the public Git ref after 20 s of long work and abort when superseded (`Superseded Dev work` in job logs; missing ref reads defer to publication head checks). Unprivileged `prepare` accepts an empty `latest`-stable base only when no eligible immutable latest Release exists (max 3 API retries; malformed/denied responses fail; signed previews still require an eligible base).
- **Allowlisted Renovate/Dockerfile exception:** PRs touching only `.github/workflows/renovate.yaml` and/or `.github/renovate.json`, or diff-verified `FROM python:<ver>-slim@sha256:<64-hex>` digest-only updates to `tools/browser/Dockerfile` (including both sides of renames), skip manual check/review records at merge/check so Renovate (`platformAutomerge`, `squash`) can maintain them via [`.github/renovate.json`](../.github/renovate.json). Any tag, instruction or multi-file change restores normal gates; human PR creation/push gates and explicit merge authorization always apply.
- **Repeated local host runs:**

  ```bash
  scripts/with-host-python.sh python3 scripts/run-local-checks.py --require-all
  ```

  The worktree coordinator reuses only identical passing source/runtime inputs (HEAD, tracked/nonignored files, tools, env, host setup, and on macOS the Linux browser image) within a 20-minute budget; indirect tool selectors or setup changes skip receipts, failures clear reuse, concurrent callers lock (surviving workers hold the lock until cleaned), `--force` reruns, and `--staged` isolates working-tree vs staged evidence. CI ignores local receipts.
- **Fast firmware iteration:** `scripts/precheck-firmware.sh` checks all four targets (`--target` narrows, `--clean` clears cache); the full local build adds signed-size, manifest/Pages byte and reproducibility gates (disposable test keys only). Keep host, build, signing, CI and physical evidence separate.

## Build and evidence contracts

| Contract | Authority |
|---|---|
| Toolchain, locked components and patches | `esp-idf-toolchain.txt`, `main/idf_component.yml`, `dependencies.lock.*`, `patches/tesla-ble/`, `scripts/tesla-ble-patch-state.json` |
| Exact four targets and unsigned outputs | `scripts/ci-build-all.sh`, `check-build-artifact-inventory.py` |
| Physical flash layout | `partitions.csv`, `check-partition-contract.py`, `check-otadata-contract.py` |
| Effective compiler/generated/link inputs | `check-build-semantics.py` |
| Per-target memory and frame budgets | `firmware-size-baseline.json`, `firmware-stack-baseline.json`, `check-firmware-size.sh`, `check-stack-usage.py` under `scripts/` |
| Source fingerprint and independent byte reproducibility | `check-reproducible-build.sh`, `check-reproducible-artifacts.py` |
| Protected signing and immutable publication | [Security pipeline](SECURITY.md#release-pipeline-and-trust-boundaries) |

`check-build-semantics.py` closes every C/C++ translation unit to reviewed roots, pinned compilers/includes, single literal main `SRCS` registration, Ninja deps, archives, linker response files and ELF-to-image steps:
- **Optimization & flags:**
  - *Ordinary units:* Project and component units use `-Og`; `main/` adds `-fstack-usage`, C++17 (`-std=gnu++17`), and return-value/format warnings.
  - *Per-role size optimization:* Both build roles append one `-Os` after `-Og` on the six OTA units (`http_ota.cpp`, `ota_update.cpp`, `ota_transport.cpp`, `ota_http.cpp`, `ota_coordinator.cpp`, `ota_writer.cpp`). The application also compiles the MQTT bridge (`mqtt_ha.cpp`), Syslog forwarder (`syslog.cpp`), crash diagnostics (`diag_crash.cpp`), network manager (`net.cpp`), HTTP handlers/transport (`http_config.cpp`, `http_status.cpp`, `http_api.cpp`, `http_server.cpp`, `http_common.cpp`), atomic config storage (`config_blob.cpp`), MCP server (`mcp_server.cpp`), and setup provisioning (`provisioning.cpp`) with `-Os` to fit the signed C6 image in its OTA slot, while the USB maintenance build keeps those twelve at `-Og` for its separately reviewed stack frames.
  - *Closed SDK & dependency rules:* Private Mbed TLS/TF-PSA-Crypto keeps `-Og -Os`, two PQCP units stay at `-Og`, six C3/C6 optimized-misaligned-access libc units use `-Og -O2`, and the generated project anchor has no optimization flags. `tesla-ble` privately defines `TESLA_BLE_LOG_LEVEL=2` (host harness matches and keys object reuse to the patch-state digest; `INFO` kept, `DEBUG`/`VERBOSE` excluded).
- **Rejected build overrides:** `ci-build-all.sh` and `check-build-semantics.py` reject (even when empty) `CPATH`, `CPLUS_INCLUDE_PATH`, `C_INCLUDE_PATH`, `OBJC_INCLUDE_PATH`, `DEPENDENCIES_OUTPUT`, `SUNPRO_DEPENDENCIES`, `GCC_EXEC_PREFIX`, `COMPILER_PATH`, `LIBRARY_PATH`, `CFLAGS`, `CXXFLAGS`, `CPPFLAGS`, `LDFLAGS`, `SDKCONFIG_DEFAULTS`, `EXTRA_COMPONENT_DIRS`, and all `IDF_COMPONENT_*`, `TESLA_BLE_*` and `CCACHE_*` env vars (ccache disabled).
- **Size & stack ratchets:** The size policy caps projected signed app size at `0x1e8000` (32 KiB below the `0x1f0000` slot): apps pad to 64 KiB steps plus a 4 KiB signature sector, so `0x1e0000 + 0x1000` (`0x1e1000`) is the largest valid signed step and `0x1e8000` catches any step past `0x1e0000` (`0x1f1000` overflows the slot). Reports show headroom to the next 64 KiB step. `--update-baseline` raises maxima only; `--tighten-baseline` requires passing the old baseline then lowers checked maxima (memory-model and static/IRAM capacities are immutable). `check-stack-usage.py --observed-dir dist --write-baseline <file> --mode raise|tighten` uses the same modes (stack tighten forbids growth, new reviewed frames or new TUs, permitting only removed/below-threshold entries; PRs justify every raised entry; frames >`4096 B` or unbounded dynamic frames fail). `check-firmware-size.sh` builds all four targets by default.
- **Local hook & receipt:** Run `scripts/install-git-hooks.sh` to wire [`.githooks/pre-commit`](../.githooks/pre-commit) and [`.githooks/pre-push`](../.githooks/pre-push), and `scripts/check-local.sh --verify-receipt` to verify receipts without pushing.

### ESP-IDF migration inputs

An approved toolchain migration updates: `esp-idf-toolchain.txt` (tag + digest, after mirroring to `ghcr.io/0bu/idf` via `.github/workflows/mirror-idf-image.yml`), dependency-verifier IDF/Mbed TLS pins, all 4 lockfiles, harness `MBEDTLS_REF`, `build.yml` `logic-harness` version assertion, both resource baselines' toolchain identities, SDK-default/build-semantic version literals, compiled X509 bundle hash, [ESP-IDF matrix](ESP_IDF_MATRIX.md) links/rows, and (once CI publishes the new toolchain's bootloaders) the multi-version [`scripts/bootloader-references.json`](../scripts/bootloader-references.json) entries. Re-review the PSA patch and canonical postimages, rerun protocol vectors and the full 4-target contract, and keep all four targets in both matrices. (Checklist only—no pin-change authority.)

## Configuration-only maintenance role

The default-off [configuration recovery](CONFIG_RECOVERY.md#default-off-build-and-artifact-boundary) role has its own project identity, unsigned four-target source/reproduction driver, resource gates and unqualified physical workflow; its non-OTA apps never enter the 16 Pages parts. Never enable its config in an app build or treat it as a flashable/tested recovery product.

## Delivery

**Unsigned local images cannot boot.** Verify signature authority and exact artifact before writing (production/previews use the production RSA pin; a dev key establishes a separate lineage; [signing and rotation](SECURITY.md#signed-ota-images)).

App-only USB writes the signed app at `0x20000` and erases `otadata` last, preserving NVS after verifying [installed layout](#installed-layout-proof) and [retained bootloader](#retained-bootloader-references); merged writes and full erases destroy NVS ([retention](SECURITY.md#nvs-retention)). Under [`$deploy-bench`](../.agents/skills/deploy-bench/SKILL.md), direct mode identifies the physical board, confirms no configured VIN or vehicle isolation before USB reset, and runs acceptance on that same board. Under [`$deploy`](../.agents/skills/deploy/SKILL.md) automatic post-merge mode, passive USB enumeration selects at most one unambiguous non-production ESP32. On that port, validate the partition table, then check the OTA selection records and the boot candidate's project name using only bounded reads outside NVS. After the inspection resets the board, its fresh boot log on the same port must also identify `tesla-key-esp32`. Skip automatic bench acceptance if either project check is inconclusive or identifies other firmware.

### Installed-layout proof

Every app-only USB path (including standalone `$usb-recovery`) requires prior partition-table evidence for the selected board; chip/signed-app matches do not establish layout. Reuse evidence only while physical-board binding and layout remain valid; otherwise obtain bounded read scope for `0x8000` (`<=0x1000` bytes, excluding NVS—`$deploy-bench` already authorizes this scoped USB preflight; keep per-board evidence outside Git).

Decode with pinned SDK tooling and verify:
- Valid entries, termination and checksum (checksum-less historical tables need established byte identity with a known compatible table).
- All regions fit physical flash without overlap; protected NVS stays `0x9000/0x6000` and OTA data `0xf000/0x2000`.
- `ota_0` starts at `0x20000`, has the matching app subtype, fits the verified signed image, and erasing `otadata` boots it (not a factory app).

Compatible historical tables need not match today's byte-for-byte outside those constraints. Record exact table checks, image length/hash and board binding; stop on missing/incompatible evidence (broader bootloader/table recovery needs a separate authorized plan, and bootloader/signature checks remain independent).

### Local OTA test before merge

Global maintainer skill `$esp32-ota` tests local source on an explicitly selected board before merge/feed publication using [`scripts/dev-ota-upload.py`](../scripts/dev-ota-upload.py) (read `--help` and project rules; skill edits grant no live/signing/upload authority, and CI/PR stamps are not local prerequisites though still required at merge).

1. `prepare --evidence <abs-private-dir> --inventory <abs-private-json> --board <approved-id> --version <intended-version>` snapshots the tree (including untracked non-ignored files). The `0600` private inventory outside Git binds one board's project, target, literal IP and hardware MAC (no discovery, default board, S3 default, or auto channel change).
2. `tests` and `build` (with the same `--evidence` dir) run host/contract/format checks and pinned Docker build; version must satisfy the running version-core floor. Sign those exact bytes via a separately authorized standalone signer (helper never reads private keys), then run `bind-image --image <abs-signed-app.bin> --sha256 <signed-sha256>` to verify the pin, project/chip/version/size and build correspondence.
3. `check` is offline. `preflight` performs live passive HTTP reads and requires explicit `$esp32-ota` live-read approval for the target (distinct from `$deploy-bench`'s USB preflight). `execute --execute --case-id <case-id>` requires explicit board-test authorization, saved `dev`, stable verification and adequate memory; it rechecks all evidence and consumes an exclusive attempt marker before its sole POST (timeouts/refusals/lost replies never authorize retry, channel change or alternate delivery).

Acceptance requires a distinct boot nonce, expected ELF/version/project/chip, unchanged identity/retention and stable runtime; mark unexercised vehicle/evcc behavior **not run** until explicitly tested ([API](API.md#direct-signed-firmware-upload), [security](SECURITY.md#ota-self-update)).

### Served Pages acceptance

Wait for the latest Pages build up to `32` attempts at `10 s` intervals (`310 s` total; treat queued/building, failed and inaccessible separately—build readiness alone never proves byte provenance, and branch pushes via GitHub's token need an explicit build request).

Each byte check uses a fresh cache key and verifies one complete manifest, its `16` parts and expected changelog with exponential backoff capped at `60 s` (`190 s` default timeout; never merge partial attempts; bad staged Dev, changelog or Release fails before polling). `scripts/check-published-release.py` (root) and `scripts/check-dev-pages.py --verify-live` (live Dev) take `--expected-changelog-file`; staged Dev (`--staged-site`) reads `changelog.json` from the staged candidate. Production signatures are verified across all four targets before branch writes ([publication authority](SECURITY.md#release-pipeline-and-trust-boundaries)).

### Recover a published stable site

If a Release became immutable before deploy failed after `main` advanced, use a clean checkout of current `main`, Python 3.11+, `gh`, `rsync`, authenticated GitHub reads and explicitly authorized recovery (`GITHUB_TOKEN` with repo/Pages write scope for `--publish`; never rerun historical workflow code or recreate tags with `--exact`).

1. Dry-run verify without writing Pages: `python3 scripts/recover-release-pages.py --run-id '<original-run-id>'`
2. Once authorized, add `--publish`: downloads the unexpired artifact, verifies its API ZIP digest, and restores the complete original HTML/JS, firmware and changelog plus one empty root `.nojekyll` (no doc rebuild under old SHAs; rejects unsafe `.nojekyll` or payload diffs; accepts attested key-free immutable reuse; refuses cancelled runs, expired artifacts, foreign authority or changed latest/`main`/tag). Every branch retry repeats these checks before readiness and served-byte acceptance.

### Served PR preview acceptance

`scripts/check-pr-preview-served.py` runs key-free default-branch code: validates the signed 4-target site, source, PR version and production pin, then compares manifest, `16` parts and final manifest against the API-confirmed `PR/<N>/` URL per retry (`20` attempts, `180 s` total network, `10 s` per request; redirects, mixed/incomplete bytes or timeouts fail).

Cleanup reports `kept-eligible`, `already-absent` or `removed` (the latter two require `404`/`410` across normal and cache-busted URLs for manifest, installer entrypoint, `16` parts and pre-deletion validated paths; DNS/TLS/5xx never prove absence; failed acceptance never repeats signing; [preview authority](SECURITY.md#release-pipeline-and-trust-boundaries)).

### Retained-bootloader references

`scripts/check-bootloader-compat.py` compares ESP-IDF descriptors before app-only USB writes. When `esptool` reports no version (e.g., `esptool 5.6.0` on `esp32c6` v6.1/v6.1.1), it requires an exact byte match against one reviewed entry for that target in [`scripts/bootloader-references.json`](../scripts/bootloader-references.json) (retaining prior shipped toolchains alongside the current one; never guess versions or assume current app bootloader). Each entry binds image length/SHA-256, source commit, CI run/artifact ID and ZIP digest, toolchain tag/digest, and accepted local-rebuild source/receipt digests; entries certify only the recorded bootloader bytes and toolchain, not app delivery or whole-workflow approval.

Adding/updating a reference requires independently verifying CI source + toolchain, GitHub artifact ZIP digest, exact bootloader path/bytes, and a byte-equal local rebuild plus independent review (schema checks alone do not suffice). Unreported-version check accepts only the exact recorded image or full confirmed region with `0xff` suffix (`0x1000/0x7000` ESP32, `0x0/0x8000` S3/C3/C6); unknown bytes, partial padding, missing provenance or wrong target fail closed (checker contacts no device; proves neither bootability, signature authority, identity nor runtime stack).

## Running workflow shell blocks

Multi-step delivery, recovery, and flash procedures live in [`scripts/`](../scripts/) (`ship-deliver.sh`, `usb-recovery.sh`, `ota-release-verify.sh`, `flash-esp32.sh`, sharing `lib-usb-flash.sh`). The `PreToolUse` hook runs `tools/agent-hooks/agent_hook.py` directly on host `python3` (unsetting `OTA_SIGNING_KEY*`) to guard secrets, `partitions.csv`, project invariants, `run_workflow` scripts, and delegates protected PR create/push/merge actions to the unified `tools/agent-hooks/pr_gates.py` engine. When combining multiple skill steps in a scratch/`$TMPDIR` script:

1. Write approved blocks unchanged in document order to one script in scratch/`$TMPDIR` via the file tool (no shell redirect).
2. Execute `bash <script-path>` with required inputs (`PR`, `TARGET`, `PORT`, `RUNID`, `DEVICE_IP`, …) prefixed as literal `NAME=value` assignments so hooks see them.
3. Subsequent calls needing prior variables repeat read-only blocks and pass prior mutation outputs (e.g., `DELIVERY` in `$ship`) as literal assignments without repeating mutations.

Never place `git push`, `gh pr create`, `gh pr merge`, or key/NVS/credential paths inside these scripts—hooks see only `bash <script-path>`, so the author enforces this boundary and workflow approvals still apply.

### Standalone read checks

The hook classifier permits static read-only inspection commands without unquoted output redirections (`rg` without `--pre`/`--hostname-bin`, `grep`/`egrep`/`fgrep`, `cat`, `head`, `tail`, `wc`, `less`, `more`, `sha256sum`, `shasum`, `md5`, `md5sum`, `stat`, `ls`, `file`, `diff`, `cmp`, and read-only `git` subcommands `diff`/`show`/`log`/`status`/`blame`/`grep`/`rev-parse`/`ls-files` without `-c`/`--config-env`, `--output`, or dynamic shell expansion; tracked `git grep` search-pattern tokens are exempt from secret-path matching, while `--no-index`/`--untracked` and path arguments stay guarded), `gh pr`/`run` reads, and `gh api --method GET` queries (secret, credential, and partition guards still apply; `awk` and `sed` are excluded from the read-only exemption).

The partition guard permits only `python3 -I -S scripts/check-partition-contract.py --csv partitions.csv` from repo root (optional final `--binary <file>` regular in-worktree file, no symlinks/external paths; validator SHA-256 is hook-pinned and `-I -S` blocks repo/env imports; no bare `python3`, extra flags, redirects or chains). None of these grant device, publication or vehicle authority.

## Reviews and documentation

Follow independent review, evidence and exact-head [PR policy](../AGENTS.md#pr-and-review). Update the owning doc when changing a contract; keep [FEATURES](FEATURES.md) as the index. `$project-review` checks structure, clarity, concision and completeness (material findings block clean).

### Static-analysis decision

No `.clang-tidy` configuration is maintained. Measure useful yield on the actual revision before introducing a static analyzer, and never substitute static analysis for host, runtime or ESP-IDF checks.
