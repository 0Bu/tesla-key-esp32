#!/usr/bin/env bash
# ci-heal: Post-push CI monitoring, local failure reproduction and merge-readiness gate.
#
# Usage:
#   scripts/ci-heal.sh [--pr <number>] [--max-retries <n>] [--dry-run]
#                      [--attest <gate>=<evidence> ...] [--auto-merge]
#   scripts/ci-heal.sh --self-test
#   scripts/ci-heal.sh --help
#
# Boundaries (see .agents/skills/ci-heal/SKILL.md):
#   * ci-heal never authors a commit or runs a review. It writes records from explicit
#     attestations for local checks and independent reviews completed on the exact head.
#   * Stamping, READY and --auto-merge require: local HEAD == PR head, a successful or intentionally
#     skipped `build` check and every other check green on that head (a lone failing current-head-records counts as
#     records pending; after stamping a new run of it must pass, or its latest run when the body
#     did not change), the PR reporting MERGEABLE, and an
#     attestation for every gate the PR needs (relevance comes from the same GitHub-side
#     changed-file list the merge hook uses).
#
# Exit codes: 0 ready/diagnosed, 1 blocked or failed, 2 usage/configuration, 3 gate records withheld.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
if ! python3 -c 'import sys; raise SystemExit(sys.version_info < (3, 11))' >/dev/null 2>&1; then
  exec "$root/scripts/with-host-python.sh" bash "$0" "$@"
fi

# The relevance predicates and the record format are shared with the merge hook. Running without
# them would silently drop the conditional gates, so a missing/broken library is a hard stop.
lib="$root/tools/agent-hooks/pr-gate-lib.sh"
if [ ! -f "$lib" ] || ! . "$lib"; then
  echo "ci-heal: error: cannot load $lib — refusing to run without the shared PR-gate predicates" >&2
  exit 2
fi
for gate_fn in gate_feature_docs_relevant gate_vehicle_command_relevant \
               gate_is_renovate_maintenance gate_is_renovate_maintenance_pr \
               gate_is_browser_dockerfile_git_diff gate_pr_changed_files; do
  declare -F "$gate_fn" >/dev/null 2>&1 || {
    echo "ci-heal: error: pr-gate-lib.sh lacks $gate_fn — refusing to run" >&2
    exit 2
  }
done

REPO_SLUG="0Bu/tesla-key-esp32"
REPO_TARGET="github.com/0Bu/tesla-key-esp32"
RECORDS_CHECK="current-head-records"
ALL_GATES="local-checks skill-audit project-review pr-hygiene feature-docs vehicle-command-audit"

usage() {
  cat <<'EOF'
ci-heal — Post-Push CI Monitoring, Local Failure Reproduction & Merge-Readiness Gate

Usage:
  scripts/ci-heal.sh [options]

Options:
  --pr <number>             Pull request number (default: auto-detect from branch)
  --max-retries <n>         Maximum monitoring/push iterations (default: 3, max: 5)
  --attest <gate>=<evidence>
                            Attest that the named local check or review passed for the exact head.
                            Repeatable. Gates: local-checks, skill-audit, project-review,
                            pr-hygiene, feature-docs, vehicle-command-audit. Evidence is a short
                            single-line reference (report path, finding count). ci-heal never
                            stamps a gate without it and never runs the review itself.
  --auto-merge              After every condition holds, run the canonical squash merge
  --dry-run                 Diagnose only: no local commit/push, no stamping, no merge
  --stats                   Display historical self-evaluation statistics
  --self-test               Run offline self-test suite
  -h, --help                Show this help message

Exit codes: 0 ready/diagnosed, 1 blocked or failed, 2 usage/configuration, 3 gate records withheld.
EOF
}

show_stats() {
  if [ ! -f "$CACHE_FILE" ]; then
    echo "ci-heal: no historical run statistics found at .tmp/ci-heal-cache.json"
    return 0
  fi
  python3 - "$CACHE_FILE" <<'PY'
import json, sys

try:
    with open(sys.argv[1], "r") as f:
        data = json.load(f)
    print("================================================================================")
    print("ci-heal: HISTORICAL RUN STATISTICS")
    print("================================================================================")
    print(f"Total Recorded Runs:    {data.get('total_runs', 0)}")
    print(f"Successful Runs:        {data.get('success_runs', 0)}")
    freqs = data.get("failure_frequencies", {})
    if freqs:
        print("\nFailure Root Causes & Frequencies:")
        for cause, count in sorted(freqs.items(), key=lambda x: x[1], reverse=True):
            print(f"  - {cause}: {count}")
    runs = data.get("recent_runs", [])
    if runs:
        print(f"\nRecent Runs ({len(runs)}):")
        for r in runs[-5:]:
            print(f"  PR #{r.get('pr')} | {r.get('status')} | {r.get('iterations')} iters | score {r.get('score')} | cause: {r.get('root_cause')}")
    print("================================================================================")
except Exception as e:
    sys.stderr.write(f"ci-heal: error reading stats: {e}\n")
PY
}


# ─── thin wrappers around git/gh so the flow can be tested offline ────────────────────────────
git_local_head()      { git rev-parse HEAD; }
git_current_branch()  { git rev-parse --abbrev-ref HEAD; }
git_tree_dirty()      { [ -n "$(git status --porcelain)" ]; }
git_is_ancestor()     { git merge-base --is-ancestor "$1" "$2" 2>/dev/null; }
git_push_branch()     { git push origin "$1"; }
verify_candidate_receipt() { "$root/scripts/check-local.sh" --verify-receipt; }
sleep_seconds()       { sleep "$1"; }
stamp_gates()         { "$root/scripts/stamp-pr-gates.sh" "$@"; }

format_canonical_merge_command() {
  local pr="$1" head_sha="$2"
  printf 'gh --repo github.com/0Bu/tesla-key-esp32 pr merge %s --match-head-commit %s --squash\n' "$pr" "$head_sha"
}

# Runs the canonical squash merge with validated arguments (no eval).
merge_pr() {
  local pr="$1" head_sha="$2"
  gh --repo github.com/0Bu/tesla-key-esp32 pr merge "$pr" --match-head-commit "$head_sha" --squash
}

check_gh_cli() {
  case "${GH_HOST:-}" in
    ""|github.com) ;;
    *) echo "ci-heal: error: inherited GH_HOST targets a foreign GitHub host." >&2; exit 2 ;;
  esac
  case "${GH_REPO:-}" in
    ""|0Bu/tesla-key-esp32|github.com/0Bu/tesla-key-esp32) ;;
    *) echo "ci-heal: error: inherited GH_REPO targets a foreign repository." >&2; exit 2 ;;
  esac
  command -v gh >/dev/null 2>&1 || {
    echo "ci-heal: error: 'gh' CLI is required but not installed in PATH." >&2
    exit 2
  }
}

detect_pr() {
  local pr_input="$1"
  if [ -n "$pr_input" ]; then
    printf '%s' "$pr_input"
    return 0
  fi
  local branch detected
  branch="$(git_current_branch 2>/dev/null || true)"
  if [ -z "$branch" ] || [ "$branch" = "HEAD" ]; then
    echo "ci-heal: error: could not detect current branch (detached HEAD). Use --pr <number>." >&2
    exit 1
  fi
  detected="$(gh pr view --repo "$REPO_TARGET" "$branch" --json number -q .number 2>/dev/null || true)"
  if [ -z "$detected" ]; then
    echo "ci-heal: error: could not detect open PR for current branch. Use --pr <number>." >&2
    exit 1
  fi
  printf '%s' "$detected"
}

get_pr_head_sha() {
  local pr="$1"
  gh pr view --repo "$REPO_TARGET" "$pr" --json headRefOid -q .headRefOid
}

get_pr_head_ref() {
  local pr="$1"
  gh pr view --repo "$REPO_TARGET" "$pr" --json headRefName -q .headRefName
}

get_pr_body() {
  local pr="$1"
  gh pr view --repo "$REPO_TARGET" "$pr" --json body -q .body
}

watch_pr_checks() {
  local pr="$1"
  echo "ci-heal: watching CI checks for PR #$pr..."
  if gh pr checks --repo "$REPO_TARGET" "$pr" --required --watch >/dev/null 2>&1; then
    return 0
  else
    return 1
  fi
}

required_checks_pass() { gh pr checks --repo "$REPO_TARGET" "$1" --required >/dev/null 2>&1; }

fetch_failed_runs() {
  local pr="$1"
  gh pr view --repo "$REPO_TARGET" "$pr" --json statusCheckRollup -q '
    .statusCheckRollup[]?
    | select(.conclusion == "FAILURE" or .conclusion == "TIMED_OUT" or .conclusion == "STARTUP_FAILURE")
    | "\(.name) | \(.status) | \(.conclusion) | \(.detailsUrl // "")"
  '
}

