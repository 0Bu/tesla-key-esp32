#!/usr/bin/env bash
# Helper to audit, format, and stamp verified PR-gate checkboxes for the current HEAD.
#
# Usage:
#   scripts/stamp-pr-gates.sh --gate <name>=<evidence> [--gate <name>=<evidence> ...] [--head <40-hex-sha>]
#   scripts/stamp-pr-gates.sh --update-pr <pr-number> --gate <name>=<evidence> ...
#   scripts/stamp-pr-gates.sh --self-test
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
lib="$root/tools/agent-hooks/pr-gate-lib.sh"
pr_gates_py="$root/tools/agent-hooks/pr_gates.py"
# shellcheck source=/dev/null
if [ ! -f "$lib" ] || [ ! -f "$pr_gates_py" ] || ! . "$lib" 2>/dev/null; then
  echo "stamp-pr-gates: cannot load pr-gate-lib.sh / pr_gates.py" >&2
  exit 2
fi
cd "$root" || exit 2

apply_gate_stamps() {
  local body="$1" sha="$2"
  shift 2
  printf '%s' "$body" | python3 "$pr_gates_py" stamp "$sha" "$@"
}

self_test() {
  local sha="0123456789abcdef0123456789abcdef01234567"
  local sample_body
  sample_body="$(cat <<BODY
## Summary
Fix some logic.

<!-- Gates -->
- [ ] \`\$local-checks\` passed — pre-push verification @ <full-40-hex-sha>
- [ ] \`\$skill-audit\` clean — PR create/push gate @ <full-40-hex-sha>
- [ ] \`\$project-review\` clean — merge gate @ <full-40-hex-sha>
- [ ] \`\$pr-hygiene\` clean — content gate @ <full-40-hex-sha>
- [ ] \`\$feature-docs\` synced — merge gate @ <full-40-hex-sha>
- [ ] \`\$vehicle-command-audit\` clean — merge gate @ <full-40-hex-sha>
BODY
)"

  # 1. Canary: refusing to stamp without gate confirmation
  if "$root/scripts/stamp-pr-gates.sh" --head "$sha" >/dev/null 2>&1; then
    echo "self-test failed: stamp-pr-gates succeeded without any --gate confirmation" >&2
    exit 1
  fi

  # 2. Canary: selective gate confirmation with comma in token
  local partial status
  partial="$(apply_gate_stamps "$sample_body" "$sha" "local-checks=check-local passed" "skill-audit=report.md, 0 findings @ $sha" "pr-hygiene=clean")"

  status="$(gate_checkbox_status "$partial" "local-checks")"
  [ "$status" = "checked $sha" ] || { echo "self-test failed on partial local-checks: $status" >&2; exit 1; }
  status="$(gate_checkbox_status "$partial" "skill-audit")"
  [ "$status" = "checked $sha" ] || { echo "self-test failed on partial skill-audit: $status" >&2; exit 1; }
  status="$(gate_checkbox_status "$partial" "project-review")"
  [ "$status" = "absent" ] || { echo "self-test failed on unconfirmed project-review: $status" >&2; exit 1; }
  status="$(gate_checkbox_status "$partial" "pr-hygiene")"
  [ "$status" = "checked $sha" ] || { echo "self-test failed on partial pr-hygiene: $status" >&2; exit 1; }
  status="$(gate_checkbox_status "$partial" "feature-docs")"
  [ "$status" = "absent" ] || { echo "self-test failed on unconfirmed feature-docs: $status" >&2; exit 1; }
  status="$(gate_checkbox_status "$partial" "vehicle-command-audit")"
  [ "$status" = "absent" ] || { echo "self-test failed on unconfirmed vehicle-command-audit: $status" >&2; exit 1; }

  # Verify evidence comments exist with preserved commas and re-stamping does not duplicate them
  if ! echo "$partial" | grep -q "<!-- evidence: report.md, 0 findings @ $sha -->"; then
    echo "self-test failed: evidence comment with comma missing or corrupted in partial stamp" >&2
    exit 1
  fi
  local restamped count
  restamped="$(apply_gate_stamps "$partial" "$sha" "local-checks=check-local passed" "skill-audit=report.md, 0 findings @ $sha" "pr-hygiene=clean")"
  count="$(echo "$restamped" | grep -c "<!-- evidence: " || true)"
  [ "$count" -eq 3 ] || { echo "self-test failed: re-stamping duplicated evidence comments (count=$count)" >&2; exit 1; }

  # Partial re-stamp on the SAME sha preserves previously stamped gates; a NEW sha resets unconfirmed gates
  local incremental other_sha rotated
  incremental="$(apply_gate_stamps "$partial" "$sha" "project-review=review clean")"
  status="$(gate_checkbox_status "$incremental" "local-checks")"
  [ "$status" = "checked $sha" ] || { echo "self-test failed: same-SHA incremental stamp dropped local-checks: $status" >&2; exit 1; }
  status="$(gate_checkbox_status "$incremental" "skill-audit")"
  [ "$status" = "checked $sha" ] || { echo "self-test failed: same-SHA incremental stamp dropped skill-audit: $status" >&2; exit 1; }
  status="$(gate_checkbox_status "$incremental" "pr-hygiene")"
  [ "$status" = "checked $sha" ] || { echo "self-test failed: same-SHA incremental stamp dropped pr-hygiene: $status" >&2; exit 1; }
  status="$(gate_checkbox_status "$incremental" "project-review")"
  [ "$status" = "checked $sha" ] || { echo "self-test failed: same-SHA incremental stamp missed project-review: $status" >&2; exit 1; }
  other_sha="1111111111111111111111111111111111111111"
  rotated="$(apply_gate_stamps "$incremental" "$other_sha" "project-review=review clean")"
  status="$(gate_checkbox_status "$rotated" "skill-audit")"
  [ "$status" = "absent" ] || { echo "self-test failed: new-SHA stamp preserved stale skill-audit: $status" >&2; exit 1; }

  # Intentionally deleted conditional gates stay deleted unless explicitly passed via --gate
  local trimmed_body trimmed_stamped
  trimmed_body="$(printf '%s\n' "$sample_body" | grep -vE 'feature-docs|vehicle-command-audit')"
  trimmed_stamped="$(apply_gate_stamps "$trimmed_body" "$sha" "skill-audit=clean" "pr-hygiene=clean")"
  if echo "$trimmed_stamped" | grep -qE 'feature-docs|vehicle-command-audit'; then
    echo "self-test failed: deleted conditional gates were re-inserted" >&2
    exit 1
  fi

  # Preserve unrelated evidence, inline <!-- prose, and quoted/fenced/indented/HTML examples byte-for-byte;
  # gate_checkbox_status must agree with apply_gate_stamps (no ambiguous/absent regressions).
  local protected_body protected_stamped protected_twice protected_prefix
  IFS= read -r -d '' protected_prefix <<'PRESERVE' || :
<!-- evidence: unrelated-review -->
<!-- gate: unrelated-gate -->

Fixed parser handling of inline `<!--` mentions in Markdown prose.

````markdown
- [ ] `$skill-audit` clean — PR create/push gate @ <full-40-hex-sha>
  <!-- evidence: fenced-example -->
```
- [ ] `$project-review` clean — merge gate @ <full-40-hex-sha>
````

~~~markdown
- [ ] `$pr-hygiene` clean — content gate @ <full-40-hex-sha>
~~~

> - [ ] `$feature-docs` synced — merge gate @ <full-40-hex-sha>
> <!-- evidence: quoted-example -->

    - [ ] `$vehicle-command-audit` clean — merge gate @ <full-40-hex-sha>

<details>
- [ ] `$skill-audit` clean — PR create/push gate @ <full-40-hex-sha>
</details>

<script>
- [ ] `$project-review` clean — merge gate @ <full-40-hex-sha>
</script>

<!-- active records below -->
PRESERVE
  protected_body="$protected_prefix
$sample_body"
  protected_stamped="$(apply_gate_stamps "$protected_body" "$sha" "skill-audit=clean" "pr-hygiene=new-evidence")"
  [[ "$protected_stamped" == "$protected_prefix"* ]] || { echo "self-test: unrelated Markdown/evidence changed" >&2; exit 1; }
  protected_twice="$(apply_gate_stamps "$protected_stamped" "$sha" "skill-audit=clean" "pr-hygiene=new-evidence")"
  [[ "$protected_twice" == "$protected_stamped" ]] || { echo "self-test: restamp changed preserved content or duplicated evidence" >&2; exit 1; }
  status="$(gate_checkbox_status "$protected_stamped" "skill-audit")"
  [ "$status" = "checked $sha" ] || { echo "self-test: HTML/inline-comment body broke gate_checkbox_status (skill-audit=$status)" >&2; exit 1; }
  status="$(gate_checkbox_status "$protected_stamped" "pr-hygiene")"
  [ "$status" = "checked $sha" ] || { echo "self-test: HTML/inline-comment body broke gate_checkbox_status (pr-hygiene=$status)" >&2; exit 1; }

  # 3. All gates confirmed
  local all_stamped
  all_stamped="$(apply_gate_stamps "$sample_body" "$sha" \
    "local-checks=passed" \
    "skill-audit=passed" \
    "project-review=passed" \
    "pr-hygiene=passed" \
    "feature-docs=synced" \
    "vehicle-command-audit=passed")"

  for g in local-checks skill-audit project-review pr-hygiene feature-docs vehicle-command-audit; do
    status="$(gate_checkbox_status "$all_stamped" "$g")"
    [ "$status" = "checked $sha" ] || { echo "self-test failed on $g: $status" >&2; exit 1; }
  done

  # 4. Canary: token injection & non-numeric PR attempts fail closed
  if "$root/scripts/stamp-pr-gates.sh" --head "$sha" --gate "pr-hygiene=bad"$'\n'"token" >/dev/null 2>&1; then
    echo "self-test failed: stamp-pr-gates accepted token with newline" >&2
    exit 1
  fi
  if "$root/scripts/stamp-pr-gates.sh" --head "$sha" --gate "pr-hygiene=bad-->token" >/dev/null 2>&1; then
    echo "self-test failed: stamp-pr-gates accepted token with -->" >&2
    exit 1
  fi
  if "$root/scripts/stamp-pr-gates.sh" --update-pr "../evil" --head "$sha" --gate "pr-hygiene=clean" >/dev/null 2>&1; then
    echo "self-test failed: stamp-pr-gates accepted non-numeric PR selector" >&2
    exit 1
  fi

  echo "stamp-pr-gates: self-test PASS"
}

