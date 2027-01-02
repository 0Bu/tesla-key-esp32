#!/usr/bin/env bash
# Thin Bash shims over tools/agent-hooks/pr_gates.py (sourced by ci-heal.sh, stamp-pr-gates.sh, .githooks/pre-push).
GATE_PR_LIB_API=3

_GATE_LIB_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

agent_gate_run_bounded() {
  local seconds="$1"
  shift
  python3 "$_GATE_LIB_DIR/run_with_timeout.py" "$seconds" "$@"
}

agent_gate_workdir_matches() {
  local root="$1" requested="${2:-}"
  python3 -c 'import sys; sys.path.insert(0, sys.argv[1]); import pr_gates; raise SystemExit(0 if pr_gates.workdir_matches(sys.argv[2], sys.argv[3]) else 1)' \
    "$_GATE_LIB_DIR" "$root" "$requested"
}

gate_feature_docs_relevant() {
  grep -Eq '^(main/|test/|sdkconfig\.defaults($|\.)|partitions\.csv$|AGENTS\.md$|\.agents/|scripts/with-host-python\.sh$|\.github/PULL_REQUEST_TEMPLATE\.md$|tools/agent-hooks/|tools/agent-config/|docs/(index\.html|installer-bootstrap\.mjs|esp-serial-flasher\.mjs|improv-serial\.mjs|serial-port-release\.mjs|web-installer\.mjs|vendor/)|\.github/workflows/(build|signed-pr-preview|pr-preview-cleanup|pr-policy|bench-acceptance)\.yml$|scripts/release-relevance\.sh$)'
}

gate_vehicle_command_relevant() {
  grep -Eq '^(sdkconfig\.defaults($|\.)|main/(command_exec\.cpp|vehicle_commands\.cpp|vehicle_ctrl\.(cpp|hpp)|vehicle_ctrl_internal\.hpp|vehicle_telemetry\.cpp|vehicle_pairing\.cpp|ble_client\.(cpp|hpp)|crypto_warmup\.hpp|logic/(command_registry|command_runner|command_deadline|ble_dispatcher|ble_readiness|ble_phase|ble_row|rx_framing|session_state|session_availability|command_result|command_fault|vcsec_response|key_rotation|ble_chunk|ble_deferred_event|ble_deferred_queue|connect_outcome|charge_control|vehicle_data|link_state|auto_enrollment|wake_poll|active_window|telemetry_poll|nimble_start_gate|identity_recovery|vin_transition|status_completion|crypto_warmup)\.hpp|idf_component\.yml)|patches/tesla-ble/|\.agents/skills/vehicle-command-audit/|test/test_tesla_ble_harness\.cpp|scripts/test-tesla-ble-harness\.sh|scripts/(apply-tesla-ble-patches\.(sh|py)|tesla-ble-patch-state\.json|check-dependency-contract\.py)$|docs/adr/0005-tesla-ble-seam\.md)'
}

gate_is_renovate_maintenance() {
  local target="${1:-}" count=0 line
  if [ -n "$target" ]; then
    [ -f "$target" ] && [ -r "$target" ] && [ ! -L "$target" ] || return 1
    while IFS= read -r line || [ -n "$line" ]; do
      [ -n "$line" ] || continue
      case "$line" in
        .github/workflows/renovate.yaml|.github/renovate.json) count=$((count + 1)) ;;
        *) return 1 ;;
      esac
    done < "$target"
  else
    while IFS= read -r line || [ -n "$line" ]; do
      [ -n "$line" ] || continue
      case "$line" in
        .github/workflows/renovate.yaml|.github/renovate.json) count=$((count + 1)) ;;
        *) return 1 ;;
      esac
    done
  fi
  [ "$count" -gt 0 ]
}

gate_is_browser_dockerfile_digest_patch() {
  python3 "$_GATE_LIB_DIR/pr_gates.py" dockerfile-check patch
}

gate_is_browser_dockerfile_git_diff() {
  python3 "$_GATE_LIB_DIR/pr_gates.py" dockerfile-check git-diff
}

