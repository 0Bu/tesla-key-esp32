# tesla-key-esp32

ESP-IDF firmware exposing a Tesla BLE Charging Manager key through local HTTP/MCP, evcc,
MQTT/Home Assistant, a web UI and signed OTA. This is the canonical policy for every coding runner.
Read task-specific contracts through the [documentation index](docs/README.md).

## Authorization and ownership

- Analysis, review, audit, diagnosis and triage are read-only by default: inspect and test, then report.
  They do not authorize edits, formatting, commits, pushes, PR changes, merges, releases,
  publication, signing, flash, OTA, NVS operations or live device/vehicle contact.
- An implementation request permits scoped repository edits and proportionate local tests; it does
  not authorize commit, push, PR/stamp, merge, release, Pages, real-key signing or physical/live
  mutation. An explicit user invocation of `$deploy` authorizes the current task's commit, push,
  PR creation/updates, canonical squash merge of the verified head, resulting protected Dev
  signing/publication and standard `$deploy-bench` steps on the intended USB bench for a firmware
  deployment. Unless repository-only scope or an explicitly requested bench test applies, `$deploy`
  passively checks over USB for one unambiguous ESP32 bench running `tesla-key-esp32` firmware
  (covering the local bench-isolation assumption for that lone USB `tesla-key-esp32` board unless
  inventory, session or runtime evidence indicates a production or VIN-configured board in BLE
  range): if confirmed, run `$deploy-bench`; if absent, ambiguous, foreign firmware, unreadable or
  excluded, skip bench acceptance without asking and report why. Direct `$deploy-bench` (and
  explicitly requested bench tests in `$deploy`) keeps the full fail-closed interactive bench
  scope: board identification, explicit VIN/isolation proof, scoped USB preflight/reset/reads
  (including targeted cross-flashing of an identified bench running foreign firmware), verified
  signed app-only flash, final otadata activation and same-board passive acceptance. Honor a
  narrower scope specified by the user. Carry these approvals through delegated steps. Ask only for
  missing target information or actions outside the invoked workflow. Automatic skill selection
  grants no authority.
  Stable Releases, production delivery, OTA, NVS/identity changes and vehicle/cluster actions remain
  outside these two invocations.
  The user's own invocation of `$ci-heal` (not an agent's or another
  workflow's decision to run it) is the explicit authorization for its attested
  PR-body record edits and its pushes of an already-committed fix to the active PR branch, up to
  its iteration limit. It never authorizes a commit or a review; a merge still needs the user's
  separate authorization for that exact PR.
- A live read can wake the car. Default to collected/local evidence; require explicit user authorization
  for the target and live scope before contacting a board, vehicle or evcc endpoint. Command and charge-toggle scopes
  are separate. Never pair, wake, reboot, erase evidence or change identity from a review request.
- Preserve user changes. Before integration inspect status, `origin/main`, merge-base and
  intervening changes. Do not reset, stage, stash, overwrite or rewrite history without that
  exact authorization.
- Recommended `main` hygiene (guidance, not a hard blocker): before starting new feature/bug
  work and when wrapping up (especially after a PR merge), check whether refreshing `origin/main`
  and fast-forwarding local `main` makes sense. Prefer starting new tasks on a fresh branch or
  worktree from current `origin/main`, and fast-forwarding local `main` when clean (returning to
  `main` after a merge when safe; never force-update, stash, or overwrite dirty/unrelated work,
  and keep branch deletion subject to applicable authorization).
- The lead owns requirements, architecture, integration and conflicts. Implementers have disjoint
  paths. Serialize shared builds, signing, hardware, vehicle and Git operations. Final certification
  comes from an independent read-only reviewer, not the implementer of that area.
- P1/P2 security, signing, NVS, pairing, partition or vehicle-safety findings stop completion until
  fixed or escalated.

## Fixed contracts

- Targets: exactly `esp32`, `esp32s3`, `esp32c3`, `esp32c6`; never add, omit or silently skip one.
  `scripts/ci-build-all.sh` is the CI entry point.
- `esp-idf-toolchain.txt` pins ESP-IDF **v6.1.1** and its container digest. Use
  `scripts/idf-docker.sh`; preserve its **1.5 CPU / 1800 MiB** limits. Do not substitute host IDF.