target_head=""
update_pr=""
is_self_test=0
confirmed_gates=()
gate_entries=()

parse_gate_arg() {
  local entry="$1"
  local name="${entry%%=*}"
  local token="${entry#*=}"
  if [ "$name" = "$token" ]; then
    echo "stamp-pr-gates: --gate <name>=<evidence> requires non-empty evidence token or report path" >&2
    exit 2
  fi
  case "$name" in
    local-checks|skill-audit|project-review|pr-hygiene|feature-docs|vehicle-command-audit) ;;
    *) echo "stamp-pr-gates: unknown gate name: $name" >&2; exit 2 ;;
  esac
  if [ -z "$token" ]; then
    echo "stamp-pr-gates: empty evidence token for gate: $name" >&2
    exit 2
  fi
  if [[ "$token" =~ [$'\r\n'] ]] || [[ "$token" == *"-->"* ]]; then
    echo "stamp-pr-gates: evidence token must not contain newlines or HTML comment delimiters (-->)" >&2
    exit 2
  fi
  confirmed_gates+=("$name")
  gate_entries+=("$name=$token")
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --head) [ "$#" -ge 2 ] || exit 2; target_head="$2"; shift 2 ;;
    --update-pr|--pr) [ "$#" -ge 2 ] || exit 2; update_pr="$2"; shift 2 ;;
    --gate) [ "$#" -ge 2 ] || exit 2; parse_gate_arg "$2"; shift 2 ;;
    --self-test) is_self_test=1; shift ;;
    *) echo "stamp-pr-gates: unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [ "$is_self_test" = 1 ]; then
  self_test
  exit 0