gate_is_browser_dockerfile_digest_pages() {
  local pages_file="${1:-}"
  [ -n "$pages_file" ] && [ -f "$pages_file" ] && [ -r "$pages_file" ] && [ ! -L "$pages_file" ] || return 1
  python3 "$_GATE_LIB_DIR/pr_gates.py" dockerfile-check pages "$pages_file"
}

gate_is_renovate_maintenance_pr() {
  local files_file="${1:-}" pages_file="${2:-}" count=0 line only_path=""
  [ -n "$files_file" ] && [ -f "$files_file" ] && [ -r "$files_file" ] && [ ! -L "$files_file" ] || return 1
  if gate_is_renovate_maintenance "$files_file"; then
    return 0
  fi
  [ -n "$pages_file" ] || return 1
  while IFS= read -r line || [ -n "$line" ]; do
    [ -n "$line" ] || continue
    count=$((count + 1))
    only_path="$line"
    [ "$count" -eq 1 ] || return 1
  done < "$files_file"
  [ "$count" -eq 1 ] && [ "$only_path" = "tools/browser/Dockerfile" ] || return 1
  gate_is_browser_dockerfile_digest_pages "$pages_file"
}

gate_checkbox_status() {
  printf '%s' "$1" | python3 "$_GATE_LIB_DIR/pr_gates.py" checkbox-status "$2"
}

gate_sha_matches() {
  printf '%s' "$1" | grep -Eq '^[0-9a-f]{40}$' || return 1
  printf '%s' "$2" | grep -Eq '^[0-9a-f]{40}$' || return 1
  [ "$1" = "$2" ]
}

gate_bash_actions() {
  printf '%s' "$1" | python3 "$_GATE_LIB_DIR/merge_payload.py" --bash-actions
}

gate_pr_create_body() {
  python3 "$_GATE_LIB_DIR/merge_payload.py" --pr-create-body "$1" "${2:-${GATE_PROJ:-$PWD}}"
}

gate_full_head_sha() { git -C "${GATE_PROJ:-$PWD}" rev-parse --verify 'HEAD^{commit}' 2>/dev/null; }
gate_branch() { git -C "${GATE_PROJ:-$PWD}" rev-parse --abbrev-ref HEAD 2>/dev/null; }

gate_push_head_sha() {
  python3 "$_GATE_LIB_DIR/pr_gates.py" push-head-sha "$1" "${GATE_PROJ:-$PWD}"
}

gate_push_is_branch_delete() {
  python3 "$_GATE_LIB_DIR/pr_gates.py" push-is-branch-delete "$1" "${GATE_PROJ:-$PWD}"
}

gate_repo_slug() {
  local s count
  s="$(git -C "${GATE_PROJ:-$PWD}" remote get-url --all origin 2>/dev/null)" || return 2
  count="$(printf '%s\n' "$s" | awk 'NF{n++} END{print n+0}')"
  [ "$count" -eq 1 ] || return 2
  s="$(printf '%s' "$s" | sed -E 's#\.git$##; s#.*[/:]([^/:]+/[^/:]+)$#\1#')"
  printf '%s' "$s" | grep -Eq '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$' || return 2
  printf '%s' "$s"
}

gate_origin_is_github() {
  local origin count
  origin="$(git -C "${GATE_PROJ:-$PWD}" remote get-url --all origin 2>/dev/null)" || return 2
  count="$(printf '%s\n' "$origin" | awk 'NF{n++} END{print n+0}')"
  [ "$count" -eq 1 ] || return 2
  printf '%s' "$origin" | grep -Eq '^(https://github\.com/|git@github\.com:|ssh://git@github\.com/)[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+(\.git)?$'
}

gate_fetch_pr() {
  python3 "$_GATE_LIB_DIR/pr_gates.py" fetch-pr "${GATE_PROJ:-$PWD}" "$1" "${2:-}"
}

gate_extract_changed_pages() {
  python3 "$_GATE_LIB_DIR/pr_gates.py" extract-changed-pages "$1"
}

gate_write_changed_pages_envelope() {
  python3 "$_GATE_LIB_DIR/pr_gates.py" write-changed-pages-envelope "$1" "$2"
}

gate_pr_changed_files() {
  python3 "$_GATE_LIB_DIR/pr_gates.py" pr-changed-files "${GATE_PROJ:-$PWD}" "$1" "${2:-}"
}
