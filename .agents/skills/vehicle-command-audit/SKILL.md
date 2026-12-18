---
name: vehicle-command-audit
description: Read-only three-way conformance audit of tesla-key-esp32 against teslamotors/vehicle-command and the capabilities of the pinned yoziru/tesla-ble. Report upstream/local/feasibility findings; do not edit code/docs/dependencies, publish, or contact a vehicle unless the user separately authorizes implementation.
---

Invoke `$vehicle-command-audit`. Read [AGENTS.md](../../../AGENTS.md) first; no extra authorization is implied.

# vehicle-command-audit — upstream conformance audit against teslamotors/vehicle-command

This firmware is a **BLE↔HTTP proxy for a Tesla**, built on **yoziru/tesla-ble** (a C++ port),
which itself mirrors Tesla's official Go SDK **teslamotors/vehicle-command**. `$vehicle-command-audit`
checks the firmware against that authoritative upstream reference and reports drift.

> **Read-only boundary.** An audit request authorizes source retrieval, repository inspection, and a
> report only. Do not edit code/docs/dependencies, create tracking items, commit, push, merge,
> release, flash, OTA, or contact/wake/command a vehicle. Any accepted fix is a separately
> authorized implementation task.

It is the *external-conformance* counterpart to [`$project-review`](../project-review/SKILL.md)
(internal coherence). project-review asks "do our code/docs/config/build agree with **each
other**?"; this skill asks "do they agree with **Tesla's protocol**, and is each proposed fix
**physically possible** with the library we link?"

## The one rule that makes this skill different — the **tesla-ble feasibility gate**

`teslamotors/vehicle-command` is the **truth**, but we link **yoziru/tesla-ble** (pinned in
[`main/idf_component.yml`](../../../main/idf_component.yml), currently `v6.4.0` — read the pin
first). The Go SDK exposes commands, builders, fields, and enums that the pinned C++ port may lack,
so every check is **three-way**:

```
1. UPSTREAM truth  — does teslamotors/vehicle-command say/do X?
2. LOCAL behaviour — does the firmware do X?
3. FEASIBILITY     — CAN tesla-ble <pin> do X? (builder, enum, and API support)
```

| upstream says X | we do X | tesla-ble can do X | → correct action |
|---|---|---|---|
| yes | no | **yes** | **recommend a code fix** to match upstream, including every cross-cutting sink |
| yes | no | **no** | **do not recommend local protocol code**; propose a doc note and/or separately authorized library-bump tracking item |
| yes | yes | yes | conformant — verify docs *describe* it accurately |
| no  | yes | — | we do *more* than upstream (e.g. a clamp). Fine if safe and documented; flag only if it hides a caller error |

**Role gate (Charging Manager only).** This device enrolls a **Charging-Manager key only** (charging
+ wake). Commands outside that role (lights/horn/sentry/climate/locks) are rejected by the car even
when `tesla-ble` has a builder; docs implying a role-denied command works are defects. Never
hand-edit managed components; propose an authorized pin/patch migration instead.

## Sources and comparison dimensions

Use raw source (`teslamotors/vehicle-command` at `main`, `yoziru/tesla-ble` at the `main/idf_component.yml` pin) or an authorized GitHub read when an HTML/private endpoint fails; a 403/404 alone is not evidence that a feature is absent. Role scope lives in protocol prose, not enum names.

Inspect all 13 protocol dimensions and local/upstream paths in [dimensions.md](references/dimensions.md) against the reviewed revisions (previous audit results are not evidence).

## How to run

1. **Confirm the pin** (`main/idf_component.yml`) — check every feasibility question against that
   exact version (not "latest"); if the pin differs from the listed layout, re-verify dimension 9 first.
2. **Audit each dimension** against raw upstream source, pinned `tesla-ble`, local code, and owning
   docs using the three-way and role gates. Classify each divergence as `technical`, `logical`,
   `documentation`, or `gap`.
3. **Refute by default** — verify against `tesla-ble` at the pin before claiming a divergence is
   fixable locally, and separate **confirmed** from **suspected**.
4. **Recommend the smallest safe fix** — prefer doc fixes when firmware is conformant; propose code
   only when all gates clear, listing every cross-cutting sink from `$project-review`. Never edit
   generated dependency trees during the audit.
5. **Write the report** (below), stating explicitly that no fixes were applied.

## Report structure

```
# vehicle-command audit — tesla-key-esp32 (<date>)  ·  tesla-ble pin: <pin>

## Summary
<reviewed SHAs/pin, scope, conformance and findings by severity; no presumed favorable verdict.>

## Findings   (priority order)
### [CATEGORY/SEV] <title>
- Upstream truth: <fact> — `<vehicle-command path>` (quote)
- tesla-ble <pin>: <can / cannot do it> — `<tesla-ble path>` (the feasibility gate result)
- Local: `<file:line>` (code) and/or `<doc:line>` (the claim)
- Verdict: technical | logical | documentation | gap · confirmed | suspected
- Proposed fix: <doc edit | code edit only if all gates clear | library-bump tracking item>, including every place that must move together

## Conformant (re-verified, no change)
<the dimensions that match upstream — name them, so "no finding" is an asserted result, not a gap in coverage.>

## Blocked by tesla-ble <pin> (cannot fix in code)
<divergences from upstream that the pinned library can't express — documented as such, optionally a pin-bump item.>

## Prioritized actions
1. <must-fix> … 2. <should-fix> … 3. <nice-to-have> …

## PR gate record
When clean, provide this record for a separately authorized PR-body update:
- [x] `$vehicle-command-audit` clean — merge gate @ <full-40-hex-sha>
```

Order by user impact: a role/protocol mismatch that misleads a user or breaks evcc outranks a
comment nit. Keep findings tight and actionable — someone should be able to fix the project from
the report without re-deriving the upstream context.