# Prints one `<name>|<status>|<conclusion or state>` line per check or commit status. The rollup
# keeps every earlier run of a check at the head (for example the records check that failed before
# stamping), so one run per workflow and check name counts: a run that has not completed wins (a
# queued run may carry no start time, so sorting would hide it) and counts as not green; otherwise
# the latest completed run counts.
check_rollup() {
  local pr="$1"
  gh pr view --repo "$REPO_TARGET" "$pr" --json statusCheckRollup -q '
    [.statusCheckRollup[]?]
    | group_by([(.workflowName // ""), (.name // .context // "")])
    | map((map(select((.status // "COMPLETED") != "COMPLETED")) | first)
          // (sort_by(.startedAt // .completedAt // "") | last))
    | .[]
    | "\(.name // .context // "")|\(.status // "")|\((.conclusion // .state // "") | ascii_upcase)"
  '
}

# Prints one `<detailsUrl>|<status>|<conclusion>` line per run of the pr-policy records check.
records_check_runs() {
  local pr="$1"
  gh pr view --repo "$REPO_TARGET" "$pr" --json statusCheckRollup -q '
    .statusCheckRollup[]?
    | select(.name == "current-head-records")
    | "\(.detailsUrl // "")|\(.status // "")|\(.conclusion // "")"
  '
}

print_failed_job_logs() {
  local pr="$1"
  echo "ci-heal: fetching failure details for PR #$pr..."
  local head_sha
  head_sha="$(get_pr_head_sha "$pr")"

  local failed_runs
  failed_runs="$(gh run list --repo "$REPO_TARGET" --commit "$head_sha" --json databaseId,conclusion,name,workflowName -q '.[] | select(.conclusion == "failure" or .conclusion == "timed_out" or .conclusion == "startup_failure") | "\(.databaseId) \(.name)"' 2>/dev/null || true)"
  if [ -z "$failed_runs" ]; then
    failed_runs="$(gh run list --repo "$REPO_TARGET" --limit 5 --json databaseId,conclusion,name -q '.[] | select(.conclusion == "failure" or .conclusion == "timed_out" or .conclusion == "startup_failure") | "\(.databaseId) \(.name)"' 2>/dev/null || true)"
  fi

  if [ -n "$failed_runs" ]; then
    while read -r run_id run_name; do
      echo "--------------------------------------------------------------------------------"
      echo "ci-heal: failed run $run_id ($run_name):"
      gh run view --repo "$REPO_TARGET" "$run_id" --log-failed 2>/dev/null | tail -40 || true
      echo "--------------------------------------------------------------------------------"
    done <<< "$failed_runs"
  else
    echo "ci-heal: check failed on PR:"
    gh pr checks --repo "$REPO_TARGET" "$pr" || true
  fi
}

# Maps the failing check names to the narrowest local reproduction that should run first.
classify_failure() {
  local failed_info="$1"
  if [[ "$failed_info" == *"repo-lint"* ]]; then
    echo "repo-lint"
  elif [[ "$failed_info" == *"selftest"* || "$failed_info" == *"agent-config"* ]]; then
    echo "agent-config"
  elif [[ "$failed_info" == *"mock-test"* || "$failed_info" == *"logic-test"* ]]; then
    echo "mock-tests"
  elif [[ "$failed_info" == *"sanitizer"* ]]; then
    echo "sanitizers"
  elif [[ "$failed_info" == *"build-contract"* ]]; then
    echo "build-contracts"
  elif [[ "$failed_info" == *"pr-gate"* || "$failed_info" == *"pr-policy"* ]]; then
    echo "pr-gates"
  elif [[ "$failed_info" == *"build"* ]]; then
    echo "compiler"
  else
    echo "general-ci-failure"
  fi
}

CACHE_FILE="$root/.tmp/ci-heal-cache.json"

evaluate_and_optimize() {
  local pr="$1" status="$2" iters="$3" max_iters="$4" duration_secs="$5" root_cause="$6" files_changed="$7" lines_changed="$8"

  local score=100
  if [ "$status" != "SUCCESS" ]; then
    score=0
  else
    # Score formula: 100 for iteration 1, -15 for each additional iteration, floor 40
    score=$((100 - (iters - 1) * 15))
    if (( score < 40 )); then score=40; fi
  fi

  echo "================================================================================"
  echo "ci-heal: RUN EVALUATION SCORECARD"
  echo "================================================================================"
  echo "  Outcome:             $status"
  echo "  PR:                  #$pr"
  echo "  Iterations:          $iters / $max_iters"
  echo "  Duration:            ${duration_secs}s"
  echo "  Identified Cause:    ${root_cause:-None / Clean}"
  echo "  Fix Footprint:       not measured (placeholder counters: $files_changed files, $lines_changed lines)"
  echo "  Efficiency Score:    $score / 100"
  echo "--------------------------------------------------------------------------------"

  if [ "${dry_run:-0}" -eq 1 ]; then
    echo "ci-heal: [dry-run] skipping cache update (.tmp/ci-heal-cache.json)"
    echo "================================================================================"
    return 0
  fi

  mkdir -p "$root/.tmp"

  python3 - "$CACHE_FILE" "$pr" "$status" "$iters" "$duration_secs" "${root_cause:-None}" "$score" <<'PY'
import json, os, sys, time

cache_file = sys.argv[1]
pr = sys.argv[2]
status = sys.argv[3]
iters = int(sys.argv[4])
duration = int(sys.argv[5])
root_cause = sys.argv[6]
score = int(sys.argv[7])

data = {
    "version": 1,
    "last_updated": int(time.time()),
    "total_runs": 0,
    "success_runs": 0,
    "failure_frequencies": {},
    "recent_runs": []
}

if os.path.exists(cache_file):
    try:
        with open(cache_file, "r") as f:
            data = json.load(f)
    except Exception:
        pass

data["total_runs"] = data.get("total_runs", 0) + 1
if status == "SUCCESS":
    data["success_runs"] = data.get("success_runs", 0) + 1

if root_cause and root_cause not in ("None", "None / Clean"):
    freqs = data.setdefault("failure_frequencies", {})
    freqs[root_cause] = freqs.get(root_cause, 0) + 1

runs = data.setdefault("recent_runs", [])
runs.append({
    "pr": pr,
    "status": status,
    "iterations": iters,
    "duration_secs": duration,
    "root_cause": root_cause,
    "score": score,
    "timestamp": int(time.time())
})
data["recent_runs"] = runs[-20:]

try:
    with open(cache_file, "w") as f:
        json.dump(data, f, indent=2)
except Exception as e:
    sys.stderr.write(f"ci-heal: warning: could not update cache: {e}\n")
PY

  echo "ci-heal: knowledge updated in .tmp/ci-heal-cache.json"
  if [ -n "$root_cause" ] && [ "$root_cause" != "None" ] && [ "$root_cause" != "None / Clean" ]; then
    echo "ci-heal: failure category '$root_cause' recorded in run statistics."
  fi
  echo "================================================================================"
}

run_local_verifications() {
  local prioritized_cause="${1:-}"
  echo "ci-heal: running repository syntax, mock tests, and contract checks..."

  # Run the current failure category first when it has a supported host preflight, then run each
  # remaining host gate once (run-mock-tests.sh --require-all already owns test-build-contracts.sh).
  case "$prioritized_cause" in
    repo-lint)       "$root/scripts/repo-lint.sh" || return $? ;;
    agent-config)    "$root/tools/agent-config/selftest.sh" || return $? ;;
    mock-tests)      "$root/scripts/run-mock-tests.sh" --require-all || return $? ;;
    build-contracts) "$root/scripts/test-build-contracts.sh" || return $? ;;
    pr-gates)        "$root/scripts/test-pr-gates.sh" || return $? ;;
    *) ;;
  esac

  [ "$prioritized_cause" = repo-lint ]    || "$root/scripts/repo-lint.sh" || return $?
  [ "$prioritized_cause" = agent-config ] || "$root/tools/agent-config/selftest.sh" || return $?
  [ "$prioritized_cause" = mock-tests ]   || "$root/scripts/run-mock-tests.sh" --require-all || return $?
  [ "$prioritized_cause" = pr-gates ]     || "$root/scripts/test-pr-gates.sh" || return $?
}


# ─── attestations: the only source of gate records ────────────────────────────────────────────
attest_names=()
attest_evidence=()

parse_attest_arg() {
  local entry="$1" name token known=0 g
  name="${entry%%=*}"
  token="${entry#*=}"
  if [ "$name" = "$entry" ] || [ -z "$token" ]; then
    echo "ci-heal: --attest requires <gate>=<evidence> with a non-empty evidence reference" >&2
    exit 2
  fi
  for g in $ALL_GATES; do
    [ "$g" = "$name" ] && known=1
  done
  if [ "$known" -ne 1 ]; then
    echo "ci-heal: unknown gate for --attest: $name" >&2
    exit 2
  fi
  if [[ "$token" =~ [$'\r\n'] ]] || [[ "$token" == *"-->"* ]]; then
    echo "ci-heal: attestation evidence must be one line without '-->'" >&2
    exit 2
  fi
  attest_names+=("$name")
  attest_evidence+=("$token")
}

# Prints the evidence of the attestation for $1, or returns 1 when there is none.
attestation_for() {
  local want="$1" i=0
  while [ "$i" -lt "${#attest_names[@]}" ]; do
    if [ "${attest_names[$i]}" = "$want" ]; then
      printf '%s' "${attest_evidence[$i]}"
      return 0
    fi
    i=$((i + 1))
  done
  return 1
}

# Prints the gates the PR needs, one per line — the same set the merge/check hook enforces.
# Returns 1 when the changed-file list cannot be established (never guess).
required_gates_for_files() {
  local files_file="$1" pages_file="${2:-}" rc=0
  if gate_is_renovate_maintenance_pr "$files_file" "$pages_file"; then
    return 0
  fi
  printf '%s\n' local-checks skill-audit project-review pr-hygiene
  gate_feature_docs_relevant < "$files_file" || rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "feature-docs"
  elif [ "$rc" -ne 1 ]; then
    return 1
  fi
  rc=0
  gate_vehicle_command_relevant < "$files_file" || rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "vehicle-command-audit"
  elif [ "$rc" -ne 1 ]; then
    return 1
  fi
}

required_gates_for_pr() (
  local files_file pages_file
  files_file="$(mktemp)" || return 1
  pages_file="$(mktemp)" || { rm -f -- "$files_file"; return 1; }
  trap 'rm -f -- "$files_file" "$pages_file"' EXIT
  gate_pr_changed_files "$1" "$pages_file" > "$files_file" || return 1
  required_gates_for_files "$files_file" "$pages_file"
)

required_gates_for_candidate() (
  local candidate="$1" base remote_main files_file name_status
  base="$(git rev-parse --verify refs/remotes/origin/main)" || return 1
  remote_main="$(git ls-remote --exit-code https://github.com/0Bu/tesla-key-esp32.git refs/heads/main)" || return 1
  [ "$remote_main" = "$base"$'\t'refs/heads/main ] || return 1
  git_is_ancestor "$base" "$candidate" || return 1
  files_file="$(mktemp)" || return 1
  trap 'rm -f -- "$files_file"' EXIT
  git -c core.fsmonitor=false -c core.quotePath=false diff --no-renames --name-only "$base" "$candidate" > "$files_file" || return 1
  # Git quotes paths containing literal tabs, newlines, quotes and backslashes.
  # Refuse those paths so quoting cannot hide an anchored review classifier.
  if grep -q '^"' "$files_file"; then return 1; fi
  if [ "$(wc -l < "$files_file" | tr -d ' ')" -eq 1 ] && [ "$(cat "$files_file")" = "tools/browser/Dockerfile" ]; then
    name_status="$(git -c core.fsmonitor=false -c core.quotePath=false diff --no-renames --name-status "$base" "$candidate")" || return 1
    if [ "$name_status" = $'M\ttools/browser/Dockerfile' ] && \
       git -c core.fsmonitor=false -c core.quotePath=false diff --no-renames --no-ext-diff --no-textconv --src-prefix=a/ --dst-prefix=b/ -U0 "$base" "$candidate" -- tools/browser/Dockerfile | gate_is_browser_dockerfile_git_diff; then
      return 0
    fi
  fi
  required_gates_for_files "$files_file"
)

# Fails (exit 3) unless every listed gate has an attestation. Prints what is missing.
require_attestations() {
  local purpose="$1" head_sha="$2"
  shift 2
  local missing=() g
  for g in "$@"; do
    attestation_for "$g" >/dev/null || missing+=("$g")
  done
  if [ "${#missing[@]}" -gt 0 ]; then
    echo "ci-heal: $purpose withheld — no attestation for: ${missing[*]}" >&2
    echo "ci-heal: complete the local checks and reviews for exactly $head_sha, then re-run with" >&2
    for g in "${missing[@]}"; do
      echo "ci-heal:   --attest $g=<evidence>" >&2
    done
    return 3
  fi
  return 0
}

# Stamps the given gates for $head_sha on the PR from their attestations.
stamp_attested_gates() {
  local pr="$1" head_sha="$2"
  shift 2
  local args=() g ev
  for g in "$@"; do
    ev="$(attestation_for "$g")"
    args+=(--gate "$g=$ev")
  done
  stamp_gates --update-pr "$pr" --head "$head_sha" "${args[@]}"
}

check_pr_mergeability() {
  local pr="$1" mergeable_status attempt
  for attempt in 1 2 3; do
    mergeable_status="$(gh pr view --repo "$REPO_TARGET" "$pr" --json mergeable -q .mergeable 2>/dev/null || true)"
    [ "$mergeable_status" = "MERGEABLE" ] && return 0
    [ "$mergeable_status" = "UNKNOWN" ] || [ -z "$mergeable_status" ] || break
    sleep_seconds 5
  done
  echo "ci-heal: PR #$pr mergeable status is '${mergeable_status:-unreadable}' (not MERGEABLE)." >&2
  return 1
}

# Waits until GitHub reports the just-pushed commit as the PR head.
wait_for_remote_head() {
  local pr="$1" want="$2" tries=0 got
  while [ "$tries" -lt 12 ]; do
    got="$(get_pr_head_sha "$pr" 2>/dev/null || true)"
    [ "$got" = "$want" ] && return 0
    sleep_seconds 5
    tries=$((tries + 1))
  done
  return 1
}

is_sha() { [[ "$1" =~ ^[0-9a-f]{40}$ ]]; }

# Succeeds only when at least one check failed and every failed check is the records check.
only_records_check_failing() {
  local line seen=0
  while IFS= read -r line; do
    [ -n "$line" ] || continue
    [ "${line%% | *}" = "$RECORDS_CHECK" ] || return 1
    seen=1
  done <<< "$1"
  [ "$seen" -eq 1 ]
}

# Succeeds only when the required checks are readable and the `build` check completed or
# skipped. Optional CodeQL and post-merge cleanup checks are outside this merge decision.
# Mode `records` allows the records check alone to be not green;
# mode `all` requires the records check to have succeeded. A missing `build` remains pending.
ci_green_except_records() {
  local mode="$2" rows name status conclusion nongreen=""
  rows="$(check_rollup "$1")" || return 1
  printf '%s\n' "$rows" | grep -Eq '^build\|COMPLETED\|(SUCCESS|SKIPPED)$' || return 1
  while IFS='|' read -r name status conclusion; do
    case "$name" in
      ""|CodeQL|Analyze\ \(*|cleanup-event|discover-stale|reconcile-stale) continue ;;
    esac
    case "$conclusion" in SUCCESS|NEUTRAL|SKIPPED) continue ;; esac
    nongreen+="$name | $status | $conclusion"$'\n'
  done <<< "$rows"
  if [ "$mode" = all ]; then
    [ -z "$nongreen" ] && printf '%s\n' "$rows" | grep -Fxq "$RECORDS_CHECK|COMPLETED|SUCCESS"
    return
  fi
  only_records_check_failing "$nongreen"
}

# Waits for a run of the records check that did not exist before stamping (its URL is not in $2)
# and returns 0 only when that run succeeded. Stamping edits the PR body, which re-runs pr-policy.
wait_for_records_check() {
  local pr="$1" before="$2" tries=0 rows url status conclusion
  while [ "$tries" -lt 36 ]; do
    rows="$(records_check_runs "$pr" 2>/dev/null || true)"
    while IFS='|' read -r url status conclusion; do
      [ -n "$url" ] || continue
      if [ -n "$before" ] && printf '%s\n' "$before" | grep -Fxq -- "$url"; then
        continue
      fi
      case "$conclusion" in
        SUCCESS) return 0 ;;
        "") ;;
        *) return 1 ;;
      esac
    done <<< "$rows"
    sleep_seconds 10
    tries=$((tries + 1))
  done
  return 2
}

