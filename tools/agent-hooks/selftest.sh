#!/usr/bin/env bash
# Fast end-to-end self-test for tesla-key-esp32 agent hooks and PR/push gates.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
gate="$root/tools/agent-hooks/require-pr-gates.sh"

# 1. Unit self-tests
python3 "$root/tools/agent-hooks/agent_hook.py" --self-test
python3 "$root/tools/agent-hooks/merge_payload.py" --self-test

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

# Conditional $feature-docs required when main/ changes
printf 'main/app_main.cpp\n' >"$tmp/files-main.txt"
if AGENT_POLICY_CI=1 AGENT_PR_BODY_FILE="$tmp/body-ok.md" \
  AGENT_PR_HEAD_SHA="$head_sha" AGENT_CHANGED_FILES_FILE="$tmp/files-main.txt" \
  "$gate" --no-discovery >/dev/null 2>&1; then
  echo "selftest: missing conditional \$feature-docs unexpectedly passed" >&2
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

# Missing, truncated, or incomplete pr-gate-lib.sh fails require-pr-gates.sh closed
lib_fix="$tmp/gate-copy"
mkdir -p "$lib_fix/tools/agent-hooks"
cp "$gate" "$root/tools/agent-hooks/merge_payload.py" "$lib_fix/tools/agent-hooks/"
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

# 3. Full Antigravity pre-tool setup contract
python3 "$root/test/test_agent_hooks_setup.py"

echo "agent-hooks selftest: PASS"
