#!/usr/bin/env bash
# Shared PR gate library for tesla-key-esp32 (sourced by require-pr-gates.sh, ci-heal.sh, stamp-pr-gates.sh, .githooks/pre-push).
GATE_PR_LIB_API=3

_GATE_LIB_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

agent_gate_run_bounded() {
  local seconds="$1"
  shift
  python3 "$_GATE_LIB_DIR/run_with_timeout.py" "$seconds" "$@"
}

agent_gate_workdir_matches() {
  local root="$1" requested="${2:-}" root_real requested_real root_git requested_git root_git_dir requested_git_dir
  [ -n "$requested" ] || return 1
  root_real="$(cd "$root" 2>/dev/null && pwd -P)" || return 1
  requested_real="$(cd "$requested" 2>/dev/null && pwd -P)" || return 1
  [ "$root_real" = "$requested_real" ] && return 0
  root_git="$(git -C "$root_real" rev-parse --show-toplevel 2>/dev/null)" || return 1
  requested_git="$(git -C "$requested_real" rev-parse --show-toplevel 2>/dev/null)" || return 1
  [ "$root_git" = "$requested_git" ] || return 1
  root_git_dir="$(git -C "$root_real" rev-parse --absolute-git-dir 2>/dev/null)" || return 1
  requested_git_dir="$(git -C "$requested_real" rev-parse --absolute-git-dir 2>/dev/null)" || return 1
  [ "$root_git_dir" = "$requested_git_dir" ]
}

gate_feature_docs_relevant() {
  grep -Eq '^(main/|test/|sdkconfig\.defaults($|\.)|partitions\.csv$|AGENTS\.md$|\.agents/|scripts/with-host-python\.sh$|\.github/PULL_REQUEST_TEMPLATE\.md$|tools/agent-hooks/|tools/agent-config/|docs/(index\.html|installer-bootstrap\.mjs|serial-port-release\.mjs|web-installer\.mjs|vendor/)|\.github/workflows/(build|signed-pr-preview|pr-preview-cleanup|pr-policy|bench-acceptance)\.yml$|scripts/release-relevance\.sh$)'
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

_gate_browser_dockerfile_check() {
  local mode="$1" target="${2:-}"
  python3 -c '
import json, os, re, stat, sys
mode, target = sys.argv[1], sys.argv[2]

def valid_patch(text):
    if not isinstance(text, str) or not text or len(text) > 65536 or "\x00" in text or "\r" in text:
        return False
    lines = (text[:-1] if text.endswith("\n") else text).split("\n")
    if len(lines) < 3:
        return False
    hunk = re.fullmatch(r"@@ -1(?:,([1-9][0-9]*))? \+1(?:,([1-9][0-9]*))? @@(?: .*)?", lines[0])
    if not hunk:
        return False
    oc, nc = int(hunk.group(1) or 1), int(hunk.group(2) or 1)
    if oc != nc:
        return False
    of = re.fullmatch(r"-FROM (python:[0-9]+(?:\.[0-9]+)*-slim)@sha256:([0-9a-f]{64})", lines[1])
    nf = re.fullmatch(r"\+FROM (python:[0-9]+(?:\.[0-9]+)*-slim)@sha256:([0-9a-f]{64})", lines[2])
    if not of or not nf or of.group(1) != nf.group(1) or of.group(2) == nf.group(2):
        return False
    ctx = lines[3:]
    return 1 + len(ctx) == oc and all(l.startswith(" ") for l in ctx)

if mode == "patch":
    raise SystemExit(0 if valid_patch(sys.stdin.read()) else 1)
if mode == "git-diff":
    text = sys.stdin.read()
    if not text or len(text) > 65536 or "\x00" in text or "\r" in text:
        raise SystemExit(1)
    lines = (text[:-1] if text.endswith("\n") else text).split("\n")
    ok = (len(lines) >= 7
          and lines[0] == "diff --git a/tools/browser/Dockerfile b/tools/browser/Dockerfile"
          and bool(re.fullmatch(r"index [0-9a-f]{7,64}\.\.[0-9a-f]{7,64} 100644", lines[1]))
          and lines[2] == "--- a/tools/browser/Dockerfile"
          and lines[3] == "+++ b/tools/browser/Dockerfile"
          and valid_patch("\n".join(lines[4:])))
    raise SystemExit(0 if ok else 1)
if mode == "pages":
    try:
        fd = os.open(target, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0))
        try:
            if not stat.S_ISREG(os.fstat(fd).st_mode):
                raise SystemExit(1)
            raw = os.read(fd, 1048577)
            if len(raw) > 1048576:
                raise SystemExit(1)
        finally:
            os.close(fd)
        env = json.loads(raw.decode("utf-8"))
    except Exception:
        raise SystemExit(1)
    if not isinstance(env, dict) or env.get("expected") != 1 or isinstance(env.get("expected"), bool):
        raise SystemExit(1)
    pages = env.get("pages")
    if not isinstance(pages, list):
        raise SystemExit(1)
    if pages and all(isinstance(x, dict) for x in pages):
        pages = [pages]
    recs = [r for p in pages if isinstance(p, list) and len(p) <= 100 for r in p]
    if len(recs) != 1 or not isinstance(recs[0], dict):
        raise SystemExit(1)
    r = recs[0]
    ok = (r.get("filename") == "tools/browser/Dockerfile" and r.get("previous_filename") is None
          and r.get("status") == "modified"
          and r.get("additions") == 1 and r.get("deletions") == 1 and r.get("changes") == 2
          and not any(isinstance(r.get(k), bool) for k in ("additions", "deletions", "changes"))
          and valid_patch(r.get("patch")))
    raise SystemExit(0 if ok else 1)
raise SystemExit(1)
' "$mode" "$target"
}