# A stamp that leaves the PR body unchanged fires no `edited` event, so no new records-check run
# starts. The latest run (an unfinished one first, as check_rollup picks it) belongs to the last
# body edit, which already held these records; it must have passed. Polls while it has not
# completed and fails closed when no run appears. A third-party edit whose run is not listed yet
# can slip past this local view; the required server-side check still validates the final body.
wait_for_latest_records_check() {
  local pr="$1" tries=0 rows name status conclusion
  while [ "$tries" -lt 36 ]; do
    rows="$(check_rollup "$pr" 2>/dev/null || true)"
    while IFS='|' read -r name status conclusion; do
      [ "$name" = "$RECORDS_CHECK" ] || continue
      [ "$status" = COMPLETED ] || break
      [ "$conclusion" = SUCCESS ]
      return
    done <<< "$rows"
    sleep_seconds 10
    tries=$((tries + 1))
  done
  return 2
}

# ─── main flow ────────────────────────────────────────────────────────────────────────────────
run_heal() {
  local iteration=1 head_sha local_sha branch pr_ref failed_info duration start_time
  local green=0 records_pending=0 review_fix gates rc g
  start_time="$(date +%s)"
  root_cause_detected="None"
  files_changed_count=0
  lines_changed_count=0

  branch="$(git_current_branch)"
  echo "================================================================================"
  echo "ci-heal: starting CI monitoring for PR #$target_pr on branch '$branch'"
  echo "================================================================================"

  pr_ref="$(get_pr_head_ref "$target_pr")"
  if [ "$branch" = "HEAD" ] || [ "$branch" != "$pr_ref" ]; then
    echo "ci-heal: error: current branch '$branch' is not the head branch '$pr_ref' of PR #$target_pr." >&2
    return 1
  fi

  while (( iteration <= max_retries )); do
    echo "ci-heal: [Iteration $iteration/$max_retries] Checking CI status..."

    head_sha="$(get_pr_head_sha "$target_pr")"
    is_sha "$head_sha" || { echo "ci-heal: error: unreadable PR head SHA '$head_sha'" >&2; return 1; }
    local_sha="$(git_local_head)"

    # A green watch also needs the complete rollup, including the current records check.
    if watch_pr_checks "$target_pr" && ci_green_except_records "$target_pr" all; then
      echo "ci-heal: required checks on PR #$target_pr are GREEN for $head_sha."
      green=1
      break
    fi

    # The records check validates the gate records this run stamps, so it stays red until they
    # exist. Alone it is "records pending", not a CI failure; it is re-checked after stamping.
    # The records check is not a fixable CI failure; without other failed checks this run cannot
    # identify one (pending, cancelled or API error) and stops below.
    failed_info="$(fetch_failed_runs "$target_pr" | grep -v "^$RECORDS_CHECK | " || true)"
    review_fix=0
    if ci_green_except_records "$target_pr" records; then
      if [ "$local_sha" = "$head_sha" ]; then
        echo "ci-heal: every check except $RECORDS_CHECK is green for $head_sha; that check waits"
        echo "ci-heal: for the gate records and must pass again after stamping."
        green=1
        records_pending=1
        break
      fi
      # A fix for a review finding (Phase 4 back to Phase 3) is committed on top of a head whose
      # only red check is the records check; it takes the same attested pre-push path below.
      echo "ci-heal: every check except $RECORDS_CHECK is green for $head_sha, and local HEAD"
      echo "ci-heal: $local_sha differs: treating it as a committed review fix to push."
      review_fix=1
    fi

    if [ "$review_fix" -eq 0 ]; then
      echo "ci-heal: CI checks FAILED or are not green on PR #$target_pr."
      print_failed_job_logs "$target_pr"

      if [ -z "$failed_info" ]; then
        echo "ci-heal: no failed check could be identified (pending, cancelled or API error)." >&2
        echo "ci-heal: not treating this as a fixable failure — inspect 'gh pr checks $target_pr'." >&2
        duration=$(( $(date +%s) - start_time ))
        evaluate_and_optimize "$target_pr" "FAILED" "$iteration" "$max_retries" "$duration" "unidentified" 0 0
        return 1
      fi
      root_cause_detected="$(classify_failure "$failed_info")"
    fi

    if [ "$dry_run" -eq 1 ]; then
      echo "ci-heal: [dry-run] Stop without reproducing or pushing."
      duration=$(( $(date +%s) - start_time ))
      evaluate_and_optimize "$target_pr" "FAILED" "$iteration" "$max_retries" "$duration" "$root_cause_detected" 0 0
      return 1
    fi

    echo "ci-heal: attempting targeted local verifications (prioritizing $root_cause_detected)..."
    if ! run_local_verifications "$root_cause_detected"; then
      echo "ci-heal: local reproduction failed. Agent / developer remediation needed."
      duration=$(( $(date +%s) - start_time ))
      evaluate_and_optimize "$target_pr" "FAILED" "$iteration" "$max_retries" "$duration" "$root_cause_detected" "$files_changed_count" "$lines_changed_count"
      return 1
    fi

    # ci-heal never authors commits: a fix must already be committed by the operator.
    if git_tree_dirty; then
      echo "ci-heal: the working tree has uncommitted changes. ci-heal does not stage or commit;" >&2
      echo "ci-heal: commit the fix yourself (English message, no private identifiers), then re-run." >&2
      duration=$(( $(date +%s) - start_time ))
      evaluate_and_optimize "$target_pr" "FAILED" "$iteration" "$max_retries" "$duration" "$root_cause_detected" 0 0
      return 1
    fi
    if [ "$local_sha" = "$head_sha" ]; then
      echo "ci-heal: nothing to push — local HEAD equals the failing PR head. Inspect the logs above," >&2
      echo "ci-heal: commit a fix, then re-run." >&2
      duration=$(( $(date +%s) - start_time ))
      evaluate_and_optimize "$target_pr" "FAILED" "$iteration" "$max_retries" "$duration" "$root_cause_detected" 0 0
      return 1
    fi
    if ! git_is_ancestor "$head_sha" "$local_sha"; then
      echo "ci-heal: local HEAD $local_sha does not descend from PR head $head_sha (diverged or behind)." >&2
      echo "ci-heal: fetch and reconcile manually; ci-heal never rewrites history." >&2
      return 1
    fi

    if ! gates="$(required_gates_for_candidate "$local_sha")"; then
      echo "ci-heal: cannot establish the local candidate diff against current main. Refresh origin/main." >&2
      return 1
    fi
    local prepush_gates=()
    while IFS= read -r g; do
      [ -n "$g" ] && prepush_gates+=("$g")
    done <<< "$gates"
    # The maintenance exception is merge/check-only. An operator-authored fix push still
    # needs the two publication records enforced by require-pr-gates.sh's push hook.
    if [ "${#prepush_gates[@]}" -eq 0 ]; then
      prepush_gates=(skill-audit pr-hygiene)
    fi
    rc=0
    require_attestations "pre-push gate records" "$local_sha" "${prepush_gates[@]}" || rc=$?
    if [ "$rc" -ne 0 ]; then
      duration=$(( $(date +%s) - start_time ))
      evaluate_and_optimize "$target_pr" "FAILED" "$iteration" "$max_retries" "$duration" "$root_cause_detected" 0 0
      return "$rc"
    fi

    # run_heal is called as `run_heal || rc=$?`, which disables errexit here: check every mutation.
    echo "ci-heal: stamping attested pre-push records for $local_sha and pushing '$branch'..."
    if [ "$(git_local_head)" != "$local_sha" ] || git_tree_dirty; then
      echo "ci-heal: the checked local candidate changed before push." >&2
      return 1
    fi
    if ! verify_candidate_receipt; then
      echo "ci-heal: candidate receipt missing or stale; PR records were not changed." >&2
      return 1
    fi
    if ! stamp_attested_gates "$target_pr" "$local_sha" "${prepush_gates[@]}"; then
      echo "ci-heal: stamping the pre-push records failed; nothing was pushed." >&2
      return 1
    fi
    if ! git_push_branch "$branch"; then
      echo "ci-heal: pushing '$branch' failed." >&2
      return 1
    fi
    if ! wait_for_remote_head "$target_pr" "$local_sha"; then
      echo "ci-heal: error: GitHub did not report $local_sha as the PR head after the push." >&2
      return 1
    fi
    # Reconfirm the PR metadata and attestations in a fresh readiness run after a review fix.
    if [ "$review_fix" -eq 1 ]; then
      echo "ci-heal: pushed review fix $local_sha. Re-run against the new remote head." >&2
      return 3
    fi
    iteration=$((iteration + 1))
  done

  if [ "$green" -ne 1 ]; then
    echo "ci-heal: error: reached maximum retry limit ($max_retries). Manual intervention required." >&2
    duration=$(( $(date +%s) - start_time ))
    evaluate_and_optimize "$target_pr" "FAILED" "$iteration" "$max_retries" "$duration" "$root_cause_detected" "$files_changed_count" "$lines_changed_count"
    return 1
  fi

  echo "================================================================================"
  echo "ci-heal: Merge-readiness check for PR #$target_pr"
  echo "================================================================================"

  # The CI result belongs to $head_sha. Every later statement must be about that same commit.
  local final_head
  final_head="$(get_pr_head_sha "$target_pr")"
  if [ "$final_head" != "$head_sha" ]; then
    echo "ci-heal: PR head moved from $head_sha to $final_head while CI was watched; re-run." >&2
    return 1
  fi
  local_sha="$(git_local_head)"
  if [ "$local_sha" != "$final_head" ]; then
    echo "ci-heal: local HEAD $local_sha differs from PR head $final_head; the reviewed bytes are" >&2
    echo "ci-heal: not the CI-verified bytes. Check out the PR head and re-run." >&2
    return 1
  fi
  if git_tree_dirty; then
    echo "ci-heal: the working tree has uncommitted changes; readiness applies to the pushed head only." >&2
    return 1
  fi
  check_pr_mergeability "$target_pr" || return 1
  if ! required_gates_for_candidate "$final_head" >/dev/null; then
    echo "ci-heal: the verified candidate must include current main before merge." >&2
    return 1
  fi

  if ! gates="$(required_gates_for_pr "$target_pr")"; then
    echo "ci-heal: could not establish which gates PR #$target_pr needs (changed-file list unreadable)." >&2
    return 1
  fi
  local gate_list=()
  while IFS= read -r g; do
    [ -n "$g" ] && gate_list+=("$g")
  done <<< "$gates"
  echo "ci-heal: gates required for $final_head: ${gate_list[*]:-none}"

  if [ "$dry_run" -eq 1 ]; then
    if [ "$records_pending" -eq 1 ]; then
      echo "ci-heal: [dry-run] CI is green except $RECORDS_CHECK (records pending) and the PR is mergeable."
    else
      echo "ci-heal: [dry-run] CI is green and the PR is mergeable."
    fi
    echo "ci-heal: [dry-run] No gate was stamped and nothing was merged."
    duration=$(( $(date +%s) - start_time ))
    evaluate_and_optimize "$target_pr" "SUCCESS" "$iteration" "$max_retries" "$duration" "$root_cause_detected" "$files_changed_count" "$lines_changed_count"
    return 0
  fi

  if [ "${#gate_list[@]}" -gt 0 ]; then
    rc=0
    require_attestations "merge gate records" "$final_head" "${gate_list[@]}" || rc=$?
    if [ "$rc" -ne 0 ]; then
      duration=$(( $(date +%s) - start_time ))
      evaluate_and_optimize "$target_pr" "FAILED" "$iteration" "$max_retries" "$duration" "$root_cause_detected" 0 0
      return "$rc"
    fi
    # Re-read the head immediately before the body edit so a stamp can never name a stale commit.
    if [ "$(get_pr_head_sha "$target_pr")" != "$final_head" ]; then
      echo "ci-heal: PR head moved before stamping; nothing was stamped. Re-run." >&2
      return 1
    fi
    local records_rows records_before body_before body_after
    if ! records_rows="$(records_check_runs "$target_pr")"; then
      echo "ci-heal: cannot read $RECORDS_CHECK runs before stamping; nothing was stamped." >&2
      return 1
    fi
    records_before="$(printf '%s\n' "$records_rows" | cut -d'|' -f1)"
    if ! body_before="$(get_pr_body "$target_pr")"; then
      echo "ci-heal: cannot read the PR body before stamping; nothing was stamped." >&2
      return 1
    fi
    if ! stamp_attested_gates "$target_pr" "$final_head" "${gate_list[@]}"; then
      echo "ci-heal: stamping the merge gate records failed; not ready." >&2
      return 1
    fi
    if ! body_after="$(get_pr_body "$target_pr")"; then
      echo "ci-heal: cannot read the PR body after stamping; not ready." >&2
      return 1
    fi
    # A changed body re-runs pr-policy, and readiness needs that new records-check run to pass. An
    # unchanged body (the records were already current) starts no run; its latest run must pass.
    rc=0
    if [ "$body_after" = "$body_before" ]; then
      echo "ci-heal: the records were already current; checking the latest $RECORDS_CHECK run."
      wait_for_latest_records_check "$target_pr" || rc=$?
    else
      wait_for_records_check "$target_pr" "$records_before" || rc=$?
    fi
    if [ "$rc" -ne 0 ]; then
      echo "ci-heal: $RECORDS_CHECK did not pass for $final_head after stamping; not ready." >&2
      echo "ci-heal: inspect 'gh pr checks $target_pr'." >&2
      return 1
    fi
    if [ "$(get_pr_head_sha "$target_pr")" != "$final_head" ]; then
      echo "ci-heal: PR head moved while $RECORDS_CHECK ran; not ready. Re-run." >&2
      return 1
    fi
  elif [ "$records_pending" -eq 1 ]; then
    echo "ci-heal: $RECORDS_CHECK failed although this PR needs no gate records; inspect it." >&2
    return 1
  fi

  # Record-free maintenance must not bypass exact-head readiness. Relevance discovery and
  # current-main checks can take time, even when no PR-body edit or check rerun is needed.
  if ! ci_green_except_records "$target_pr" all || ! required_checks_pass "$target_pr"; then
    echo "ci-heal: not every check is green for $final_head before readiness (build missing or not" >&2
    echo "ci-heal: successful, or a check pending, cancelled or failed); not ready." >&2
    return 1
  fi
  if [ "$(get_pr_head_sha "$target_pr")" != "$final_head" ] \
      || [ "$(git_local_head)" != "$final_head" ] || git_tree_dirty; then
    echo "ci-heal: PR head or local candidate changed before readiness; not ready. Re-run." >&2
    return 1
  fi
  check_pr_mergeability "$target_pr" || return 1
  if ! required_gates_for_candidate "$final_head" >/dev/null; then
    echo "ci-heal: the verified candidate must include current main before merge." >&2
    return 1
  fi

  local canonical_cmd
  canonical_cmd="$(format_canonical_merge_command "$target_pr" "$final_head")"

  echo "================================================================================"
  echo "ci-heal: PR #$target_pr is READY FOR MERGE (CI green, mergeable, applicable gate policy satisfied)."
  echo ""
  echo "Canonical squash merge command:"
  echo "  $canonical_cmd"
  echo "================================================================================"

  duration=$(( $(date +%s) - start_time ))
  evaluate_and_optimize "$target_pr" "SUCCESS" "$iteration" "$max_retries" "$duration" "$root_cause_detected" "$files_changed_count" "$lines_changed_count"

  if [ "$auto_merge" -eq 1 ]; then
    echo "ci-heal: --auto-merge enabled. Executing canonical squash merge..."
    if ! merge_pr "$target_pr" "$final_head"; then
      echo "ci-heal: the canonical squash merge of PR #$target_pr failed." >&2
      return 1
    fi
    echo "ci-heal: PR #$target_pr successfully merged!"
  fi
  return 0
}

