#!/usr/bin/env bash
# Fast end-to-end self-test for tesla-key-esp32 agent hooks and PR/push gates.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if ! python3 -c 'import sys; raise SystemExit(sys.version_info < (3, 11))' >/dev/null 2>&1; then
  exec "$root/scripts/with-host-python.sh" bash "$0" "$@"
fi
gate="$root/tools/agent-hooks/require-pr-gates.sh"

# 1. Unit self-tests
python3 "$root/tools/agent-hooks/agent_hook.py" --self-test
python3 "$root/tools/agent-hooks/merge_payload.py" --self-test
python3 "$root/tools/agent-hooks/pr_gates.py" --self-test

# 2. CI / --check mode PR gate tests
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

head_sha="abcdef1234567890abcdef1234567890abcdef12"
other_sha="1111111111111111111111111111111111111111"

cat >"$tmp/body-ok.md" <<EOF
- [x] \`\$local-checks\` passed — pre-push verification @ $head_sha
- [x] \`\$skill-audit\` clean — PR create/push gate @ $head_sha
- [x] \`\$project-review\` clean — merge gate @ $head_sha
- [x] \`\$pr-hygiene\` clean — content gate @ $head_sha
EOF
printf 'docs/README.md\n' >"$tmp/files-docs.txt"

AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-ok.md" \
  AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-docs.txt" \
  "$gate" --no-discovery >/dev/null

# Stale SHA fails
sed "s/$head_sha/$other_sha/g" "$tmp/body-ok.md" >"$tmp/body-stale.md"
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-stale.md" \
  AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-docs.txt" \
  "$gate" --no-discovery >/dev/null 2>&1; then
  echo "selftest: stale SHA unexpectedly passed" >&2
  exit 1
fi

# Conditional $feature-docs required when main/ or Pages runtime changes, not on ordinary docs
printf 'main/app_main.cpp\n' >"$tmp/files-main.txt"
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-ok.md" \
  AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-main.txt" \
  "$gate" --no-discovery >/dev/null 2>&1; then
  echo "selftest: missing conditional \$feature-docs unexpectedly passed" >&2
  exit 1
fi
for pages_file in "docs/esp-serial-flasher.mjs" "docs/improv-serial.mjs" "docs/vendor/esp-flasher-stub-2.2.0-esp32.json"; do
  printf '%s\n' "$pages_file" >"$tmp/files-pages.txt"
  if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-ok.md" \
    AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-pages.txt" \
    "$gate" --no-discovery >/dev/null 2>&1; then
    echo "selftest: missing conditional \$feature-docs for $pages_file unexpectedly passed" >&2
    exit 1
  fi
  (
    # shellcheck source=pr-gate-lib.sh
    source "$root/tools/agent-hooks/pr-gate-lib.sh"
    gate_feature_docs_relevant <"$tmp/files-pages.txt"
  ) || { echo "selftest: gate_feature_docs_relevant missed $pages_file" >&2; exit 1; }
done
if (
  # shellcheck source=pr-gate-lib.sh
  source "$root/tools/agent-hooks/pr-gate-lib.sh"
  printf 'docs/README.md\n' | gate_feature_docs_relevant
); then
  echo "selftest: gate_feature_docs_relevant unexpectedly matched docs/README.md" >&2
  exit 1
fi

# Conditional $vehicle-command-audit required when main/vehicle_commands.cpp changes
printf 'main/vehicle_commands.cpp\n' >"$tmp/files-vc.txt"
cat >"$tmp/body-feat.md" <<EOF
$(cat "$tmp/body-ok.md")
- [x] \`\$feature-docs\` synced — merge gate @ $head_sha
EOF
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-feat.md" \
  AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-vc.txt" \
  "$gate" --no-discovery >/dev/null 2>&1; then
  echo "selftest: missing conditional \$vehicle-command-audit unexpectedly passed" >&2
  exit 1
fi

# Strict Renovate maintenance requires no manual records
printf '.github/renovate.json\n' >"$tmp/files-renovate.txt"
: >"$tmp/body-empty.md"
AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-empty.md" \
  AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-renovate.txt" \
  "$gate" --no-discovery >/dev/null

# Browser Dockerfile digest-only patch exemption (and rejection of tag change)
# shellcheck source=/dev/null
. "$root/tools/agent-hooks/pr-gate-lib.sh"
old_d="$(printf 'a%.0s' {1..64})"
new_d="$(printf 'b%.0s' {1..64})"
printf '@@ -1,2 +1,2 @@\n-FROM python:3.12-slim@sha256:%s\n+FROM python:3.12-slim@sha256:%s\n RUN true\n' "$old_d" "$new_d" \
  | gate_is_browser_dockerfile_digest_patch
if printf '@@ -1,2 +1,2 @@\n-FROM python:3.12-slim@sha256:%s\n+FROM python:3.13-slim@sha256:%s\n RUN true\n' "$old_d" "$new_d" \
  | gate_is_browser_dockerfile_digest_patch; then
  echo "selftest: tag change in Dockerfile unexpectedly passed" >&2
  exit 1
fi

# Missing, truncated, or incomplete pr-gate-lib.sh / pr_gates.py fails require-pr-gates.sh closed
lib_fix="$tmp/gate-copy"
mkdir -p "$lib_fix/tools/agent-hooks"
cp "$gate" "$root/tools/agent-hooks/merge_payload.py" "$root/tools/agent-hooks/pr_gates.py" "$lib_fix/tools/agent-hooks/"
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-ok.md" AGENT_PR_HEAD_SHA="$head_sha" \
  AGENT_CHANGED_FILES_FILE="$tmp/files-docs.txt" \
  "$lib_fix/tools/agent-hooks/require-pr-gates.sh" --project-dir "$lib_fix" --no-discovery >/dev/null 2>&1; then
  echo "selftest: missing pr-gate-lib.sh unexpectedly passed" >&2
  exit 1
fi
: >"$lib_fix/tools/agent-hooks/pr-gate-lib.sh"
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-ok.md" AGENT_PR_HEAD_SHA="$head_sha" \
  AGENT_CHANGED_FILES_FILE="$tmp/files-docs.txt" \
  "$lib_fix/tools/agent-hooks/require-pr-gates.sh" --project-dir "$lib_fix" --no-discovery >/dev/null 2>&1; then
  echo "selftest: truncated pr-gate-lib.sh unexpectedly passed" >&2
  exit 1
fi
grep -v '^gate_feature_docs_relevant()' "$root/tools/agent-hooks/pr-gate-lib.sh" >"$lib_fix/tools/agent-hooks/pr-gate-lib.sh"
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-ok.md" AGENT_PR_HEAD_SHA="$head_sha" \
  AGENT_CHANGED_FILES_FILE="$tmp/files-docs.txt" \
  "$lib_fix/tools/agent-hooks/require-pr-gates.sh" --project-dir "$lib_fix" --no-discovery >/dev/null 2>&1; then
  echo "selftest: incomplete pr-gate-lib.sh unexpectedly passed" >&2
  exit 1
fi

# Push config, refspec, foreign-remote, push-URL parity, and non-canonical merge rejections
push_fix="$tmp/push-repo"
git init -q "$push_fix"
git -C "$push_fix" config user.name Fixture
git -C "$push_fix" config user.email fixture@example.invalid
: >"$push_fix/README.md"
git -C "$push_fix" add README.md
git -C "$push_fix" -c core.hooksPath=/dev/null -c commit.gpgsign=false commit -q -m init
git -C "$push_fix" checkout -q -b agent/test
git -C "$push_fix" remote add origin https://github.com/0Bu/tesla-key-esp32.git
(
  export GATE_PROJ="$push_fix"
  [ "$(gate_push_head_sha "origin agent/test")" = "$(git -C "$push_fix" rev-parse HEAD)" ]
  if gate_push_head_sha "upstream agent/test" >/dev/null 2>&1; then exit 1; fi
  git -C "$push_fix" config remote.origin.mirror true
  if gate_push_head_sha "origin agent/test" >/dev/null 2>&1; then exit 1; fi
  git -C "$push_fix" config --unset remote.origin.mirror
  git -C "$push_fix" config remote.origin.pushMirror true
  if gate_push_head_sha "origin agent/test" >/dev/null 2>&1; then exit 1; fi
  git -C "$push_fix" config --unset remote.origin.pushMirror
  git -C "$push_fix" config remote.origin.push 'refs/heads/*:refs/heads/*'
  if gate_push_head_sha "origin agent/test" >/dev/null 2>&1; then exit 1; fi
  git -C "$push_fix" config --unset remote.origin.push
  git -C "$push_fix" config push.followTags true
  if gate_push_head_sha "origin agent/test" >/dev/null 2>&1; then exit 1; fi
  git -C "$push_fix" config --unset push.followTags
  git -C "$push_fix" config push.default matching
  if gate_push_head_sha "origin" >/dev/null 2>&1; then exit 1; fi
  git -C "$push_fix" config --unset push.default
  git -C "$push_fix" remote set-url --push origin https://github.com/example/other.git
  if gate_push_head_sha "origin agent/test" >/dev/null 2>&1; then exit 1; fi
  if gate_push_is_branch_delete "--delete origin agent/test" >/dev/null 2>&1; then exit 1; fi
  git -C "$push_fix" remote set-url --delete --push origin https://github.com/example/other.git
  if gate_push_is_branch_delete "--delete origin main" >/dev/null 2>&1; then exit 1; fi
  [ "$(gate_push_head_sha "")" = "$(git -C "$push_fix" rev-parse HEAD)" ]
  if TMPDIR=/nonexistent_dir_xyz gate_push_head_sha "upstream main" >/dev/null 2>&1; then exit 1; fi
  if TMPDIR=/nonexistent_dir_xyz gate_push_is_branch_delete "--delete origin main" >/dev/null 2>&1; then exit 1; fi
)
if printf '{"toolCall":{"name":"run_command","args":{"CommandLine":"gh pr merge 42 --squash","Cwd":"%s"}}}' "$root" \
  | "$gate" --project-dir "$root" >/dev/null 2>&1; then
  echo "selftest: non-canonical gh pr merge unexpectedly passed" >&2
  exit 1
fi

# 3. End-to-end --expected-head, --expected-base, and PAGES_FILE digest-only exemption in --check mode
base_sha="$(git -C "$root" rev-parse HEAD~1)"
real_head_sha="$(git -C "$root" rev-parse HEAD)"
cat >"$tmp/body-real.md" <<EOF
- [x] \`\$local-checks\` passed — pre-push verification @ $real_head_sha
- [x] \`\$skill-audit\` clean — PR create/push gate @ $real_head_sha
- [x] \`\$project-review\` clean — merge gate @ $real_head_sha
- [x] \`\$pr-hygiene\` clean — content gate @ $real_head_sha
EOF
AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-real.md" \
  AGENT_PR_HEAD_SHA="$real_head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-docs.txt" \
  "$gate" --no-discovery --pr 42 --expected-head "$real_head_sha" --expected-base "$base_sha" >/dev/null

if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-real.md" \
  AGENT_PR_HEAD_SHA="$real_head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-docs.txt" \
  "$gate" --no-discovery --pr 42 --expected-head "$other_sha" --expected-base "$base_sha" >/dev/null 2>&1; then
  echo "selftest: mismatched --expected-head unexpectedly passed" >&2
  exit 1
fi
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-real.md" \
  AGENT_PR_HEAD_SHA="$real_head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-docs.txt" \
  "$gate" --no-discovery --pr 42 --expected-head "$real_head_sha" --expected-base "$other_sha" >/dev/null 2>&1; then
  echo "selftest: non-ancestor --expected-base unexpectedly passed" >&2
  exit 1
fi

printf 'tools/browser/Dockerfile\n' >"$tmp/files-docker.txt"
cat >"$tmp/pages-ok.json" <<EOF
{"expected":1,"pages":[[{"filename":"tools/browser/Dockerfile","status":"modified","additions":1,"deletions":1,"changes":2,"patch":"@@ -1,2 +1,2 @@\n-FROM python:3.12-slim@sha256:$old_d\n+FROM python:3.12-slim@sha256:$new_d\n RUN true\n"}]]}
EOF
AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-empty.md" \
  AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-docker.txt" \
  AGENT_CHANGED_FILES_PAGES_FILE="$tmp/pages-ok.json" \
  "$gate" --no-discovery >/dev/null

cat >"$tmp/pages-tag.json" <<EOF
{"expected":1,"pages":[[{"filename":"tools/browser/Dockerfile","status":"modified","additions":1,"deletions":1,"changes":2,"patch":"@@ -1,2 +1,2 @@\n-FROM python:3.12-slim@sha256:$old_d\n+FROM python:3.13-slim@sha256:$new_d\n RUN true\n"}]]}
EOF
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-empty.md" \
  AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-docker.txt" \
  AGENT_CHANGED_FILES_PAGES_FILE="$tmp/pages-tag.json" \
  "$gate" --no-discovery >/dev/null 2>&1; then
  echo "selftest: tag change in PAGES_FILE unexpectedly passed" >&2
  exit 1
fi

# 4. End-to-end canonical kind=merge and kind=push with a stubbed gh CLI on a temp repo copy
e2e_fix="$tmp/e2e-repo"
mkdir -p "$e2e_fix/tools" "$e2e_fix/bin"
cp -R "$root/tools/agent-hooks" "$e2e_fix/tools/agent-hooks"
git init -q "$e2e_fix"
git -C "$e2e_fix" config user.name Fixture
git -C "$e2e_fix" config user.email fixture@example.invalid
printf 'docs\n' >"$e2e_fix/README.md"
git -C "$e2e_fix" add README.md
git -C "$e2e_fix" -c core.hooksPath=/dev/null -c commit.gpgsign=false commit -q -m init
git -C "$e2e_fix" checkout -q -b agent/e2e
git -C "$e2e_fix" remote add origin https://github.com/0Bu/tesla-key-esp32.git
e2e_sha="$(git -C "$e2e_fix" rev-parse HEAD)"

cat >"$e2e_fix/pr-body.md" <<EOF
- [x] \`\$local-checks\` passed — pre-push verification @ $e2e_sha
- [x] \`\$skill-audit\` clean — PR create/push gate @ $e2e_sha
- [x] \`\$project-review\` clean — merge gate @ $e2e_sha
- [x] \`\$pr-hygiene\` clean — content gate @ $e2e_sha
EOF

cat >"$e2e_fix/bin/gh" <<'GHSTUB'
#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
args = sys.argv[1:]
body = Path(os.environ["STUB_PR_BODY_FILE"]).read_text(encoding="utf-8")
head = os.environ["STUB_PR_HEAD"]
if args[:2] == ["pr", "view"]:
    if "--json" in args:
        fields = args[args.index("--json") + 1]
        if fields == "body,headRefOid":
            print(json.dumps({"body": body, "headRefOid": head}))
        elif fields == "number,changedFiles":
            print(json.dumps({"number": 42, "changedFiles": 1}))
elif args[:2] == ["pr", "list"]:
    print(json.dumps([{"number": 42, "body": body, "headRefOid": head}]))
elif args[:1] == ["api"]:
    print(json.dumps([[{"filename": "README.md"}]]))
GHSTUB
chmod +x "$e2e_fix/bin/gh"

(
  export PATH="$e2e_fix/bin:$PATH"
  export STUB_PR_BODY_FILE="$e2e_fix/pr-body.md"
  export STUB_PR_HEAD="$e2e_sha"
  # Canonical merge passes with full records
  printf '{"toolCall":{"name":"run_command","args":{"CommandLine":"gh --repo github.com/0Bu/tesla-key-esp32 pr merge 42 --match-head-commit %s --squash","Cwd":"%s"}}}' "$e2e_sha" "$e2e_fix" \
    | "$e2e_fix/tools/agent-hooks/require-pr-gates.sh" --project-dir "$e2e_fix" >/dev/null
  # Canonical merge fails when args.Cwd is outside the worktree even if top-level payload.cwd is the repo
  if printf '{"cwd":"%s","toolCall":{"name":"run_command","args":{"CommandLine":"gh --repo github.com/0Bu/tesla-key-esp32 pr merge 42 --match-head-commit %s --squash","Cwd":"/tmp"}}}' "$e2e_fix" "$e2e_sha" \
    | "$e2e_fix/tools/agent-hooks/require-pr-gates.sh" --project-dir "$e2e_fix" >/dev/null 2>&1; then
    echo "selftest: merge with outside args.Cwd unexpectedly passed" >&2
    exit 1
  fi
  # Push to open PR passes with current $skill-audit and $pr-hygiene
  printf '{"toolCall":{"name":"run_command","args":{"CommandLine":"git push origin agent/e2e","Cwd":"%s"}}}' "$e2e_fix" \
    | "$e2e_fix/tools/agent-hooks/require-pr-gates.sh" --project-dir "$e2e_fix" >/dev/null

  # Missing $skill-audit fails BOTH merge and push
  grep -v 'skill-audit' "$e2e_fix/pr-body.md" >"$e2e_fix/pr-body-noskill.md"
  export STUB_PR_BODY_FILE="$e2e_fix/pr-body-noskill.md"
  if printf '{"toolCall":{"name":"run_command","args":{"CommandLine":"gh --repo github.com/0Bu/tesla-key-esp32 pr merge 42 --match-head-commit %s --squash","Cwd":"%s"}}}' "$e2e_sha" "$e2e_fix" \
    | "$e2e_fix/tools/agent-hooks/require-pr-gates.sh" --project-dir "$e2e_fix" >/dev/null 2>&1; then
    echo "selftest: merge missing \$skill-audit unexpectedly passed" >&2
    exit 1
  fi
  if printf '{"toolCall":{"name":"run_command","args":{"CommandLine":"git push origin agent/e2e","Cwd":"%s"}}}' "$e2e_fix" \
    | "$e2e_fix/tools/agent-hooks/require-pr-gates.sh" --project-dir "$e2e_fix" >/dev/null 2>&1; then
    echo "selftest: push missing \$skill-audit unexpectedly passed" >&2
    exit 1
  fi
)

echo "agent-hooks selftest: PASS"
