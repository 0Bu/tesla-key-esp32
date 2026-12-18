# tesla-key-esp32

ESP-IDF firmware exposing a Tesla BLE Charging Manager key through local HTTP/MCP, evcc, MQTT/Home Assistant, a web UI, and signed OTA. Canonical policy for every coding runner; task-specific contracts live in the [documentation index](docs/README.md).

## Authorization and ownership

- Analysis, review, audit, diagnosis, and triage are **read-only by default**: inspect and test, then report without editing files, committing, pushing, opening/editing PRs, merging, releasing, signing, flashing, OTA, NVS ops, or contacting live devices/vehicles.
- An implementation request authorizes scoped repository edits and proportionate local tests; it does **not** authorize commit, push, PR/stamp, merge, release, Pages, real-key signing, or live mutation.
  - Explicit user invocation of `$deploy` authorizes the current task's commit, push, PR creation/updates, canonical squash merge of the verified head, protected Dev signing/publication, and standard `$deploy-bench` steps on one unambiguous USB `tesla-key-esp32` bench (covering local bench isolation unless inventory/session/logs indicate a production or VIN-configured board in BLE range; if absent, ambiguous, foreign, or unreadable, skip bench acceptance without asking and report why). Direct `$deploy-bench` (or explicitly requested bench tests) keeps the full interactive bench scope. Stable Releases, production delivery, OTA, NVS/identity changes, and vehicle/cluster actions remain outside `$deploy`/`$deploy-bench`.
  - The user's own invocation of `$ci-heal` (not an agent's or another workflow's decision to run it) authorizes only attested PR-body record edits and pushes of an already-committed fix to the active PR branch up to its iteration limit; it never authorizes a commit or a review, and a merge still needs the user's separate authorization for that exact PR.
  - Automatic skill selection grants no authority; honor any narrower user scope.
- A live read can wake the car. Default to collected/local evidence; require explicit user authorization for the target and live scope before contacting a board, vehicle, or evcc endpoint (command and charge-toggle scopes are separate). Never pair, wake, reboot, erase evidence, or change identity from a review request.
- Preserve existing dirty worktree changes and unrelated branches/worktrees; inspect status, `origin/main`, and merge-base before integrating. Never reset, stash, overwrite, or rewrite history without authorization. Prefer starting new tasks on a fresh branch/worktree from current `origin/main` and fast-forwarding clean `main` after merges.
- Lead owns requirements, architecture, integration, and conflicts; serialize shared builds, signing, hardware, vehicle, and Git ops. Final certification comes from an independent read-only reviewer. P1/P2 security, signing, NVS, pairing, partition, or vehicle-safety findings stop completion until fixed or escalated.

## Fixed contracts

- **Targets:** exactly `esp32`, `esp32s3`, `esp32c3`, `esp32c6` (`scripts/ci-build-all.sh`); never add, omit, or silently skip one.
- **Toolchain:** `esp-idf-toolchain.txt` pins ESP-IDF **v6.1.1** and its container digest. Always use `scripts/idf-docker.sh` (1.5 CPU / 1800 MiB limits); never substitute host IDF.
- **Dependencies:** `main/idf_component.yml` pins `yoziru/tesla-ble` **v6.4.0** with fail-closed hash-checked patches in `patches/tesla-ble/`. `teslamotors/vehicle-command` is normative for BLE protocol behavior; record departures in [ADR-0005](docs/adr/0005-tesla-ble-seam.md). PSA changes must preserve ECDH byte order, `SHA1(shared-secret)[:16]`, HMAC/session derivation, nonce/AAD/tag layout, response-counter tag verification, key-ID derivation, and PEM/NVS keys, proved by V1 harness vectors ([ADR-0002](docs/adr/0002-idf6-mbedtls4-crypto-seam.md)).
- Agent/config-only work must not alter firmware behavior, target set, dependencies, partitions, BLE commands, pairing, or sessions.

## Implementation and evidence

Follow [main/AGENTS.md](main/AGENTS.md), [main/logic/AGENTS.md](main/logic/AGENTS.md), [protocol rules](.agents/rules/ble-tesla-protocol.md), and [size rules](.agents/rules/firmware-size-budget.md).