fi

if [ "${#confirmed_gates[@]}" -eq 0 ]; then
  echo "stamp-pr-gates: refusing to stamp without verified gate confirmation (--gate <name>=<evidence>)" >&2
  exit 2
fi

if [ -z "$target_head" ]; then
  target_head="$(git -C "$root" rev-parse HEAD)"
fi

if ! printf '%s' "$target_head" | grep -Eq '^[0-9a-f]{40}$'; then
  echo "stamp-pr-gates: target head must be a 40-hex SHA" >&2
  exit 2
fi

if [ -n "$update_pr" ]; then
  if ! [[ "$update_pr" =~ ^[1-9][0-9]*$ ]]; then
    echo "stamp-pr-gates: --update-pr must be a positive integer" >&2
    exit 2
  fi
  command -v gh >/dev/null 2>&1 || { echo "stamp-pr-gates: gh CLI required for --update-pr" >&2; exit 2; }
  current_body="$(GH_HOST=github.com GH_REPO=github.com/0Bu/tesla-key-esp32 gh pr view "$update_pr" --repo github.com/0Bu/tesla-key-esp32 --json body -q .body)"
  updated_body="$(apply_gate_stamps "$current_body" "$target_head" "${gate_entries[@]}")"
  tmp_body="$(mktemp "${TMPDIR:-/tmp}/tesla-stamp-body.XXXXXX")"
  trap 'rm -f -- "$tmp_body"' EXIT
  printf '%s\n' "$updated_body" > "$tmp_body"
  GH_HOST=github.com GH_REPO=github.com/0Bu/tesla-key-esp32 gh pr edit "$update_pr" --repo github.com/0Bu/tesla-key-esp32 --body-file "$tmp_body"
  echo "stamp-pr-gates: updated PR #$update_pr with confirmed gates for $target_head"
else
  apply_gate_stamps "" "$target_head" "${gate_entries[@]}"
fi
