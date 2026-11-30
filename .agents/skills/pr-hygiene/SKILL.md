---
name: pr-hygiene
description: Read-only screen of this PR's commits, title/body and touched documentation for personal or private information (LAN IP addresses, MAC addresses, vehicle VINs, WiFi network names, hostnames, phone numbers, emails, private session/transcript links) and for content not written in English. Reports findings and the exact gate record only; never edits a commit, a file or a PR body, and never commits, pushes, merges, releases, flashes, OTAs, or contacts a live device/vehicle unless the user separately authorizes implementation.
---

Invoke `$pr-hygiene`. Read [AGENTS.md](../../../AGENTS.md) first; this workflow grants no
additional authorization. Canonical skills live under `.agents/skills/`; hooks enforce local policy.

# pr-hygiene — screen commits, PRs and docs for private data and non-English text

`$skill-audit` and `$project-review` audit code/config/doc coherence, not whether PR titles, bodies,
commits, or touched doc prose leak private data or non-English text. `$pr-hygiene` is the
dedicated gate for both, checked at PR creation, every push, and merge (exempt at merge/check
only via `gate_is_renovate_maintenance_pr` for `.github/workflows/renovate.yaml`,
`.github/renovate.json`, or digest-only `tools/browser/Dockerfile` bumps) — never infer
readiness from `$skill-audit` or `$project-review`. `$project-review` checks repo doc language,
but neither screens PR titles/bodies/commits for language or screens any content for private data.

## What counts as a finding

### `PRIVACY-LEAK` — personal or private information

- A full or partial private-use IP address standing in for a real device (including a bare
  last-octet shorthand used for "the board on the bench"). Documentation examples must use
  `<ESP32-IP>`, the IPv4 documentation ranges `192.0.2.0/24`, `198.51.100.0/24` or
  `203.0.113.0/24`, or the IPv6 documentation prefix `2001:db8::/32`; do not guess that an
  arbitrary RFC1918 address is generic. Universal addresses such as `0.0.0.0`, `127.0.0.1`,
  the device's fixed setup address, and loopback proxy URLs are not findings.
- A real device MAC address — the vehicle's own, a nearby BLE peer's, or a network interface's
  (Ethernet/W5500, WiFi AP/mesh node) — even when only its OUI and suffix are shown. A generic,
  locally administered placeholder (`aa:bb:cc:dd:ee:ff`) is not a finding.
- A real Tesla VIN (17 chars, `[A-HJ-NPR-Z0-9]`) used as an "example" instead of this project's
  own `<VIN>` placeholder convention.
- A real WiFi network/mesh SSID, router/NAS hostname, or syslog/MQTT broker address that
  identifies the reporter's home network, instead of a generic placeholder (`MyWiFi`, plain
  prose like "the test device") or a documentation-reserved value.
- A personal email address, phone number or physical address. A well-known convention is not a
  finding on its own — `git@github.com` in an SSH remote (`git@github.com:owner/repo`) and a
  service-generated noreply commit address are standard publication metadata, not leaks.
- A private session/transcript URL, non-public ticket or internal dashboard link, or a URL carrying
  an authentication token. A public documentation or source permalink is not a finding.
- The board's own diagnostic MAC (this firmware's `sys.board_mac`) is intentionally visible
  on-device (see `docs/API.md` `/status?redact=1` and `main/logic/status_model.hpp`); quoting
  that design choice is not itself a finding. Only a value that is plausibly the tester's own
  real hardware or network, written into PR/commit prose, is.

### `LANGUAGE` — content not written in English

- A PR title or PR-body paragraph written wholly or partly in a language other than English.
- A commit subject or body not written in English.
- Non-English prose in a touched Markdown/doc file. A sentence that quotes the literal historical
  string a piece of code or UI produced in another language (for example, a PR describing what an
  old localized display label actually rendered on screen) is not itself a finding — the
  surrounding descriptive prose must still be English.

## How to run the audit

Work in this order — a single read-only pass: enumerate → check → report → stop.

1. **Enumerate the exact content in scope for the current PR/commit range**: the PR title and
   body (use the exact proposed title and body for any pre-push review), every commit message in
   `<merge-base>..HEAD`, and the prose of every touched `*.md` file (plus any other doc format the
   diff adds). Also skim the diff of touched non-doc files for an obviously real IP/MAC/VIN/SSID
   hardcoded as data or in a comment — the same leak is just as real inside source as inside a PR
   body.
2. **Classify each piece of text** against the two finding categories above. Do not flag a
   generic/placeholder value, a universal address, or a well-known syntax convention. A quoted
   historical fact may explain non-English UI text, but it never makes a real private value safe
   to republish.
3. **Verify before asserting.** A partial IP/MAC needs enough surrounding context to tell a real
   device reference from an unrelated decimal (a version string, a percentage, a numbered list).
   A language flag needs an actual non-English sentence, not a single loanword or a proper noun.
4. **Report, do not correct.** Every finding gets its exact location and the minimal fix (a
   generic replacement value, or a translation) — proposed, not applied, during an audit-only run.
5. **Report gate readiness and stop.** If and only if nothing is found, provide the exact record
   for a separately authorized PR-body update, then stop without self-invocation, edits, or
   re-audits (a later independent run verifies any authorized fix on the new head):

   ```
   - [x] `$pr-hygiene` clean — content gate @ <full-40-hex-sha>
   ```

## The PR gate

[`tools/agent-hooks/require-pr-gates.sh`](../../../tools/agent-hooks/require-pr-gates.sh) requires
a unique `$pr-hygiene` record stamped with the exact current head at PR creation, push, and merge
(exempt at merge/check only via `gate_is_renovate_maintenance_pr`, regardless of author). Ordinary
merges also require `$local-checks`, `$project-review`, and applicable conditional gates
(`$feature-docs`, `$vehicle-command-audit`); `pr-policy`'s aggregate `--check` requires every
applicable record including `$skill-audit`. Records live only in the PR body and follow the same
recognized/rejected rules as `$skill-audit`'s *The PR gate* (fenced, quoted, HTML, dynamic,
ambiguous, duplicate, or stale-head forms fail closed).

For a new PR, supply the record in the initial body; for an existing PR, update the body before
push; any new commit invalidates the stamp at every checkpoint.

## Report structure

```
# PR hygiene — tesla-key-esp32 (<date>)

## Summary
<1–3 sentences: what was checked (commit range, PR title/body, touched docs) and how many findings.>

## Findings
For each, in priority order:
### [PRIVACY-LEAK|LANGUAGE] <short title>
- **Where:** PR title | PR body | commit `<short-sha>` | `path:line`
- **What:** the exact leaking value or non-English text (redact the value itself in the report if
  quoting it verbatim would repeat the leak)
- **Proposed fix:** the exact generic replacement or translation; not applied during this audit

## Coverage
<PR title/body, each commit message, each touched doc: ✓ clean / ✗ finding above.>

## Gate
<ready record for a separately authorized PR-body update | withheld — findings still open>
```

A clean run is a valid outcome: PR title/body, every commit message and every touched doc ✓,
zero edits, gate record ready but not inserted.