- Critical memory measure is INTERNAL **largest contiguous free block**, not total free heap. Bound responses, check allocation failures, contain exceptions at HTTP/MCP, C callback, and task boundaries, and follow the [lock/task contract](docs/ARCHITECTURE.md#concurrency-normative-contract) (snapshot under lock, no logging/network/storage under leaf locks; lock-free `esp_timer_get_time()` permitted under mailbox mux). Reboot loops are safety failures.
- Pure decisions belong in `main/logic/` with host tests and registered ownership.
- **Verification:** Run narrow relevant checks during iteration, then `scripts/check-local.sh --candidate --firmware` on the committed candidate before pushing (host tests, protocol harness, Linux sanitizers via Docker, four-target build verification `scripts/idf-docker.sh ./scripts/ci-build-verify.sh "$(cat version.txt)" "$(git rev-parse HEAD)"`, and pre-push receipt). Omit `--firmware` only when firmware build evidence is inapplicable. Standalone checks live in [test/README.md](test/README.md#run-it) (`run-mock-tests.sh`, `repo-lint.sh`, `run-sanitizer-tests.sh`, `test-build-contracts.sh`, `test-pr-gates.sh`, `tools/agent-config/selftest.sh`); use only a throwaway RSA key for signer tests. Report host, four-target build, disposable signing, remote CI, USB/hardware, OTA, live vehicle/API, and browser evidence separately; mark unexercised boundaries **not run**.

## Secrets and delivery

- **NVS is secret material** (WiFi, VIN, MQTT, private keys, BLE sessions): never print, upload, archive, diff, or commit a dump. Global `$tesla-key-nvs` stays outside this repository.
- **`partitions.csv` is immutable** without an explicit migration: NVS `0x9000/0x6000`, otadata `0xf000/0x2000`, `ota_0` `0x20000` and `ota_1` `0x210000` (`0x1f0000` each). Ordinary OTA preserves keys/sessions; NVS erase/restore/forced keygen requires explicit approval and a backup/rollback plan.
- **Unsigned images are not flashable.** Real `OTA_SIGNING_KEY` belongs exclusively to protected publication (PR code, hooks, and tests never receive it). Never read, copy, or materialize the offline key; hooks permit only an explicitly authorized, unchained `espsecure.py sign_data`/`sign-data --keyfile` invocation. Preserve the [signing/publication contract](docs/SECURITY.md#release-pipeline-and-trust-boundaries). Live evcc checks use `scripts/e2e_evcc.sh` with explicit scopes.

## Documentation

- English, concise prose, one authoritative owner per topic ([docs/README.md](docs/README.md)). Update the owner with code/config changes; do not duplicate catalogs here.
- Skills live under `.agents/skills/` (`$skill-name`; legacy `/skill-name` is historical); multi-step delivery/recovery/flash shell workflows live in `scripts/` (`ship-deliver.sh`, `usb-recovery.sh`, `ota-release-verify.sh`, `flash-esp32.sh`). Read-only Antigravity reviewers live under `.agents/agents/` (`tools: [read_file]`, `commandExecutionPolicy: "off"`, `inheritMcp: false`). Hook policy lives in `.agents/hooks.json` and `tools/agent-hooks/`, validated by `tools/agent-config/selftest.sh` (`scripts/with-host-python.sh` selects host Python).

## PR and review

- Complete applicable local checks and reviews on the committed candidate before pushing: `$skill-audit`, `$project-review` (focused review never certifies whole-project; material `DOC-QUALITY` findings block clean), `$pr-hygiene` (`$pr-hygiene` is required at PR creation, every push, and every merge), plus `$feature-docs` and `$vehicle-command-audit` whenever `tools/agent-hooks/pr-gate-lib.sh` classifies them relevant.
- Strict Renovate maintenance and diff-verified digest-only `tools/browser/Dockerfile` bumps (`gate_is_renovate_maintenance` / `gate_is_renovate_maintenance_pr`) require no manual merge records; mixed changes and project dependency updates keep normal gates.
- Records bind the exact 40-hex PR head SHA and expire on every push (enforced locally by hooks and server-side by `pr-policy / current-head-records`). Ordinary PRs skip GitHub build jobs unless `signed-preview` is requested; main/manual publication runs the full four-target producer + independent rebuild before protected signing.
- Only accepted, separately authorized merge command (exact single-line CLI):
  ```text
  gh --repo github.com/0Bu/tesla-key-esp32 pr merge <numeric-pr> --match-head-commit <full-40-hex-head-sha> --squash
  ```
  No admin/auto/queue, merge/rebase, alternate API/repo, or compound prefix.