- `main/idf_component.yml` pins `yoziru/tesla-ble` **v6.4.0**. The ordered, hash-checked series in
  `patches/tesla-ble/` is fail-closed. Pins, patches, locks, trims, wire behavior and key compatibility
  require a separately authorized dependency migration and protocol-vector review.
- `teslamotors/vehicle-command` is normative for BLE protocol behavior. Record every departure in
  [ADR-0005](docs/adr/0005-tesla-ble-seam.md). PSA changes must preserve ECDH byte order,
  `SHA1(shared-secret)[:16]`, HMAC/session derivation, nonce/AAD/tag layout, response-counter tag
  verification, key-ID derivation and existing PEM/NVS keys. Prove them with V1 harness vectors;
  [ADR-0002](docs/adr/0002-idf6-mbedtls4-crypto-seam.md) owns rationale.
- Agent/configuration-only work must not alter firmware behavior, target set, dependencies,
  partitions, BLE commands, pairing or sessions.

## Implementation and evidence

Follow [main/AGENTS.md](main/AGENTS.md), [main/logic/AGENTS.md](main/logic/AGENTS.md),
[protocol rules](.agents/rules/ble-tesla-protocol.md) and
[size rules](.agents/rules/firmware-size-budget.md) for their scopes.

The critical memory measure is INTERNAL **largest contiguous free block**, not total free heap. Use bounded responses,
check allocation failures, and contain all exceptions at HTTP/MCP, C callbacks and task boundaries.
Follow the [lock/task contract](docs/ARCHITECTURE.md#concurrency-normative-contract): snapshot leaf
state under lock, use after unlock; no logging, network or storage work under leaf cache/result locks.
The allocation-free, RTOS-lock-free `esp_timer_get_time()` read may also run under the mailbox mux
to linearize RX arrival and empty-queue expiry.
Background status and telemetry consume caches and preserve sleep debounce, retry/backoff and
foreground-command arbitration. Reboot loops are safety failures.

Pure decisions belong in `main/logic/`, with host tests and registered ownership. Include new files
in the committed candidate before the local push check. Firmware integration also requires pinned IDF
compilation; host tests do not compile the ESP/NimBLE/NVS/FreeRTOS shells.

Use the narrowest relevant checks, then the full contract before handoff:

`scripts/check-local.sh --candidate --firmware` orchestrates the full committed-candidate handoff
(host checks, protocol harness, Linux sanitizers via pinned Docker on macOS, and four-target
verification) and writes the pre-push receipt. Omit `--firmware` only when firmware build
evidence is not applicable; omit `--candidate` only for uncommitted local runs. Use only a
generated throwaway RSA key for signer tests, and check syntax, relative Markdown links and
`git diff --check`. [Host tests](test/README.md#run-it) owns standalone host/lint/gate checks
(`run-mock-tests.sh` including `--require-all`, `repo-lint.sh`, `run-sanitizer-tests.sh`,
`test-build-contracts.sh`, `test-pr-gates.sh`, `tools/agent-config/selftest.sh`); four-target
build verification runs
`scripts/idf-docker.sh ./scripts/ci-build-verify.sh "$(cat version.txt)" "$(git rev-parse HEAD)"`
(`<display-version> <source-sha>`). [Development](docs/DEVELOPMENT.md) owns build and verification
contracts.
Report host, four-target build, disposable signing, remote CI, USB/hardware, OTA, live vehicle/API
and browser/visual evidence separately. Mark unexercised boundaries **not run**; compilation never
proves signed delivery, hardware, pairing, key reuse, sleep/wake or release acceptance.

## Secrets and delivery

NVS is secret material: WiFi, VIN, MQTT settings, private keys and sessions. Never print, upload, attach, archive,
diff or casually inspect a dump, or put one in the repository. Global `nvs-backup`, `nvs-restore`
and `nvs-delete` skills stay outside this project.

`partitions.csv` is immutable without an explicit migration: NVS `0x9000/0x6000`, otadata
`0xf000/0x2000`, OTA starts `0x20000` and `0x210000`, each `0x1f0000` bytes.
Ordinary OTA must preserve keys/sessions. NVS erase, forced generation, restore or identity change
needs explicit approval and a backup/rollback plan. Firmware rollback does not recover NVS.

Unsigned images are not flashable. Flash/OTA requires explicit scope plus signed-image verification.
The real `OTA_SIGNING_KEY` belongs only to protected publication; PR code, hooks and tests never
receive it. Never read, copy, materialize or use the offline key. The hook permits only an explicitly
authorized, unchained `espsecure.py sign_data`/`sign-data` keyfile command; no wrapper, pipe,
redirect, copy, archive or compound use.

Preserve the [signing/publication contract](docs/SECURITY.md#release-pipeline-and-trust-boundaries):
unprivileged unsigned build, independent exact-source rebuild, protected signing, key removal,
production RSA-PSS pin, Release/Pages byte identity, immutable same-SHA key-free reuse and signed
preview revalidation/cleanup. Key/pin changes need a reviewed USB fleet migration; software TOFU
cannot rotate authority over OTA. Live evcc checks use `scripts/e2e_evcc.sh` with explicit scopes.

## Documentation

Use English, plain precise prose and the minimum sufficient explanation. Each document has a clear
purpose; each topic has one owner. Keep warnings beside risky steps, with deeper contracts linked.
Update the owner with the changed code/configuration. Do not duplicate technical catalogs here.

Skills use `$skill-name` and `.agents/skills/`; legacy `/skill-name` is historical only.
Hook policy lives in `tools/agent-hooks/`, configuration in `.agents/` and `tools/agent-config/`.
Antigravity read-only reviewers live directly under `.agents/agents/` with an explicit
read-tool list and shell/MCP inheritance disabled, validated by `tools/agent-config/selftest.sh`.
`scripts/with-host-python.sh` selects a
capable host Python for gates. Hooks are lexical defense in depth, not authorization or sandboxing.

## PR and review

- Complete the full applicable local checks and reviews on the committed candidate before pushing.
  `$skill-audit` assesses the changed contracts and affected skills/reviewers against the accepted
  baseline. `$project-review` covers the diff, affected consumers and documentation quality. Use
  full project/skill audits for an explicit whole-project review, cross-cutting migrations, target/dependency or trust
  boundary changes, and unknown/unverified baselines. Each report names baseline, scope, exclusions
  and evidence. Focused review never implies whole-project certification. Material `DOC-QUALITY`
  findings in scope prevent clean. `$pr-hygiene` is required at PR creation, every push, and every merge. It checks
  privacy and English independently of the other reviews.
- `$feature-docs` is required when its cataloged surface changes, including `.agents/` configuration
  and `scripts/with-host-python.sh`. `$vehicle-command-audit` is
  required when the BLE/command relevance classifier in `tools/agent-hooks/pr-gate-lib.sh` applies.
  Consult those skills for exact scope; no silent relevance exemptions.
- Strict Renovate maintenance (`gate_is_renovate_maintenance`, only `.github/workflows/renovate.yaml`
  or `.github/renovate.json`) and diff-verified `FROM python:<ver>-slim@sha256:<64-hex>` digest-only
  updates to `tools/browser/Dockerfile` (`gate_is_renovate_maintenance_pr`) need no manual records at
  merge/check, including `$local-checks`. Mixed changes and project dependency updates require the
  applicable checks and reviews. Human PR creation and pushes retain their normal gates; the
  exception grants no merge authority.
- Records name the exact current PR head and expire after every push. Local hooks/scripts enforce
  advisory records; server-side enforcement needs the required `pr-policy / current-head-records`
  check. GitHub validates the recorded results. Report findings with severity, path/line, cause,
  impact and evidence. Resolve P1/P2 and rerun the affected independent review.
- Ordinary PRs skip GitHub test and compile jobs. An explicit `signed-preview` request starts the
  PR artifact build and separate signing checks. Main and manual publication require the full
  host/protocol/sanitizer contract alongside producer and independent four-target builds before
  protected signing. Local records and receipts do not grant signing authority.
- The only accepted, separately authorized merge shape is:

  ```text
  gh --repo github.com/0Bu/tesla-key-esp32 pr merge <numeric-pr> --match-head-commit <full-40-hex-head-sha> --squash
  ```

  No admin/auto/queue, merge/rebase shape, alternate API/repository or compound mutation prefix.
  Local implementation completion grants no publication approval.