# ─── offline self-test ────────────────────────────────────────────────────────────────────────
# Drives the REAL run_heal flow with stubbed git/gh wrappers, so the red-CI entry, the push path
# and every merge-readiness refusal are exercised — not just argument parsing.
SHA_A="0123456789abcdef0123456789abcdef01234567"
SHA_B="89abcdef0123456789abcdef0123456789abcdef"

self_test() {
  echo "ci-heal: running self-test..."
  local T
  T="$(mktemp -d 2>/dev/null || mktemp -d -t 'ci-heal-test')"
  clean_self_test() { rm -rf "$T"; }
  trap clean_self_test EXIT
  local fail=0

  # Test 1: canonical merge command generation
  local merge_cmd
  merge_cmd="$(format_canonical_merge_command 42 "$SHA_A")"
  [ "$merge_cmd" = "gh --repo github.com/0Bu/tesla-key-esp32 pr merge 42 --match-head-commit $SHA_A --squash" ] \
    || { echo "self-test: canonical merge format mismatch: $merge_cmd" >&2; exit 1; }

  # Test 2: SKILL file exists
  [ -f "$root/.agents/skills/ci-heal/SKILL.md" ] \
    || { echo "self-test: .agents/skills/ci-heal/SKILL.md is missing" >&2; exit 1; }

  # Test 3: scorecard and cache persistence
  local orig_cache="$CACHE_FILE"
  CACHE_FILE="$T/test-cache.json"
  evaluate_and_optimize 42 "SUCCESS" 1 3 10 "repo-lint" 2 15 >/dev/null
  [ -f "$CACHE_FILE" ] || { echo "self-test: cache file not written" >&2; exit 1; }
  python3 -c "import json; d=json.load(open('$CACHE_FILE')); assert d['total_runs']==1; assert d['success_runs']==1; assert d['failure_frequencies']['repo-lint']==1; assert d['recent_runs'][0]['score']==100" \
    || { echo "self-test: cache content invalid" >&2; exit 1; }
  CACHE_FILE="$orig_cache"

  # Test 4: attestation parsing rejects everything that is not <known gate>=<one-line evidence>
  local bad
  for bad in "project-review" "project-review=" "unknown-gate=x" "pr-hygiene=a-->b" $'pr-hygiene=a\nb'; do
    if ( parse_attest_arg "$bad" ) >/dev/null 2>&1; then
      echo "self-test: parse_attest_arg accepted invalid attestation: $bad" >&2
      exit 1
    fi
  done
  ( attest_names=(); attest_evidence=(); parse_attest_arg "pr-hygiene=report.md, 0 findings"
    [ "$(attestation_for pr-hygiene)" = "report.md, 0 findings" ] && ! attestation_for skill-audit >/dev/null ) \
    || { echo "self-test: attestation lookup failed" >&2; exit 1; }

  # Test 5: relevance predicates read STDIN (a file-name argument used to be silently ignored)
  local rel
  rel="$(printf 'main/foo.cpp\n' | gate_feature_docs_relevant && echo yes || echo no)"
  [ "$rel" = yes ] || { echo "self-test: feature-docs predicate did not match main/ from stdin" >&2; exit 1; }
  rel="$(printf 'docs/notes.md\n' | gate_feature_docs_relevant && echo yes || echo no)"
  [ "$rel" = no ] || { echo "self-test: feature-docs predicate matched a plain doc" >&2; exit 1; }

  # Test 6: a missing or incomplete shared library stops ci-heal before it does anything
  local lib_rc
  mkdir -p "$T/lib-root/scripts" "$T/lib-root/tools/agent-hooks"
  cp "$root/scripts/ci-heal.sh" "$T/lib-root/scripts/ci-heal.sh"
  lib_rc=0; bash "$T/lib-root/scripts/ci-heal.sh" --help >"$T/lib.out" 2>&1 || lib_rc=$?
  [ "$lib_rc" = 2 ] && grep -Fq "refusing to run without the shared PR-gate predicates" "$T/lib.out" \
    || { echo "self-test: a missing pr-gate-lib.sh did not stop ci-heal (exit $lib_rc)" >&2; exit 1; }
  sed 's/^gate_pr_changed_files() {/gate_pr_changed_files_removed() {/' "$lib" \
    >"$T/lib-root/tools/agent-hooks/pr-gate-lib.sh"
  lib_rc=0; bash "$T/lib-root/scripts/ci-heal.sh" --help >"$T/lib.out" 2>&1 || lib_rc=$?
  [ "$lib_rc" = 2 ] && grep -Fq "pr-gate-lib.sh lacks gate_pr_changed_files" "$T/lib.out" \
    || { echo "self-test: an incomplete pr-gate-lib.sh did not stop ci-heal (exit $lib_rc)" >&2; exit 1; }

  # Test 7: a non-numeric PR number is a usage error before any PR state is read
  lib_rc=0; ( gh() { echo "unexpected gh $*"; }; main --pr 42a ) >"$T/pr.out" 2>&1 || lib_rc=$?
  [ "$lib_rc" = 2 ] && grep -Fq "PR number must be numeric" "$T/pr.out" && ! grep -Fq "unexpected gh" "$T/pr.out" \
    || { echo "self-test: a non-numeric PR number was not refused (exit $lib_rc)" >&2; exit 1; }

  # Test 7b: foreign GH_HOST or GH_REPO is refused before any gh command runs
  local env_rc
  env_rc=0
  ( unset GH_REPO; export GH_HOST=ghe.invalid; gh() { echo "unexpected gh $*"; }; main --pr 42 ) >"$T/env.out" 2>&1 || env_rc=$?
  [ "$env_rc" = 2 ] && grep -Fq "foreign GitHub host" "$T/env.out" && ! grep -Fq "unexpected gh" "$T/env.out" \
    || { echo "self-test: foreign GH_HOST was not refused in main (exit $env_rc)" >&2; exit 1; }
  env_rc=0
  ( unset GH_HOST; export GH_REPO=owner/foreign; gh() { echo "unexpected gh $*"; }; main --pr 42 ) >"$T/env.out" 2>&1 || env_rc=$?
  [ "$env_rc" = 2 ] && grep -Fq "foreign repository" "$T/env.out" && ! grep -Fq "unexpected gh" "$T/env.out" \
    || { echo "self-test: foreign GH_REPO was not refused in main (exit $env_rc)" >&2; exit 1; }
  env_rc=0
  ( unset GH_REPO; export GH_HOST=ghe.invalid; gh() { :; }; check_gh_cli ) >"$T/env.out" 2>&1 || env_rc=$?
  [ "$env_rc" = 2 ] || { echo "self-test: foreign GH_HOST was not refused in check_gh_cli (exit $env_rc)" >&2; exit 1; }
  env_rc=0
  ( unset GH_HOST; export GH_REPO=owner/foreign; gh() { :; }; check_gh_cli ) >"$T/env.out" 2>&1 || env_rc=$?
  [ "$env_rc" = 2 ] || { echo "self-test: foreign GH_REPO was not refused in check_gh_cli (exit $env_rc)" >&2; exit 1; }
  ( export GH_HOST=github.com GH_REPO=0Bu/tesla-key-esp32; gh() { :; }; check_gh_cli ) \
    || { echo "self-test: canonical GH_HOST/GH_REPO rejected by check_gh_cli" >&2; exit 1; }
  ( export GH_HOST=github.com GH_REPO=github.com/0Bu/tesla-key-esp32; gh() { :; }; check_gh_cli ) \
    || { echo "self-test: canonical host-qualified GH_REPO rejected by check_gh_cli" >&2; exit 1; }

  # Test 8: the real check_rollup counts only the latest run per check; the rollup keeps old runs.
  # The fixture replays gh's -q filter with jq, which the PR-gate library already requires.
  command -v jq >/dev/null 2>&1 \
    || { echo "self-test: jq is required to replay the statusCheckRollup filter" >&2; exit 1; }
  rollup_fixture() {  # <records conclusion of the older run> <records conclusion of the newer run>
    printf '{"statusCheckRollup":[%s]}\n' \
      "{\"name\":\"$RECORDS_CHECK\",\"workflowName\":\"pr-policy\",\"status\":\"COMPLETED\",\"conclusion\":\"$1\",\"startedAt\":\"2026-10-22T10:00:00Z\"},
       {\"name\":\"$RECORDS_CHECK\",\"workflowName\":\"pr-policy\",\"status\":\"COMPLETED\",\"conclusion\":\"$2\",\"startedAt\":\"2026-10-22T11:00:00Z\"},
       {\"name\":\"build\",\"workflowName\":\"build\",\"status\":\"COMPLETED\",\"conclusion\":\"SUCCESS\",\"startedAt\":\"2026-10-22T10:05:00Z\"},
       {\"name\":\"independent-rebuild\",\"workflowName\":\"build\",\"status\":\"COMPLETED\",\"conclusion\":\"SKIPPED\",\"startedAt\":\"2026-10-22T10:06:00Z\"},
       {\"context\":\"ci/external\",\"state\":\"SUCCESS\",\"startedAt\":\"2026-10-22T10:02:00Z\"}" \
      > "$T/rollup.json"
  }
  rollup_gh() {
    local q=""
    while [ "$#" -gt 0 ]; do
      if [ "$1" = -q ]; then q="$2"; shift 2; else shift; fi
    done
    jq -r "$q" "$T/rollup.json"
  }
  rollup_fixture FAILURE SUCCESS
  ( gh() { rollup_gh "$@"; }; ci_green_except_records 42 all ) \
    || { echo "self-test: an older failed records run hid the newer passing one" >&2; exit 1; }
  rollup_fixture SUCCESS FAILURE
  if ( gh() { rollup_gh "$@"; }; ci_green_except_records 42 all ); then
    echo "self-test: an older passing records run hid the newer failing one" >&2; exit 1
  fi
  ( gh() { rollup_gh "$@"; }; ci_green_except_records 42 records ) \
    || { echo "self-test: a newest-failing records run was not treated as records pending" >&2; exit 1; }
  rollup_fixture FAILURE SUCCESS
  jq '.statusCheckRollup += [{"name":"CodeQL","workflowName":"CodeQL","status":"QUEUED"}]' \
    "$T/rollup.json" > "$T/optional-rollup.json"
  mv "$T/optional-rollup.json" "$T/rollup.json"
  ( gh() { rollup_gh "$@"; }; ci_green_except_records 42 all ) \
    || { echo "self-test: an optional queued check blocked a verified head" >&2; exit 1; }
  # A queued newer run (no start time yet) must not be hidden behind an older completed one
  printf '{"statusCheckRollup":[%s]}\n' \
    "{\"name\":\"build\",\"workflowName\":\"build\",\"status\":\"COMPLETED\",\"conclusion\":\"SUCCESS\",\"startedAt\":\"2026-10-22T10:05:00Z\"},
     {\"name\":\"CodeQL\",\"workflowName\":\"CodeQL\",\"status\":\"COMPLETED\",\"conclusion\":\"SUCCESS\",\"startedAt\":\"2026-10-22T10:00:00Z\"},
     {\"name\":\"CodeQL\",\"workflowName\":\"CodeQL\",\"status\":\"QUEUED\",\"conclusion\":\"\",\"startedAt\":\"0001-01-01T00:00:00Z\"}" \
    > "$T/rollup.json"
  if ( gh() { rollup_gh "$@"; }; ci_green_except_records 42 all ); then
    echo "self-test: a queued newer run was hidden behind an older completed one" >&2; exit 1
  fi

  # Test 8b: real gh wrapper functions pin --repo github.com/0Bu/tesla-key-esp32 and detect_pr passes current branch
  local gh_calls="$T/gh-calls.log" gh_missing="$T/gh-missing-repo.log" gh_call_count
  : > "$gh_calls"; : > "$gh_missing"
  (
    unset GH_HOST GH_REPO
    git_current_branch() { printf '%s' "${STUB_CUR_BRANCH-feature-xyz}"; }
    sleep_seconds() { :; }
    gh() {
      local cmd="${1:-} ${2:-}" all_args="$*" has_repo=0 prev="" arg q=""
      printf '%s\n' "${all_args//$'\n'/ }" >> "$gh_calls"
      for arg in "$@"; do
        if [ "$prev" = "--repo" ] && [ "$arg" = "github.com/0Bu/tesla-key-esp32" ]; then
          has_repo=1
        fi
        prev="$arg"
      done
      [ "$has_repo" -eq 1 ] || printf '%s\n' "${all_args//$'\n'/ }" >> "$gh_missing"
      case "$cmd" in
        "pr view")
          while [ "$#" -gt 0 ]; do
            if [ "$1" = -q ]; then q="$2"; shift 2; else shift; fi
          done
          case "$all_args" in
            *statusCheckRollup*) jq -r "$q" "$T/rollup.json" ;;
            *)
              case "$q" in
                .number) printf '42\n' ;;
                .headRefOid) printf '%s\n' "$SHA_A" ;;
                .headRefName) printf 'feature-xyz\n' ;;
                .body) printf 'pr-body\n' ;;
                .mergeable) printf 'MERGEABLE\n' ;;
                *) return 1 ;;
              esac
              ;;
          esac
          ;;
        "pr checks")
          printf 'checks output\n'
          ;;
        "run list")
          if [ "${STUB_EMPTY_RUN_LIST:-0}" -eq 1 ]; then
            return 0
          fi
          printf '901 lint-job\n'
          ;;
        "run view")
          printf 'job log line\n'
          ;;
        *) return 1 ;;
      esac
    }

    local out rc=0 det_out
    out="$(detect_pr "")"
    [ "$out" = "42" ] || { echo "self-test: detect_pr returned '$out' instead of 42" >&2; exit 1; }
    grep -Fxq "pr view --repo github.com/0Bu/tesla-key-esp32 feature-xyz --json number -q .number" "$gh_calls" \
      || { echo "self-test: detect_pr did not pass --repo and branch selector" >&2; exit 1; }

    det_out="$( ( STUB_CUR_BRANCH=HEAD; detect_pr "" ) 2>&1 )" || rc=$?
    [ "$rc" = 1 ] && printf '%s' "$det_out" | grep -Fq "Use --pr <number>" \
      || { echo "self-test: detect_pr accepted or misreported detached HEAD (rc=$rc)" >&2; exit 1; }
    rc=0
    det_out="$( ( STUB_CUR_BRANCH=""; detect_pr "" ) 2>&1 )" || rc=$?
    [ "$rc" = 1 ] && printf '%s' "$det_out" | grep -Fq "Use --pr <number>" \
      || { echo "self-test: detect_pr accepted or misreported empty branch (rc=$rc)" >&2; exit 1; }

    [ "$(get_pr_head_sha 42)" = "$SHA_A" ] || exit 1
    [ "$(get_pr_head_ref 42)" = "feature-xyz" ] || exit 1
    [ "$(get_pr_body 42)" = "pr-body" ] || exit 1
    watch_pr_checks 42 >/dev/null
    required_checks_pass 42
    fetch_failed_runs 42 >/dev/null
    check_rollup 42 >/dev/null
    records_check_runs 42 >/dev/null
    check_pr_mergeability 42
    print_failed_job_logs 42 >/dev/null
    STUB_EMPTY_RUN_LIST=1 print_failed_job_logs 42 >/dev/null
  ) || { echo "self-test: real gh wrapper verification failed" >&2; exit 1; }
  [ ! -s "$gh_missing" ] \
    || { echo "self-test: gh invoked without --repo github.com/0Bu/tesla-key-esp32: $(cat "$gh_missing")" >&2; exit 1; }
  gh_call_count="$(wc -l < "$gh_calls" | tr -d ' ')"
  [ "$gh_call_count" -eq 17 ] \
    || { echo "self-test: expected 17 gh wrapper calls, got $gh_call_count" >&2; exit 1; }
  grep -Fq "run list --repo github.com/0Bu/tesla-key-esp32 --commit" "$gh_calls" \
    && grep -Fq "run list --repo github.com/0Bu/tesla-key-esp32 --limit 5" "$gh_calls" \
    && grep -Fq "timed_out" "$gh_calls" \
    && grep -Fq "startup_failure" "$gh_calls" \
    && grep -Fq "run view --repo github.com/0Bu/tesla-key-esp32 901 --log-failed" "$gh_calls" \
    && grep -Fq "pr checks --repo github.com/0Bu/tesla-key-esp32 42" "$gh_calls" \
    || { echo "self-test: print_failed_job_logs did not pin --repo across all subcommands" >&2; exit 1; }

  # Exercise the real preflight function under its production conditional context. Each stub
  # appends its name (and verifies --require-all on run-mock-tests.sh); a failure must stop
  # immediately, and no gate may execute twice in one run.
  local preflight_root="$T/preflights" preflight_name priority fail_name
  local -a preflights=(scripts/repo-lint.sh tools/agent-config/selftest.sh scripts/run-mock-tests.sh scripts/test-build-contracts.sh scripts/test-pr-gates.sh)
  local -a priorities=("" repo-lint agent-config mock-tests build-contracts pr-gates)
  for preflight_name in "${preflights[@]}"; do
    mkdir -p "$preflight_root/$(dirname "$preflight_name")"
    if [ "$preflight_name" = "scripts/run-mock-tests.sh" ]; then
      printf '#!/usr/bin/env bash\n[[ "$*" == *"--require-all"* ]] || { echo "missing --require-all" >&2; exit 42; }\nprintf "%%s\n" "%s" >> "$PREFLIGHT_LOG"\n[[ "${PREFLIGHT_FAIL:-}" != "%s" ]] || exit 41\n' "$preflight_name" "$preflight_name" > "$preflight_root/$preflight_name"
    else
      printf '#!/usr/bin/env bash\nprintf "%%s\n" "%s" >> "$PREFLIGHT_LOG"\n[[ "${PREFLIGHT_FAIL:-}" != "%s" ]] || exit 41\n' "$preflight_name" "$preflight_name" > "$preflight_root/$preflight_name"
    fi
    chmod +x "$preflight_root/$preflight_name"
  done
  for priority in "${priorities[@]}"; do
    for fail_name in "" "${preflights[@]}"; do
      if [ "$fail_name" = "scripts/test-build-contracts.sh" ] && [ "$priority" != "build-contracts" ]; then
        continue
      fi
      (
        root="$preflight_root"
        export PREFLIGHT_LOG="$T/preflight-log" PREFLIGHT_FAIL="$fail_name"
        : > "$PREFLIGHT_LOG"
        local rc=0
        if run_local_verifications "$priority" >/dev/null; then rc=0; else rc=$?; fi
        if [[ -z "$fail_name" ]]; then
          [[ "$rc" == 0 ]] || exit 1
          [[ "$(sort "$PREFLIGHT_LOG" | uniq -d)" == "" ]] || exit 1
        else
          [[ "$rc" == 41 ]] || exit 1
          [[ "$(tail -n1 "$PREFLIGHT_LOG")" == "$fail_name" ]] || exit 1
        fi
      ) || { echo "self-test: preflight propagation failed priority=$priority failure=$fail_name" >&2; exit 1; }
    done
  done

  # ── scenario harness ──
  local LOG_STAMPS="$T/stamps" LOG_PUSH="$T/pushes" LOG_MERGE="$T/merges" LOG_VERIFY="$T/verify"
  local last_out last_rc

  scenario_defaults() {
    [[ "${CACHE_FILE:-}" == "$T/"* ]] || CACHE_FILE="$T/cache.json"
    target_pr=42; max_retries=2; auto_merge=0; dry_run=0
    attest_names=(); attest_evidence=()
    STUB_HEAD="$SHA_A"; STUB_LOCAL="$SHA_A"; STUB_BRANCH=feature; STUB_REF=feature
    STUB_SEQ="green"; STUB_FAILED=""; STUB_REPRO=ok; STUB_DIRTY=0; STUB_ANCESTOR=0
    STUB_MERGEABLE=MERGEABLE; STUB_FILES="docs/notes.md"; STUB_FILES_PAGES=""; STUB_FILES_FAIL=0
    STUB_HEAD_MOVE_AFTER=0; STUB_HEAD_COUNTER="$T/head-counter"; echo 0 > "$STUB_HEAD_COUNTER"
    STUB_RECORDS_AFTER=SUCCESS; STUB_RECORDS_READ_FAIL=0
    STUB_BUILD=SUCCESS; STUB_ROLLUP_EXTRA=""; STUB_ROLLUP_AFTER_EXTRA=""; STUB_LAST_WATCH=""
    STUB_STAMP_FAIL=0; STUB_MERGE_FAIL=0; STUB_PUSH_FAIL=0
    STUB_BODY_UNCHANGED=0; STUB_BODY_READ_FAIL=0; STUB_BODY_READ_FAIL_AFTER=0
    STUB_RECORDS_ABSENT=0; STUB_RECORDS_PENDING_POLLS=0
    STUB_POLL_COUNTER="$T/poll-counter"; echo 0 > "$STUB_POLL_COUNTER"
    git_local_head()     { printf '%s' "$STUB_LOCAL"; }
    git_current_branch() { printf '%s' "$STUB_BRANCH"; }
    git_tree_dirty()     { [ "$STUB_DIRTY" = 1 ]; }
    git_is_ancestor()    { [ "$STUB_ANCESTOR" = 1 ]; }
    verify_candidate_receipt() { return 0; }
    required_checks_pass() { return 0; }
    git_push_branch()    {
      [ "$STUB_PUSH_FAIL" != 1 ] || return 1
      echo "push $1" >> "$LOG_PUSH"; STUB_HEAD="$STUB_LOCAL"
    }
    sleep_seconds()      { :; }
    stamp_gates()        { [ "$STUB_STAMP_FAIL" != 1 ] || return 1; echo "$*" >> "$LOG_STAMPS"; }
    merge_pr()           { [ "$STUB_MERGE_FAIL" != 1 ] || return 1; echo "$*" >> "$LOG_MERGE"; }
    get_pr_head_ref()    { printf '%s' "$STUB_REF"; }
    get_pr_head_sha() {
      local n; n="$(cat "$STUB_HEAD_COUNTER")"; echo $((n + 1)) > "$STUB_HEAD_COUNTER"
      if [ "$STUB_HEAD_MOVE_AFTER" -gt 0 ] && [ "$n" -ge "$STUB_HEAD_MOVE_AFTER" ]; then
        printf '%s' "$SHA_B"
      else
        printf '%s' "$STUB_HEAD"
      fi
    }
    watch_pr_checks() {
      local first="${STUB_SEQ%% *}"
      STUB_SEQ="${STUB_SEQ#"$first"}"; STUB_SEQ="${STUB_SEQ# }"
      STUB_LAST_WATCH="$first"
      [ "$first" = green ]
    }
    print_failed_job_logs()   { echo "(stub) failed logs"; }
    fetch_failed_runs()       { printf '%s' "$STUB_FAILED"; }
    run_local_verifications() { echo "verify $1" >> "$LOG_VERIFY"; [ "$STUB_REPRO" != fail ]; }
    gate_pr_changed_files()   {
      [ "$STUB_FILES_FAIL" != 1 ] || return 1
      if [ -n "${2:-}" ] && [ -n "$STUB_FILES_PAGES" ]; then
        printf '%s' "$STUB_FILES_PAGES" > "$2"
      fi
      printf '%s' "$STUB_FILES"
    }
    required_gates_for_candidate() {
      printf '%s' "$STUB_FILES" > "$T/candidate-files"
      if [ -n "$STUB_FILES_PAGES" ]; then
        printf '%s' "$STUB_FILES_PAGES" > "$T/candidate-pages"
        required_gates_for_files "$T/candidate-files" "$T/candidate-pages"
      else
        required_gates_for_files "$T/candidate-files"
      fi
    }
    # Every stamp changes the PR body unless STUB_BODY_UNCHANGED is set (the records were already
    # current); only a changed body fires `edited`.
    get_pr_body() {
      [ "$STUB_BODY_READ_FAIL" != 1 ] || return 1
      if [ "$STUB_BODY_READ_FAIL_AFTER" = 1 ] && [ -s "$LOG_STAMPS" ]; then return 1; fi
      if [ "$STUB_BODY_UNCHANGED" = 1 ]; then printf 'body'; else printf 'body-%s' "$(grep -c . "$LOG_STAMPS" || true)"; fi
    }
    # The pre-existing records-check run failed; every body-changing stamp adds one new run.
    records_check_runs() {
      local n i=1
      if [ "$STUB_RECORDS_READ_FAIL" = 1 ]; then return 1; fi
      printf 'old|COMPLETED|FAILURE\n'
      n="$(grep -c . "$LOG_STAMPS" || true)"
      if [ "$STUB_BODY_UNCHANGED" = 1 ]; then n=0; fi
      while [ "$i" -le "${n:-0}" ]; do
        printf 'run-%s|COMPLETED|%s\n' "$i" "$STUB_RECORDS_AFTER"
        i=$((i + 1))
      done
    }
    # Latest-run-per-check view (the de-duplicated output of the real check_rollup), consistent
    # with the last watch: after a red watch it shows STUB_FAILED and a failing records check, after
    # a green one a passing records check; after a stamp the records check follows the new run.
    check_rollup() {
      local records=SUCCESS line name rest status conclusion
      if [ "$STUB_LAST_WATCH" != green ]; then records=FAILURE; fi
      if [ -s "$LOG_STAMPS" ]; then records="$STUB_RECORDS_AFTER"; fi
      if [ -n "$STUB_BUILD" ]; then printf 'build|COMPLETED|%s\n' "$STUB_BUILD"; fi
      printf 'logic-test|COMPLETED|SUCCESS\nindependent-rebuild|COMPLETED|SKIPPED\n'
      if [ "$STUB_LAST_WATCH" != green ]; then
        while IFS= read -r line; do
          [ -n "$line" ] || continue
          name="${line%% | *}"; rest="${line#* | }"; status="${rest%% | *}"; rest="${rest#* | }"
          conclusion="${rest%% | *}"
          [ "$name" = "$RECORDS_CHECK" ] || printf '%s|%s|%s\n' "$name" "$status" "$conclusion"
        done <<< "$STUB_FAILED"
      fi
      if [ -n "$STUB_ROLLUP_EXTRA" ]; then printf '%s\n' "$STUB_ROLLUP_EXTRA"; fi
      if [ -s "$LOG_STAMPS" ] && [ -n "$STUB_ROLLUP_AFTER_EXTRA" ]; then
        printf '%s\n' "$STUB_ROLLUP_AFTER_EXTRA"
      fi
      # After a stamp the records check can be missing, or still running for the first N reads
      if [ -s "$LOG_STAMPS" ] && [ "$STUB_RECORDS_ABSENT" = 1 ]; then return 0; fi
      if [ -s "$LOG_STAMPS" ] && [ "$STUB_RECORDS_PENDING_POLLS" -gt 0 ]; then
        local polls; polls="$(cat "$STUB_POLL_COUNTER")"; echo $((polls + 1)) > "$STUB_POLL_COUNTER"
        if [ "$polls" -lt "$STUB_RECORDS_PENDING_POLLS" ]; then
          printf '%s|IN_PROGRESS|\n' "$RECORDS_CHECK"; return 0
        fi
      fi
      printf '%s|COMPLETED|%s\n' "$RECORDS_CHECK" "$records"
    }
    gh() { case "$*" in *mergeable*) printf '%s\n' "$STUB_MERGEABLE" ;; *) return 1 ;; esac; }
  }

  # run_case <scenario-function> <expected-rc>
  run_case() {
    local fn="$1" want="$2"
    : > "$LOG_STAMPS"; : > "$LOG_PUSH"; : > "$LOG_MERGE"; : > "$LOG_VERIFY"
    last_rc=0
    last_out="$( ( scenario_defaults; "$fn"; run_heal ) 2>&1 )" || last_rc=$?
    if [ "$last_rc" -ne "$want" ]; then
      echo "self-test: $fn exited $last_rc, expected $want" >&2
      echo "$last_out" | sed 's/^/    | /' >&2
      fail=1
    fi
  }
  expect_out()    { printf '%s' "$last_out" | grep -Fq -- "$2" || { echo "self-test: $1: output lacks: $2" >&2; fail=1; }; }
  expect_no_out() { ! printf '%s' "$last_out" | grep -Fq -- "$2" || { echo "self-test: $1: output must not contain: $2" >&2; fail=1; }; }
  expect_lines()  { local n; n="$(grep -c . "$2" || true)"; [ "$n" = "$3" ] || { echo "self-test: $1: expected $3 line(s) in $(basename "$2"), got $n" >&2; fail=1; }; }
  base_attest() {
    attest_names=(local-checks skill-audit project-review pr-hygiene)
    attest_evidence=("check-a" "audit-a" "review-b" "hygiene-c")
  }

  # F03: the red-CI entry used to abort on a toplevel `local` before any diagnosis
  sc_red_clean() { STUB_SEQ="red"; STUB_FAILED="repo-lint | COMPLETED | FAILURE | u"; }
  run_case sc_red_clean 1
  expect_out red_clean "nothing to push"; expect_no_out red_clean "can only be used in a function"
  expect_lines red_clean "$LOG_VERIFY" 1; expect_lines red_clean "$LOG_STAMPS" 0; expect_lines red_clean "$LOG_PUSH" 0
  grep -Fq -- "verify repo-lint" "$LOG_VERIFY" || { echo "self-test: red_clean: repo-lint reproduction was not prioritized" >&2; fail=1; }

  sc_red_dirty() { STUB_SEQ="red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_DIRTY=1; }
  run_case sc_red_dirty 1
  expect_out red_dirty "does not stage or commit"; expect_lines red_dirty "$LOG_PUSH" 0; expect_lines red_dirty "$LOG_STAMPS" 0

  sc_red_unidentified() { STUB_SEQ="red"; STUB_FAILED=""; STUB_ROLLUP_EXTRA="logic-harness|IN_PROGRESS|"; }
  run_case sc_red_unidentified 1
  expect_out red_unidentified "no failed check could be identified"; expect_lines red_unidentified "$LOG_VERIFY" 0

  sc_red_repro_fails() { STUB_SEQ="red"; STUB_FAILED="logic-test | COMPLETED | FAILURE | u"; STUB_REPRO=fail; }
  run_case sc_red_repro_fails 1
  expect_out red_repro_fails "local reproduction failed"; expect_lines red_repro_fails "$LOG_PUSH" 0

  sc_red_diverged() { STUB_SEQ="red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=0; }
  run_case sc_red_diverged 1
  expect_out red_diverged "diverged or behind"; expect_lines red_diverged "$LOG_PUSH" 0

  CACHE_FILE="$T/dry-run-red-cache.json"
  sc_red_dry_run() { STUB_SEQ="red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; dry_run=1; root="$T/dry-run-red-root"; }
  run_case sc_red_dry_run 1
  expect_lines red_dry_run "$LOG_VERIFY" 0; expect_lines red_dry_run "$LOG_PUSH" 0
  expect_out red_dry_run "skipping cache update (.tmp/ci-heal-cache.json)"
  [ ! -e "$CACHE_FILE" ] && [ ! -e "$T/dry-run-red-root/.tmp" ] \
    || { echo "self-test: red_dry_run wrote cache or .tmp directory" >&2; fail=1; }
  CACHE_FILE="$orig_cache"

  sc_wrong_branch() { STUB_REF=other; }
  run_case sc_wrong_branch 1
  expect_out wrong_branch "is not the head branch"

  sc_bad_head() { STUB_HEAD="${SHA_A%?}"; }
  run_case sc_bad_head 1
  expect_out bad_head "unreadable PR head SHA"; expect_lines bad_head "$LOG_VERIFY" 0
  expect_lines bad_head "$LOG_STAMPS" 0; expect_lines bad_head "$LOG_PUSH" 0

  # A pushed fix without attested $skill-audit/$pr-hygiene must not be stamped or pushed
  sc_push_unattested() { STUB_SEQ="red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1; }
  run_case sc_push_unattested 3
  expect_out push_unattested "no attestation for: local-checks skill-audit project-review pr-hygiene"
  expect_lines push_unattested "$LOG_PUSH" 0; expect_lines push_unattested "$LOG_STAMPS" 0

  # Refuse a push until the local checks and every applicable review are attested.
  sc_push_attested() {
    STUB_SEQ="red green"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
    attest_names=(skill-audit pr-hygiene); attest_evidence=("audit-a" "hygiene-c")
  }
  run_case sc_push_attested 3
  expect_lines push_attested "$LOG_PUSH" 0; expect_lines push_attested "$LOG_STAMPS" 0
  expect_out push_attested "no attestation for: local-checks project-review"

  # GitHub never reports the pushed commit as the PR head: stop instead of monitoring a stale head.
  sc_push_head_not_reported() {
    STUB_SEQ="red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
    base_attest
    git_push_branch() { echo "push $1" >> "$LOG_PUSH"; }
  }
  run_case sc_push_head_not_reported 1
  expect_out push_head_not_reported "did not report $SHA_B as the PR head"
  expect_lines push_head_not_reported "$LOG_PUSH" 1; expect_lines push_head_not_reported "$LOG_MERGE" 0

  # The iteration guard ends a run whose pushed fix exhausted the limit without green CI.
  sc_retry_limit() {
    STUB_SEQ="red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
    base_attest; max_retries=1
  }
  run_case sc_retry_limit 1
  expect_out retry_limit "reached maximum retry limit (1)"; expect_lines retry_limit "$LOG_PUSH" 1

  # One push per run: after it the local HEAD is the PR head, so a red re-check has nothing to push.
  sc_red_after_push() {
    STUB_SEQ="red red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
    base_attest
  }
  run_case sc_red_after_push 1
  expect_out red_after_push "nothing to push"; expect_no_out red_after_push "maximum retry limit"
  expect_lines red_after_push "$LOG_PUSH" 1

  # F02: readiness needs green CI on the SAME head, local == PR head, MERGEABLE and attestations
  sc_green_unattested() { :; }
  run_case sc_green_unattested 3
  expect_out green_unattested "merge gate records withheld"; expect_no_out green_unattested "READY FOR MERGE"
  expect_lines green_unattested "$LOG_STAMPS" 0

  sc_green_unattested_automerge() { auto_merge=1; }
  run_case sc_green_unattested_automerge 3
  expect_lines green_unattested_automerge "$LOG_MERGE" 0

  sc_green_attested() { base_attest; }
  run_case sc_green_attested 0
  expect_out green_attested "READY FOR MERGE"; expect_lines green_attested "$LOG_STAMPS" 1; expect_lines green_attested "$LOG_MERGE" 0
  grep -Fq -- "--update-pr 42 --head $SHA_A" "$LOG_STAMPS" \
    && grep -Fq -- "--gate project-review=review-b" "$LOG_STAMPS" \
    || { echo "self-test: green_attested: stamp arguments incorrect" >&2; fail=1; }

  sc_green_automerge() { base_attest; auto_merge=1; }
  run_case sc_green_automerge 0
  expect_lines green_automerge "$LOG_MERGE" 1
  grep -Fq -- "42 $SHA_A" "$LOG_MERGE" || { echo "self-test: green_automerge: merge not bound to the exact head" >&2; fail=1; }

  sc_green_local_differs() { base_attest; STUB_LOCAL="$SHA_B"; }
  run_case sc_green_local_differs 1
  expect_out green_local_differs "differs from PR head"; expect_lines green_local_differs "$LOG_STAMPS" 0

  sc_green_not_mergeable() { base_attest; STUB_MERGEABLE=CONFLICTING; }
  run_case sc_green_not_mergeable 1
  expect_no_out green_not_mergeable "READY FOR MERGE"; expect_lines green_not_mergeable "$LOG_STAMPS" 0

  sc_green_dirty() { base_attest; STUB_DIRTY=1; }
  run_case sc_green_dirty 1
  expect_lines green_dirty "$LOG_STAMPS" 0

  sc_green_head_moved() { base_attest; STUB_HEAD_MOVE_AFTER=1; }
  run_case sc_green_head_moved 1
  expect_out green_head_moved "moved"; expect_lines green_head_moved "$LOG_STAMPS" 0

  # The head moves after the readiness checks but before the body edit (third head read).
  sc_green_head_moved_before_stamp() { base_attest; STUB_HEAD_MOVE_AFTER=2; }
  run_case sc_green_head_moved_before_stamp 1
  expect_out green_head_moved_before_stamp "moved before stamping"
  expect_lines green_head_moved_before_stamp "$LOG_STAMPS" 0

  # pr-policy's records check stays red until the records exist; alone it is "records pending"
  sc_records_only_red() {
    base_attest; auto_merge=1
    STUB_SEQ="red"; STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_only_red 0
  expect_out records_only_red "READY FOR MERGE"; expect_lines records_only_red "$LOG_VERIFY" 0
  expect_lines records_only_red "$LOG_STAMPS" 1; expect_lines records_only_red "$LOG_MERGE" 1

  # A committed review fix ahead of a records-pending head is pushed, then the run stops: the
  # merge attestations named the previous head and never certify the pushed one
  sc_records_review_fix() {
    base_attest; auto_merge=1; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
    STUB_SEQ="red green"; STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_review_fix 3
  expect_out records_review_fix "committed review fix"; expect_out records_review_fix "Re-run against the new remote head"
  expect_no_out records_review_fix "READY FOR MERGE"
  expect_lines records_review_fix "$LOG_VERIFY" 1; expect_lines records_review_fix "$LOG_PUSH" 1
  expect_lines records_review_fix "$LOG_STAMPS" 1; expect_lines records_review_fix "$LOG_MERGE" 0
  grep -Fq -- "--head $SHA_B" "$LOG_STAMPS" || { echo "self-test: records_review_fix: pre-push stamp not bound to the pushed head" >&2; fail=1; }

  sc_records_review_fix_unattested() {
    STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
    STUB_SEQ="red"; STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_review_fix_unattested 3
  expect_out records_review_fix_unattested "no attestation for: local-checks skill-audit project-review pr-hygiene"
  expect_lines records_review_fix_unattested "$LOG_PUSH" 0; expect_lines records_review_fix_unattested "$LOG_STAMPS" 0

  sc_records_review_fix_diverged() {
    base_attest; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=0
    STUB_SEQ="red"; STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_review_fix_diverged 1
  expect_out records_review_fix_diverged "diverged or behind"
  expect_lines records_review_fix_diverged "$LOG_PUSH" 0; expect_lines records_review_fix_diverged "$LOG_STAMPS" 0

  sc_records_still_red() {
    base_attest; auto_merge=1; STUB_RECORDS_AFTER=FAILURE
    STUB_SEQ="red"; STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_still_red 1
  expect_out records_still_red "did not pass"; expect_no_out records_still_red "READY FOR MERGE"
  expect_lines records_still_red "$LOG_MERGE" 0

  sc_records_never_rerun() { base_attest; auto_merge=1; STUB_RECORDS_AFTER=""; }
  run_case sc_records_never_rerun 1
  expect_no_out records_never_rerun "READY FOR MERGE"; expect_lines records_never_rerun "$LOG_MERGE" 0

  sc_records_with_other_failure() {
    base_attest; STUB_SEQ="red"; STUB_ROLLUP_EXTRA="logic-harness|COMPLETED|FAILURE"
    STUB_FAILED=$'logic-harness | COMPLETED | FAILURE | u\n'"$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_with_other_failure 1
  expect_out records_with_other_failure "nothing to push"; expect_lines records_with_other_failure "$LOG_VERIFY" 1
  expect_lines records_with_other_failure "$LOG_STAMPS" 0

  # A cancelled check is not a FAILURE conclusion, yet it is not green either
  sc_records_with_cancelled() {
    base_attest; auto_merge=1; STUB_SEQ="red"; STUB_ROLLUP_EXTRA="logic-harness|COMPLETED|CANCELLED"
    STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_with_cancelled 1
  expect_out records_with_cancelled "no failed check could be identified"
  expect_lines records_with_cancelled "$LOG_VERIFY" 0
  expect_no_out records_with_cancelled "READY FOR MERGE"
  expect_lines records_with_cancelled "$LOG_STAMPS" 0; expect_lines records_with_cancelled "$LOG_MERGE" 0

  # Ordinary PRs intentionally skip the firmware build. Records remain required.
  sc_records_build_skipped() {
    base_attest; STUB_SEQ="red"; STUB_BUILD=SKIPPED; STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_build_skipped 0
  expect_lines records_build_skipped "$LOG_STAMPS" 1; expect_out records_build_skipped "READY FOR MERGE"

  sc_records_build_missing() {
    base_attest; STUB_SEQ="red"; STUB_BUILD=""; STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"
  }
  run_case sc_records_build_missing 1
  expect_lines records_build_missing "$LOG_STAMPS" 0; expect_no_out records_build_missing "READY FOR MERGE"

  sc_check_regressed_after_stamp() {
    base_attest; auto_merge=1; STUB_ROLLUP_AFTER_EXTRA="logic-test|COMPLETED|CANCELLED"
  }
  run_case sc_check_regressed_after_stamp 1
  expect_out check_regressed_after_stamp "not every check is green"
  expect_no_out check_regressed_after_stamp "READY FOR MERGE"; expect_lines check_regressed_after_stamp "$LOG_MERGE" 0

  sc_records_snapshot_unreadable() { base_attest; STUB_RECORDS_READ_FAIL=1; }
  run_case sc_records_snapshot_unreadable 1
  expect_out records_snapshot_unreadable "nothing was stamped"
  expect_lines records_snapshot_unreadable "$LOG_STAMPS" 0

  # Re-stamping records that are already current leaves the body unchanged and starts no new
  # records run; the latest run decides instead of a wait for a run that never comes
  sc_records_already_current() { base_attest; auto_merge=1; STUB_BODY_UNCHANGED=1; }
  run_case sc_records_already_current 0
  expect_out records_already_current "already current"; expect_out records_already_current "READY FOR MERGE"
  expect_lines records_already_current "$LOG_MERGE" 1

  sc_records_already_current_red() {
    base_attest; auto_merge=1; STUB_BODY_UNCHANGED=1; STUB_RECORDS_AFTER=FAILURE
  }
  run_case sc_records_already_current_red 1
  expect_out records_already_current_red "did not pass"; expect_no_out records_already_current_red "READY FOR MERGE"
  expect_lines records_already_current_red "$LOG_MERGE" 0

  sc_body_unreadable() { base_attest; STUB_BODY_READ_FAIL=1; }
  run_case sc_body_unreadable 1
  expect_out body_unreadable "cannot read the PR body before stamping"
  expect_lines body_unreadable "$LOG_STAMPS" 0

  sc_body_unreadable_after_stamp() { base_attest; auto_merge=1; STUB_BODY_READ_FAIL_AFTER=1; }
  run_case sc_body_unreadable_after_stamp 1
  expect_out body_unreadable_after_stamp "cannot read the PR body after stamping"
  expect_no_out body_unreadable_after_stamp "READY FOR MERGE"; expect_lines body_unreadable_after_stamp "$LOG_MERGE" 0

  # The latest records run may still be running: poll until it completes, then decide
  sc_records_already_current_pending() {
    base_attest; STUB_BODY_UNCHANGED=1; STUB_RECORDS_PENDING_POLLS=2
  }
  run_case sc_records_already_current_pending 0
  expect_out records_already_current_pending "READY FOR MERGE"

  # No records run at all on an unchanged body fails closed instead of counting as passed
  sc_records_already_current_absent() {
    base_attest; auto_merge=1; STUB_BODY_UNCHANGED=1; STUB_RECORDS_ABSENT=1
  }
  run_case sc_records_already_current_absent 1
  expect_out records_already_current_absent "did not pass"
  expect_no_out records_already_current_absent "READY FOR MERGE"; expect_lines records_already_current_absent "$LOG_MERGE" 0

  # A green watch passes skipped checks and may end before `build` exists: still no stamping
  sc_green_build_missing() { base_attest; STUB_BUILD=""; }
  run_case sc_green_build_missing 1
  expect_lines green_build_missing "$LOG_STAMPS" 0; expect_no_out green_build_missing "READY FOR MERGE"

  # run_heal runs without errexit, so every failed mutation must stop the run explicitly
  sc_prepush_stamp_fails() {
    STUB_SEQ="red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
    base_attest; STUB_STAMP_FAIL=1
  }
  run_case sc_prepush_stamp_fails 1
  expect_out prepush_stamp_fails "nothing was pushed"; expect_lines prepush_stamp_fails "$LOG_PUSH" 0

  sc_merge_stamp_fails() { base_attest; auto_merge=1; STUB_STAMP_FAIL=1; }
  run_case sc_merge_stamp_fails 1
  expect_out merge_stamp_fails "stamping the merge gate records failed"
  expect_no_out merge_stamp_fails "READY FOR MERGE"; expect_lines merge_stamp_fails "$LOG_MERGE" 0

  sc_merge_fails() { base_attest; auto_merge=1; STUB_MERGE_FAIL=1; }
  run_case sc_merge_fails 1
  expect_out merge_fails "squash merge of PR #42 failed"; expect_no_out merge_fails "successfully merged"

  sc_push_fails() {
    STUB_SEQ="red"; STUB_FAILED="build | COMPLETED | FAILURE | u"; STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
    base_attest; STUB_PUSH_FAIL=1
  }
  run_case sc_push_fails 1
  expect_out push_fails "pushing 'feature' failed"

  # The head is re-read after the new records-check run passed (the fourth head lookup)
  sc_head_moved_after_records() { base_attest; auto_merge=1; STUB_HEAD_MOVE_AFTER=3; }
  run_case sc_head_moved_after_records 1
  expect_out head_moved_after_records "moved while $RECORDS_CHECK ran"
  expect_no_out head_moved_after_records "READY FOR MERGE"; expect_lines head_moved_after_records "$LOG_MERGE" 0

  sc_bad_head_sha() { base_attest; STUB_HEAD="not-a-sha"; STUB_LOCAL="not-a-sha"; }
  run_case sc_bad_head_sha 1
  expect_out bad_head_sha "unreadable PR head SHA"; expect_lines bad_head_sha "$LOG_STAMPS" 0

  sc_green_files_unreadable() { base_attest; STUB_FILES_FAIL=1; }
  run_case sc_green_files_unreadable 1
  expect_out green_files_unreadable "could not establish which gates"; expect_lines green_files_unreadable "$LOG_STAMPS" 0

  CACHE_FILE="$T/dry-run-cache.json"
  sc_green_dry_run() { dry_run=1; root="$T/dry-run-root"; }
  run_case sc_green_dry_run 0
  expect_no_out green_dry_run "READY FOR MERGE"; expect_lines green_dry_run "$LOG_STAMPS" 0
  expect_out green_dry_run "skipping cache update (.tmp/ci-heal-cache.json)"
  [ ! -e "$CACHE_FILE" ] && [ ! -e "$T/dry-run-root/.tmp" ] \
    || { echo "self-test: green_dry_run wrote cache or .tmp directory" >&2; fail=1; }
  sc_unidentified_dry_run() { STUB_SEQ="red"; STUB_FAILED=""; STUB_ROLLUP_EXTRA="logic-harness|IN_PROGRESS|"; dry_run=1; root="$T/dry-run-root"; }
  run_case sc_unidentified_dry_run 1
  expect_out unidentified_dry_run "skipping cache update (.tmp/ci-heal-cache.json)"
  [ ! -e "$CACHE_FILE" ] && [ ! -e "$T/dry-run-root/.tmp" ] \
    || { echo "self-test: unidentified_dry_run wrote cache or .tmp directory" >&2; fail=1; }
  CACHE_FILE="$orig_cache"

  # Conditional gates follow the same predicates as the merge hook (stdin, GitHub file list)
  sc_feature_relevant() { base_attest; STUB_FILES="main/foo.cpp"; }
  run_case sc_feature_relevant 3
  expect_out feature_relevant "feature-docs"; expect_no_out feature_relevant "vehicle-command-audit"

  sc_vehicle_relevant() { base_attest; STUB_FILES="main/vehicle_ctrl.cpp"; }
  run_case sc_vehicle_relevant 3
  expect_out vehicle_relevant "feature-docs"; expect_out vehicle_relevant "vehicle-command-audit"

  sc_all_five() {
    base_attest
    attest_names+=(feature-docs vehicle-command-audit); attest_evidence+=("docs-d" "vehicle-e")
    STUB_FILES=$'main/vehicle_ctrl.cpp\ndocs/FEATURES.md'
  }
  run_case sc_all_five 0
  expect_lines all_five "$LOG_STAMPS" 1
  grep -Fq -- "--gate vehicle-command-audit=vehicle-e" "$LOG_STAMPS" || { echo "self-test: all_five: vehicle gate not stamped" >&2; fail=1; }

  sc_renovate() { STUB_FILES=".github/renovate.json"; STUB_BUILD=SKIPPED; }
  run_case sc_renovate 0
  expect_lines renovate "$LOG_STAMPS" 0; expect_out renovate "READY FOR MERGE"
  expect_lines renovate "$LOG_PUSH" 0; expect_lines renovate "$LOG_MERGE" 0

  sc_renovate_action() { STUB_FILES=".github/workflows/renovate.yaml"; }
  run_case sc_renovate_action 0
  expect_lines renovate_action "$LOG_STAMPS" 0; expect_out renovate_action "READY FOR MERGE"

  sc_renovate_mixed() { STUB_FILES=$'.github/workflows/renovate.yaml\nesp-idf-toolchain.txt'; }
  run_case sc_renovate_mixed 3
  expect_out renovate_mixed "no attestation for: local-checks skill-audit project-review pr-hygiene"
  expect_lines renovate_mixed "$LOG_STAMPS" 0

  sc_renovate_head_moved() { sc_renovate; auto_merge=1; STUB_HEAD_MOVE_AFTER=2; }
  run_case sc_renovate_head_moved 1
  expect_out renovate_head_moved "changed before readiness"
  expect_no_out renovate_head_moved "READY FOR MERGE"; expect_lines renovate_head_moved "$LOG_MERGE" 0

  sc_renovate_local_moved() {
    sc_renovate
    required_gates_for_candidate() { STUB_LOCAL="$SHA_B"; }
  }
  run_case sc_renovate_local_moved 1
  expect_out renovate_local_moved "changed before readiness"; expect_no_out renovate_local_moved "READY FOR MERGE"

  sc_renovate_local_dirtied() {
    sc_renovate
    required_gates_for_candidate() { STUB_DIRTY=1; }
  }
  run_case sc_renovate_local_dirtied 1
  expect_out renovate_local_dirtied "changed before readiness"; expect_no_out renovate_local_dirtied "READY FOR MERGE"

  sc_renovate_checks_regressed() {
    sc_renovate; auto_merge=1
    required_checks_pass() { return 1; }
  }
  run_case sc_renovate_checks_regressed 1
  expect_out renovate_checks_regressed "not every check is green"
  expect_no_out renovate_checks_regressed "READY FOR MERGE"; expect_lines renovate_checks_regressed "$LOG_MERGE" 0

  sc_renovate_records_failed() { sc_renovate; STUB_SEQ=red; STUB_FAILED="$RECORDS_CHECK | COMPLETED | FAILURE | u"; }
  run_case sc_renovate_records_failed 1
  expect_out renovate_records_failed "needs no gate records"
  expect_no_out renovate_records_failed "READY FOR MERGE"; expect_lines renovate_records_failed "$LOG_STAMPS" 0

  sc_renovate_records_missing() {
    sc_renovate
    check_rollup() { printf 'build|COMPLETED|SKIPPED\n'; }
  }
  run_case sc_renovate_records_missing 1
  expect_no_out renovate_records_missing "READY FOR MERGE"; expect_lines renovate_records_missing "$LOG_STAMPS" 0

  sc_renovate_other_pending() { sc_renovate; STUB_ROLLUP_EXTRA="release-contract|IN_PROGRESS|"; }
  run_case sc_renovate_other_pending 1
  expect_no_out renovate_other_pending "READY FOR MERGE"; expect_lines renovate_other_pending "$LOG_STAMPS" 0

  sc_renovate_push_unattested() {
    sc_renovate_action; STUB_SEQ="red green"; STUB_FAILED="repo-lint | COMPLETED | FAILURE | u"
    STUB_LOCAL="$SHA_B"; STUB_ANCESTOR=1
  }
  run_case sc_renovate_push_unattested 3
  expect_out renovate_push_unattested "no attestation for: skill-audit pr-hygiene"
  expect_lines renovate_push_unattested "$LOG_STAMPS" 0; expect_lines renovate_push_unattested "$LOG_PUSH" 0

  sc_renovate_push_attested() {
    sc_renovate_push_unattested
    attest_names=(skill-audit pr-hygiene); attest_evidence=("audit-a" "hygiene-c")
  }
  run_case sc_renovate_push_attested 0
  expect_lines renovate_push_attested "$LOG_STAMPS" 1; expect_lines renovate_push_attested "$LOG_PUSH" 1
  expect_out renovate_push_attested "READY FOR MERGE"
  for record in skill-audit=audit-a pr-hygiene=hygiene-c; do
    grep -Fq -- "--gate $record" "$LOG_STAMPS" || { echo "self-test: Renovate push record missing: $record" >&2; fail=1; }
  done

  sc_browser_digest() {
    STUB_FILES="tools/browser/Dockerfile"
    STUB_FILES_PAGES='{"expected":1,"pages":[[{"filename":"tools/browser/Dockerfile","status":"modified","additions":1,"deletions":1,"changes":2,"patch":"@@ -1,4 +1,4 @@\n-FROM python:3.15-slim@sha256:65a65fc7b30b06cb6df4930fd4650697cb23f4c2698ab81fc87e4b031bc36928\n+FROM python:3.15-slim@sha256:63bb298d2b7b88f176f51b5189f54ce6535c997682ea70885d2132f5d473a8a5\n \n RUN apt-get update \\\n     && apt-get install --no-install-recommends -y chromium fonts-liberation \\"}]]}'
    STUB_BUILD=SKIPPED
  }
  run_case sc_browser_digest 0
  expect_lines browser_digest "$LOG_STAMPS" 0; expect_out browser_digest "READY FOR MERGE"

  sc_browser_without_proof() { STUB_FILES="tools/browser/Dockerfile"; STUB_FILES_PAGES=""; }
  run_case sc_browser_without_proof 3
  expect_out browser_without_proof "no attestation for: local-checks skill-audit project-review pr-hygiene"
  expect_lines browser_without_proof "$LOG_STAMPS" 0

  sc_browser_run_edit() {
    STUB_FILES="tools/browser/Dockerfile"
    STUB_FILES_PAGES='{"expected":1,"pages":[[{"filename":"tools/browser/Dockerfile","status":"modified","additions":1,"deletions":1,"changes":2,"patch":"@@ -3,3 +3,3 @@\n-RUN apt-get update \\\n+RUN apt-get update --fix-missing \\\n     && apt-get install --no-install-recommends -y chromium fonts-liberation \\"}]]}'
  }
  run_case sc_browser_run_edit 3
  expect_out browser_run_edit "no attestation for: local-checks skill-audit project-review pr-hygiene"
  expect_lines browser_run_edit "$LOG_STAMPS" 0

  # gate_vehicle_command_relevant error (rc=2) must fail closed in required_gates_for_files.
  local vcr_rc=0 vcr_file="$T/vcr_files"
  printf 'docs/notes.md\n' > "$vcr_file"
  (
    gate_vehicle_command_relevant() { return 2; }
    required_gates_for_files "$vcr_file" >/dev/null
  ) || vcr_rc=$?
  [ "$vcr_rc" -eq 1 ] || { echo "self-test: required_gates_for_files did not fail closed on gate_vehicle_command_relevant rc=2" >&2; fail=1; }

  # Post-stamp mergeability/ancestor regression must prevent READY FOR MERGE.
  sc_post_stamp_mergeability_lost() {
    base_attest
    echo 0 > "$T/mergeability-calls"
    check_pr_mergeability() {
      local n
      n="$(cat "$T/mergeability-calls")"; n=$((n + 1)); echo "$n" > "$T/mergeability-calls"
      [ "$n" -eq 1 ]
    }
  }
  run_case sc_post_stamp_mergeability_lost 1
  expect_lines post_stamp_mergeability_lost "$LOG_STAMPS" 1
  expect_no_out post_stamp_mergeability_lost "READY FOR MERGE"

  sc_post_stamp_main_moved() {
    base_attest
    echo 0 > "$T/req-cand-calls"
    required_gates_for_candidate() {
      local n
      n="$(cat "$T/req-cand-calls")"; n=$((n + 1)); echo "$n" > "$T/req-cand-calls"
      [ "$n" -eq 1 ]
    }
  }
  run_case sc_post_stamp_main_moved 1
  expect_lines post_stamp_main_moved "$LOG_STAMPS" 1
  expect_out post_stamp_main_moved "must include current main"
  expect_no_out post_stamp_main_moved "READY FOR MERGE"

  rm -rf "$T"
  trap - EXIT
  if [ "$fail" -ne 0 ]; then
    echo "ci-heal: self-test FAIL" >&2
    exit 1
  fi
  echo "ci-heal: self-test PASS"
}

main() {
  target_pr=""; max_retries=3; auto_merge=0; dry_run=0
  while [ "$#" -gt 0 ]; do
    case "$1" in
      --pr) [ "$#" -ge 2 ] || { echo "ci-heal: missing argument for --pr" >&2; exit 2; }; target_pr="$2"; shift 2 ;;
      --max-retries) [ "$#" -ge 2 ] || { echo "ci-heal: missing argument for --max-retries" >&2; exit 2; }; max_retries="$2"; shift 2 ;;
      --attest) [ "$#" -ge 2 ] || { echo "ci-heal: missing argument for --attest" >&2; exit 2; }; parse_attest_arg "$2"; shift 2 ;;
      --auto-merge) auto_merge=1; shift ;;
      --dry-run) dry_run=1; shift ;;
      --stats) show_stats; exit 0 ;;
      --self-test) self_test; exit 0 ;;
      -h|--help) usage; exit 0 ;;
      *) echo "ci-heal: unknown option: $1" >&2; usage; exit 2 ;;
    esac
  done

  [[ "$max_retries" =~ ^[0-9]+$ ]] && (( max_retries >= 1 && max_retries <= 5 )) || {
    echo "ci-heal: error: --max-retries must be between 1 and 5." >&2
    exit 2
  }
  if [ "$auto_merge" -eq 1 ] && [ "$dry_run" -eq 1 ]; then
    echo "ci-heal: error: --auto-merge cannot be combined with --dry-run." >&2
    exit 2
  fi

  check_gh_cli
  target_pr="$(detect_pr "$target_pr")"
  [[ "$target_pr" =~ ^[0-9]+$ ]] || { echo "ci-heal: error: PR number must be numeric." >&2; exit 2; }

  local rc=0
  run_heal || rc=$?
  exit "$rc"
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  main "$@"
fi