gate_is_browser_dockerfile_digest_patch() { _gate_browser_dockerfile_check patch; }
gate_is_browser_dockerfile_git_diff() { _gate_browser_dockerfile_check git-diff; }
gate_is_browser_dockerfile_digest_pages() {
  local pages_file="${1:-}"
  [ -n "$pages_file" ] && [ -f "$pages_file" ] && [ -r "$pages_file" ] && [ ! -L "$pages_file" ] || return 1
  _gate_browser_dockerfile_check pages "$pages_file"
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

gate_vehicle_command_relevant() {
  grep -Eq '^(sdkconfig\.defaults($|\.)|main/(command_exec\.cpp|vehicle_commands\.cpp|vehicle_ctrl\.(cpp|hpp)|vehicle_ctrl_internal\.hpp|vehicle_telemetry\.cpp|vehicle_pairing\.cpp|ble_client\.(cpp|hpp)|crypto_warmup\.hpp|logic/(command_registry|command_runner|command_deadline|ble_dispatcher|ble_readiness|ble_phase|ble_row|rx_framing|session_state|session_availability|command_result|command_fault|vcsec_response|key_rotation|ble_chunk|ble_deferred_event|ble_deferred_queue|connect_outcome|charge_control|vehicle_data|link_state|auto_enrollment|wake_poll|active_window|telemetry_poll|nimble_start_gate|identity_recovery|vin_transition|status_completion|crypto_warmup)\.hpp|idf_component\.yml)|patches/tesla-ble/|\.agents/skills/vehicle-command-audit/|test/test_tesla_ble_harness\.cpp|scripts/test-tesla-ble-harness\.sh|scripts/(apply-tesla-ble-patches\.(sh|py)|tesla-ble-patch-state\.json|check-dependency-contract\.py)$|docs/adr/0005-tesla-ble-seam\.md)'
}

gate_firmware_size_relevant() {
  grep -Eq '^(main/|CMakeLists\.txt$|cmake/admit-dependency-sources\.cmake$|sdkconfig|partitions\.csv$|patches/tesla-ble/|dependencies\.lock\.|esp-idf-toolchain\.txt$|scripts/(dependency_source\.py|nanopb-source\.json|apply-tesla-ble-patches\.(sh|py)|tesla-ble-patch-state\.json|check-idf-container-mounts\.py|ci-build-all\.sh|idf-docker\.sh|idf-version\.sh|firmware-size-baseline\.json|firmware-stack-baseline\.json)$)'
}

gate_checkbox_status() {
  local content="$1" key="$2"
  printf '%s' "$key" | grep -Eq '^(local-checks|skill-audit|project-review|feature-docs|pr-hygiene|vehicle-command-audit)$' \
    || { printf 'absent\n'; return 0; }
  printf '%s' "$content" | python3 -c '
import re, sys
key = sys.argv[1]
success, phrase = {
    "local-checks": ("passed", "pre-push verification"),
    "skill-audit": ("clean", "PR create/push gate"),
    "project-review": ("clean", "merge gate"),
    "feature-docs": ("synced", "merge gate"),
    "pr-hygiene": ("clean", "content gate"),
    "vehicle-command-audit": ("clean", "merge gate"),
}[key]
fence = None
comment = False
tasks = []
fence_re = re.compile(r"^ {0,3}(`{3,}|~{3,})(.*)$")
task_re = re.compile(r"^[-*+]\s+\[([ xX])\]\s+(.*)$")
for line in sys.stdin.read().splitlines():
    m = fence_re.match(line)
    if fence is not None:
        if m and m.group(1)[0] == fence[0] and len(m.group(1)) >= fence[1] and not m.group(2).strip():
            fence = None
        continue
    if comment:
        if "-->" in line:
            comment = False
        continue
    if m and not (m.group(1)[0] == "`" and "`" in m.group(2)):
        fence = (m.group(1)[0], len(m.group(1)))
        continue
    if line.lstrip().startswith(">") or line.startswith(("    ", "\t")):
        continue
    if "<!--" in line:
        if "-->" not in line.split("<!--", 1)[1]:
            comment = True
        continue
    tm = task_re.match(line)
    if tm:
        tasks.append((tm.group(1), tm.group(2).rstrip()))
tok = re.compile(rf"(?<![A-Za-z0-9-])(?:[$/]{re.escape(key)})(?![A-Za-z0-9-])", re.I)
hits = [(m, t) for m, t in tasks if tok.search(t)]
if not hits:
    print("absent")
elif len(hits) != 1:
    print("ambiguous")
else:
    mark, text = hits[0]
    rec = re.fullmatch(rf"`?[$/]{re.escape(key)}`?\s+{re.escape(success)}\s+—\s+{re.escape(phrase)}\s+@\s+([0-9a-f]{{40}})", text, re.I)
    if not rec or rec.group(1) != rec.group(1).lower():
        print("absent")
    elif mark.lower() != "x":
        print("unchecked")
    else:
        print("checked " + rec.group(1))
' "$key"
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

gate_head_sha() { git -C "${GATE_PROJ:-$PWD}" rev-parse --verify 'HEAD^{commit}' 2>/dev/null; }
gate_full_head_sha() { git -C "${GATE_PROJ:-$PWD}" rev-parse --verify 'HEAD^{commit}' 2>/dev/null; }
gate_branch() { git -C "${GATE_PROJ:-$PWD}" rev-parse --abbrev-ref HEAD 2>/dev/null; }

gate_push_head_sha() {
  local payload="$1" branch head token push_default remote ref source dest idx=0 after_opts=0 origin_fetch origin_push old_ifs
  local -a words=() positional=() refs=()
  case "$payload" in __GATE_UNSAFE_*|*[\"\'\\]*) return 2 ;; esac
  old_ifs="$IFS"
  IFS=$' \t\n'
  set -f
  # shellcheck disable=SC2206
  words=($payload)
  set +f
  IFS="$old_ifs"
  branch="$(gate_branch)"
  [ -n "$branch" ] && [ "$branch" != HEAD ] || return 2
  head="$(gate_full_head_sha)"
  [ -n "$head" ] || return 2
  while [ "$idx" -lt "${#words[@]}" ]; do
    token="${words[$idx]}"; idx=$((idx + 1))
    if [ "$after_opts" -eq 0 ]; then
      case "$token" in
        --) after_opts=1; continue ;;
        --all|--mirror|--tags|--delete|-d) return 2 ;;
        -u|--set-upstream|-f|--force|--force-if-includes|--atomic|--no-atomic|--no-verify|--porcelain|-q|--quiet|-v|--verbose|-n|--dry-run|--progress|--ipv4|--ipv6|--force-with-lease|--force-with-lease=*|--signed|--signed=*|--no-signed|--push-option=*) continue ;;
        -o|--push-option) [ "$idx" -lt "${#words[@]}" ] || return 2; idx=$((idx + 1)); continue ;;
        -*) return 2 ;;
      esac
    fi
    positional+=("$token")
  done
  if ((${#positional[@]} > 0)); then
    remote="${positional[0]}"
  else
    remote="$(git -C "${GATE_PROJ:-$PWD}" config --get "branch.$branch.pushRemote" 2>/dev/null || true)"
    [ -n "$remote" ] || remote="$(git -C "${GATE_PROJ:-$PWD}" config --get remote.pushDefault 2>/dev/null || true)"
    [ -n "$remote" ] || remote="$(git -C "${GATE_PROJ:-$PWD}" config --get "branch.$branch.remote" 2>/dev/null || true)"
    [ -n "$remote" ] || remote=origin
  fi
  [ "$remote" = origin ] || return 2
  origin_fetch="$(git -C "${GATE_PROJ:-$PWD}" remote get-url --all origin 2>/dev/null)" || return 2
  origin_push="$(git -C "${GATE_PROJ:-$PWD}" remote get-url --push --all origin 2>/dev/null)" || return 2
  [ "$(printf '%s\n' "$origin_fetch" | awk 'NF{n++} END{print n+0}')" -eq 1 ] && [ "$origin_fetch" = "$origin_push" ] || return 2
  [ "$(git -C "${GATE_PROJ:-$PWD}" config --bool --get push.followTags 2>/dev/null || true)" != true ] || return 2
  [ "$(git -C "${GATE_PROJ:-$PWD}" config --bool --get "remote.$remote.mirror" 2>/dev/null || true)" != true ] || return 2
  [ "$(git -C "${GATE_PROJ:-$PWD}" config --bool --get "remote.$remote.pushMirror" 2>/dev/null || true)" != true ] || return 2
  [ -z "$(git -C "${GATE_PROJ:-$PWD}" config --get-all "remote.$remote.push" 2>/dev/null || true)" ] || return 2
  ((${#positional[@]} > 1)) && refs=("${positional[@]:1}")
  ((${#refs[@]} <= 1)) || return 2
  if ((${#refs[@]} == 0)); then
    push_default="$(git -C "${GATE_PROJ:-$PWD}" config --get push.default 2>/dev/null || true)"
    case "${push_default:-simple}" in simple|current) ;; *) return 2 ;; esac
  else
    ref="${refs[0]#+}"; [ -n "$ref" ] || return 2
    if [[ "$ref" == *:* ]]; then
      source="${ref%%:*}"; dest="${ref#*:}"; [ -n "$source" ] && [ -n "$dest" ] || return 2
    else
      source="$ref"; dest="$branch"
    fi
    case "$source" in HEAD|"$branch"|"refs/heads/$branch") ;; *) return 2 ;; esac
    case "$dest" in "$branch"|"refs/heads/$branch") ;; *) return 2 ;; esac
  fi
  printf '%s\n' "$head"
}

gate_push_is_branch_delete() {
  local payload="$1" token remote target_branch branch_name idx=0 is_del=0 old_ifs
  local -a words=() positional=()
  case "$payload" in __GATE_UNSAFE_*|*[\"\'\\]*) return 2 ;; esac
  old_ifs="$IFS"
  IFS=$' \t\n'
  set -f
  # shellcheck disable=SC2206
  words=($payload)
  set +f
  IFS="$old_ifs"
  ((${#words[@]} >= 2)) || return 2
  while [ "$idx" -lt "${#words[@]}" ]; do
    token="${words[$idx]}"; idx=$((idx + 1))
    case "$token" in
      --delete|-d) is_del=1; continue ;;
      --porcelain|-q|--quiet) continue ;;
      -*) return 2 ;;
    esac
    positional+=("$token")
  done
  [ "$is_del" -eq 1 ] && ((${#positional[@]} == 2)) && [ "${positional[0]}" = origin ] || return 2
  local origin_fetch origin_push
  origin_fetch="$(git -C "${GATE_PROJ:-$PWD}" remote get-url --all origin 2>/dev/null)" || return 2
  origin_push="$(git -C "${GATE_PROJ:-$PWD}" remote get-url --push --all origin 2>/dev/null)" || return 2
  [ "$(printf '%s\n' "$origin_fetch" | awk 'NF{n++} END{print n+0}')" -eq 1 ] && [ "$origin_fetch" = "$origin_push" ] || return 2
  target_branch="${positional[1]}"
  case "$target_branch" in
    refs/heads/*) branch_name="${target_branch#refs/heads/}" ;;
    refs/*|heads/*|tags/*|remotes/*) return 2 ;;
    *) branch_name="$target_branch" ;;
  esac
  printf '%s' "$branch_name" | grep -Eq '^[0-9A-Za-z._/-]+$' || return 2
  case "$branch_name" in main|master|gh-pages|HEAD|""|-*|*..*|*/|/*|*.lock) return 2 ;; esac
  if git -C "${GATE_PROJ:-$PWD}" rev-parse --verify --quiet "refs/tags/$branch_name" >/dev/null 2>&1; then return 2; fi
  git -C "${GATE_PROJ:-$PWD}" rev-parse --verify --quiet "refs/heads/$branch_name" >/dev/null 2>&1 \
    || git -C "${GATE_PROJ:-$PWD}" rev-parse --verify --quiet "refs/remotes/origin/$branch_name" >/dev/null 2>&1 \
    || return 2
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
  local sel="$1" expected_base="${2:-}" json tok slug branch list count fields=body,headRefOid
  [ -z "$expected_base" ] || fields=body,headRefOid,baseRefOid
  slug="$(gate_repo_slug)" || return 2
  if command -v gh >/dev/null 2>&1; then
    if [ -n "$sel" ]; then
      printf '%s' "$sel" | grep -Eq '^[0-9]+$' || return 2
      json="$(agent_gate_run_bounded 30 env GH_HOST=github.com GH_REPO="github.com/$slug" gh pr view "$sel" --json "$fields" 2>/dev/null)" || return 2
    else
      branch="$(gate_branch)"; [ -n "$branch" ] && [ "$branch" != HEAD ] || return 2
      list="$(agent_gate_run_bounded 30 env GH_HOST=github.com GH_REPO="github.com/$slug" gh pr list --head "$branch" --state open --json number,body,headRefOid 2>/dev/null)" || return 2
      count="$(printf '%s' "$list" | python3 -c 'import json,sys; v=json.load(sys.stdin); assert isinstance(v,list); print(len(v))' 2>/dev/null)" || return 2
      [ "$count" = 0 ] && return 1
      [ "$count" = 1 ] || return 2
      json="$(printf '%s' "$list" | python3 -c 'import json,sys; print(json.dumps(json.load(sys.stdin)[0]))')" || return 2
    fi
  else
    tok="${GH_TOKEN:-${GITHUB_TOKEN:-}}"
    [ -n "$tok" ] && command -v curl >/dev/null 2>&1 && printf '%s' "$tok" | grep -Eq '^[A-Za-z0-9_.=-]+$' || return 2
    if [ -n "$sel" ]; then
      printf '%s' "$sel" | grep -Eq '^[0-9]+$' || return 2
      json="$(printf 'Authorization: Bearer %s\n' "$tok" | curl -fsSL --connect-timeout 5 --max-time 12 -H @- -H 'Accept: application/vnd.github+json' "https://api.github.com/repos/$slug/pulls/$sel" 2>/dev/null)" || return 2
    else
      branch="$(gate_branch)"; [ -n "$branch" ] && [ "$branch" != HEAD ] || return 2
      list="$(printf 'Authorization: Bearer %s\n' "$tok" | curl -fsSL --connect-timeout 5 --max-time 12 -H @- -H 'Accept: application/vnd.github+json' "https://api.github.com/repos/$slug/pulls?head=${slug%%/*}:$branch&state=open" 2>/dev/null)" || return 2
      count="$(printf '%s' "$list" | python3 -c 'import json,sys; v=json.load(sys.stdin); assert isinstance(v,list); print(len(v))' 2>/dev/null)" || return 2
      [ "$count" = 0 ] && return 1
      [ "$count" = 1 ] || return 2
      json="$(printf '%s' "$list" | python3 -c 'import json,sys; print(json.dumps(json.load(sys.stdin)[0]))')" || return 2
    fi
  fi
  printf '%s' "$json" | python3 -c '
import json, re, sys
v = json.load(sys.stdin)
head = v.get("headRefOid") or (v.get("head") or {}).get("sha") or ""
base = v.get("baseRefOid") or (v.get("base") or {}).get("sha") or ""
if sys.argv[1] and base != sys.argv[1]: raise SystemExit(1)
body = "" if v.get("body") is None else v.get("body")
if not isinstance(head, str) or not re.fullmatch(r"[0-9a-fA-F]{40}", head) or not isinstance(body, str) or "\x00" in body:
    raise SystemExit(1)
print(head)
sys.stdout.write(body)
' "$expected_base" || return 2
}

gate_extract_changed_pages() {
  local expected="$1"
  python3 -c '
import json, pathlib, sys
expected = int(sys.argv[1])
if not 0 <= expected <= 3000: raise SystemExit(1)
pages = json.load(sys.stdin)
if not isinstance(pages, list): raise SystemExit(1)
if pages and all(isinstance(x, dict) for x in pages): pages = [pages]
recs = []
for p in pages:
    if not isinstance(p, list) or len(p) > 100: raise SystemExit(1)
    recs.extend(p)
if len(recs) != expected: raise SystemExit(1)
paths = []
for r in recs:
    if not isinstance(r, dict): raise SystemExit(1)
    vals = [r.get("filename")] + ([r.get("previous_filename")] if r.get("previous_filename") is not None else [])
    for val in vals:
        if not isinstance(val, str) or not val or "\n" in val or "\x00" in val: raise SystemExit(1)
        pp = pathlib.PurePosixPath(val)
        if pp.is_absolute() or ".." in pp.parts: raise SystemExit(1)
        if val not in paths: paths.append(val)
sys.stdout.write("\n".join(paths))
' "$expected"
}

gate_write_changed_pages_envelope() {
  local expected="$1" out_file="$2"
  [ -n "$out_file" ] && [ ! -L "$out_file" ] || return 1
  python3 -c '
import json, pathlib, sys
expected = int(sys.argv[1])
if not 0 <= expected <= 3000: raise SystemExit(1)
pages = json.load(sys.stdin)
if not isinstance(pages, list): raise SystemExit(1)
out = pathlib.Path(sys.argv[2])
if out.is_symlink(): raise SystemExit(1)
out.write_text(json.dumps({"expected": expected, "pages": pages}), encoding="utf-8")
' "$expected" "$out_file"
}

gate_pr_changed_files() {
  local sel="$1" pages_out="${2:-}" slug meta number expected pages tok page page_json page_count retrieved separator deadline
  slug="$(gate_repo_slug)" || return 2
  if command -v gh >/dev/null 2>&1; then
    if [ -n "$sel" ]; then
      printf '%s' "$sel" | grep -Eq '^[0-9]+$' || return 2
      meta="$(agent_gate_run_bounded 30 env GH_HOST=github.com GH_REPO="github.com/$slug" gh pr view "$sel" --json number,changedFiles 2>/dev/null)" || return 2
    else
      meta="$(agent_gate_run_bounded 30 env GH_HOST=github.com GH_REPO="github.com/$slug" gh pr view --json number,changedFiles 2>/dev/null)" || return 2
    fi
    read -r number expected <<EOF
$(printf '%s' "$meta" | python3 -c 'import json,sys; v=json.load(sys.stdin); n=v.get("number"); c=v.get("changedFiles"); assert type(n) is int and n>0 and type(c) is int and 0<=c<=3000; print(n,c)' 2>/dev/null)
EOF
    [ -n "$number" ] && [ -n "$expected" ] || return 2
    pages="$(agent_gate_run_bounded 60 env GH_HOST=github.com GH_REPO="github.com/$slug" gh api --hostname github.com --paginate --slurp "repos/$slug/pulls/$number/files?per_page=100" 2>/dev/null)" || return 2
    if [ -n "$pages_out" ]; then
      printf '%s' "$pages" | gate_write_changed_pages_envelope "$expected" "$pages_out" || return 2
    fi
    printf '%s' "$pages" | gate_extract_changed_pages "$expected" || return 2
    return 0
  fi
  tok="${GH_TOKEN:-${GITHUB_TOKEN:-}}"
  [ -n "$tok" ] && command -v curl >/dev/null 2>&1 && printf '%s' "$tok" | grep -Eq '^[A-Za-z0-9_.=-]+$' && [ -n "$sel" ] && printf '%s' "$sel" | grep -Eq '^[0-9]+$' || return 2
  number="$sel"
  meta="$(printf 'Authorization: Bearer %s\n' "$tok" | curl -fsSL --connect-timeout 5 --max-time 12 -H @- -H 'Accept: application/vnd.github+json' "https://api.github.com/repos/$slug/pulls/$number" 2>/dev/null)" || return 2
  expected="$(printf '%s' "$meta" | python3 -c 'import json,sys; c=json.load(sys.stdin).get("changed_files"); assert type(c) is int and 0<=c<=3000; print(c)' 2>/dev/null)" || return 2
  deadline=$((SECONDS + 60)); pages='['; separator=''; retrieved=0; page=1
  while :; do
    [ "$SECONDS" -lt "$deadline" ] || return 2
    page_json="$(printf 'Authorization: Bearer %s\n' "$tok" | curl -fsSL --connect-timeout 5 --max-time 12 -H @- -H 'Accept: application/vnd.github+json' "https://api.github.com/repos/$slug/pulls/$number/files?per_page=100&page=$page" 2>/dev/null)" || return 2
    page_count="$(printf '%s' "$page_json" | python3 -c 'import json,sys; v=json.load(sys.stdin); assert isinstance(v,list) and len(v)<=100; print(len(v))' 2>/dev/null)" || return 2
    pages="${pages}${separator}${page_json}"; separator=,
    retrieved=$((retrieved + page_count))
    [ "$retrieved" -le "$expected" ] || return 2
    [ "$retrieved" -eq "$expected" ] && break
    [ "$page_count" -eq 100 ] || return 2
    page=$((page + 1)); [ "$page" -le 30 ] || return 2
  done
  pages="${pages}]"
  if [ -n "$pages_out" ]; then
    printf '%s' "$pages" | gate_write_changed_pages_envelope "$expected" "$pages_out" || return 2
  fi
  printf '%s' "$pages" | gate_extract_changed_pages "$expected" || return 2
}
