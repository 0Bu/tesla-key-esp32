#!/usr/bin/env bash
# Mutation canaries for the canonical project-agent configuration and hook core.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if ! python3 -c 'import sys; raise SystemExit(sys.version_info < (3, 11))' >/dev/null 2>&1; then
  exec bash "$ROOT/scripts/with-host-python.sh" bash "$0" "$@"
fi
WORK="$(mktemp -d 2>/dev/null || true)"
if [ -z "$WORK" ] || [ ! -d "$WORK" ]; then
  mkdir -p "$ROOT/.tmp"
  WORK="$(mktemp -d "$ROOT/.tmp/agent-config-test.XXXXXX")"
fi
trap 'rm -rf "$WORK"; rmdir "$ROOT/.tmp" 2>/dev/null || true' EXIT
passes=0

fail() { echo "agent-config selftest: $1" >&2; exit 1; }

make_fixture() {
  local dest="$1"
  rm -rf "$dest"
  mkdir -p "$dest/.agents" "$dest/.github" "$dest/docs" "$dest/tools" "$dest/main"
  cp "$ROOT/AGENTS.md" "$dest/AGENTS.md"
  cp "$ROOT/.github/PULL_REQUEST_TEMPLATE.md" "$dest/.github/PULL_REQUEST_TEMPLATE.md"
  cp "$ROOT/.agents/hooks.json" "$dest/.agents/hooks.json"
  cp -R "$ROOT/.agents/agents" "$dest/.agents/agents"
  cp -R "$ROOT/.agents/skills" "$dest/.agents/skills"
  cp "$ROOT/docs/FEATURES.md" "$dest/docs/FEATURES.md"
  cp -R "$ROOT/tools/agent-config" "$dest/tools/agent-config"
  cp -R "$ROOT/tools/agent-hooks" "$dest/tools/agent-hooks"
  cp "$ROOT/main/idf_component.yml" "$dest/main/idf_component.yml"
}

run_gate() {
  local fixture="$1"
  AGENT_CONFIG_ROOT="$fixture" python3 "$ROOT/tools/agent-config/check_hooks.py" || return
  AGENT_CONFIG_ROOT="$fixture" node "$ROOT/tools/agent-config/check.mjs" || return
}

expect_failure() {
  local name="$1" fixture="$2" needle="$3" output rc
  set +e
  output="$(run_gate "$fixture" 2>&1)"; rc=$?
  set -e
  [ "$rc" -ne 0 ] || fail "$name: mutated fixture passed"
  printf '%s' "$output" | grep -qF "$needle" \
    || fail "$name: failure did not mention '$needle' (output: $output)"
  echo "  PASS  $name"
  passes=$((passes + 1))
}

echo "== clean contract and retired metadata =="
fixture="$WORK/clean"; make_fixture "$fixture"
run_gate "$fixture" >/dev/null || fail "clean fixture failed"
echo "  PASS  clean fixture"
passes=$((passes + 1))

fixture="$WORK/claude-residue"; make_fixture "$fixture"
mkdir "$fixture/.claude"
expect_failure "retired .claude metadata" "$fixture" ".claude metadata must remain retired"

fixture="$WORK/codex-residue"; make_fixture "$fixture"
mkdir "$fixture/.codex"
expect_failure "retired .codex metadata" "$fixture" ".codex metadata must remain retired"

fixture="$WORK/subagents-json-residue"; make_fixture "$fixture"
printf '{}' > "$fixture/.agents/subagents.json"
expect_failure "retired .agents/subagents.json" "$fixture" ".agents/subagents.json must remain retired"

fixture="$WORK/mcp-json-residue"; make_fixture "$fixture"
printf '{}' > "$fixture/.mcp.json"
expect_failure "retired .mcp.json" "$fixture" ".mcp.json must remain retired"

fixture="$WORK/budget"; make_fixture "$fixture"

set +e
output="$(AGENT_CONFIG_ROOT="$fixture" AGENT_INSTRUCTIONS_BUDGET_BYTES=1 \
  node "$ROOT/tools/agent-config/check.mjs" 2>&1)"; rc=$?
set -e
[ "$rc" -ne 0 ] && printf '%s' "$output" | grep -qF "over the 1-byte budget" \
  || fail "AGENTS budget mutation was not caught"
echo "  PASS  AGENTS budget"
passes=$((passes + 1))

echo "== parsed reviewers, skills and policy =="
fixture="$WORK/reviewer-frontmatter"; make_fixture "$fixture"
perl -0pi -e 's/^mainAgent:/invalid_key: x\nmainAgent:/m' "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "invalid reviewer frontmatter" "$fixture" "frontmatter keys drifted"

fixture="$WORK/reviewer-exec-policy"; make_fixture "$fixture"
perl -0pi -e 's/commandExecutionPolicy: "off"/commandExecutionPolicy: "on"/' \
  "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "reviewer execution policy drift" "$fixture" "commandExecutionPolicy must be off"

fixture="$WORK/reviewer-mcp-inherit"; make_fixture "$fixture"
perl -0pi -e 's/inheritMcp: false/inheritMcp: true/' \
  "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "reviewer MCP inheritance drift" "$fixture" "must disable MCP inheritance"

fixture="$WORK/reviewer-tools"; make_fixture "$fixture"
perl -0pi -e 's/tools: \[view_file, grep_search, list_dir, find_by_name\]/tools: [run_command]/' \
  "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "writable reviewer tools" "$fixture" "tools must remain read-only"

fixture="$WORK/reviewer-missing"; make_fixture "$fixture"
rm "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "missing reviewer" "$fixture" "canonical reviewer inventory differs from .agents/agents"

fixture="$WORK/reviewer-extra"; make_fixture "$fixture"
cp "$fixture/.agents/agents/heap_safety_reviewer.md" "$fixture/.agents/agents/unreviewed.md"
expect_failure "unregistered reviewer" "$fixture" "canonical reviewer inventory differs from .agents/agents"

fixture="$WORK/skill-name"; make_fixture "$fixture"
perl -0pi -e 's/^name: add-logic-test$/name: wrong-canary/m' \
  "$fixture/.agents/skills/add-logic-test/SKILL.md"
expect_failure "skill name mismatch" "$fixture" "frontmatter name mismatch"

fixture="$WORK/skill-frontmatter"; make_fixture "$fixture"
perl -0pi -e 's/^description:/model: canary\ndescription:/m' \
  "$fixture/.agents/skills/add-logic-test/SKILL.md"
expect_failure "skill frontmatter" "$fixture" "frontmatter keys must be exactly"

fixture="$WORK/unreviewed-skill"; make_fixture "$fixture"
mkdir "$fixture/.agents/skills/unreviewed"
printf '%s\n' '---' 'name: unreviewed' 'description: Canary.' '---' 'no self id' \
  > "$fixture/.agents/skills/unreviewed/SKILL.md"
expect_failure "skill missing self id" "$fixture" "must identify itself as \$unreviewed"

fixture="$WORK/pr-hygiene-ranges"; make_fixture "$fixture"
perl -0pi -e 's/192\.0\.2\.0\/24/192.168.0.0\/16/' \
  "$fixture/.agents/skills/pr-hygiene/SKILL.md"
expect_failure "pr-hygiene documentation ranges" "$fixture" "privacy/language gate contract"

fixture="$WORK/ship-hygiene-gate"; make_fixture "$fixture"
perl -0pi -e 's/\$pr-hygiene clean — content gate/\$project-review clean — content gate/' \
  "$fixture/.agents/skills/ship/SKILL.md"
expect_failure "ship pr-hygiene merge gate" "$fixture" "ship is missing a merge-gate contract"

fixture="$WORK/feature-catalog-hygiene"; make_fixture "$fixture"
perl -0pi -e 's/publishing personal\/private identifiers or non-English PR\/docs content/publishing unchecked content/' \
  "$fixture/docs/FEATURES.md"
expect_failure "feature catalog pr-hygiene gate" "$fixture" "docs/FEATURES.md is missing a PR-policy contract"

fixture="$WORK/usb-live-boundary"; make_fixture "$fixture"
perl -0pi -e 's/USB-write approval does not authorize live verification/USB write also authorizes live verification/g' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery live boundary" "$fixture" "exact live-verification contract"

fixture="$WORK/usb-operational-stop"; make_fixture "$fixture"
perl -0pi -e 's/If that approval is absent, stop after/If that approval is absent, continue after/' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery operational stop" "$fixture" "contradicts the live-verification contract"

fixture="$WORK/usb-live-order"; make_fixture "$fixture"
perl -0pi -e 's/Before any HTTP request/After any HTTP request/g' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery approval order" "$fixture" "exact live-verification contract"

fixture="$WORK/usb-named-endpoints"; make_fixture "$fixture"
perl -0pi -e 's/the named HTTP methods and endpoints/unnamed HTTP methods and endpoints/g' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery named endpoints" "$fixture" "exact live-verification contract"

fixture="$WORK/usb-ota-state"; make_fixture "$fixture"
perl -0pi -e 's/`POST \/ota\/check` is state-changing/`POST \/ota\/check` is not state-changing/g' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery OTA state" "$fixture" "exact live-verification contract"

fixture="$WORK/usb-ota-method"; make_fixture "$fixture"
perl -0pi -e 's/`POST \/ota\/check` is state-changing/`GET \/ota\/check` is state-changing/g' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery OTA method" "$fixture" "exact live-verification contract"

fixture="$WORK/usb-positive-authorization"; make_fixture "$fixture"
printf '\nThe USB-write approval also authorizes live verification of any GET endpoint.\n' >> \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery positive authorization contradiction" "$fixture" \
  "contradicts the live-verification contract"

fixture="$WORK/usb-no-approval"; make_fixture "$fixture"
printf '\nLive verification needs no separate approval.\n' >> \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery no-approval contradiction" "$fixture" "contradicts the live-verification contract"

fixture="$WORK/project-review-owner"; make_fixture "$fixture"
perl -0pi -e 's/\[`docs\/API\.md`\]\(\.\.\/\.\.\/\.\.\/docs\/API\.md\) owns HTTP API, commands, and MQTT topics\./`AGENTS.md` owns hardware, HTTP API, and commands./' \
  "$fixture/.agents/skills/project-review/SKILL.md"
expect_failure "project-review owner contract" "$fixture" "documentation-owner contract"

fixture="$WORK/project-review-contradiction"; make_fixture "$fixture"
printf '\n`AGENTS.md` is the source of truth for the HTTP API.\n' >> \
  "$fixture/.agents/skills/project-review/SKILL.md"
expect_failure "compact AGENTS owner contradiction" "$fixture" \
  "assigns a deep technical catalog to compact AGENTS.md"

fixture="$WORK/flash-production-authority"; make_fixture "$fixture"
perl -0pi -e 's#scripts/ota-signing-public-key\.sha256#scripts/unreviewed-flash-key.sha256#g' \
  "$fixture/.agents/skills/flash-esp32/SKILL.md"
expect_failure "flash production authority" "$fixture" \
  "production-authority verification contract before flash"

fixture="$WORK/flash-preview-head-name"; make_fixture "$fixture"
perl -0pi -e 's/EXPECTED_ART="tesla-key-esp32-pr\$\{PR\}-\$\{EXPECTED_SHA\}"/EXPECTED_ART="legacy-preview-name"/' \
  "$fixture/.agents/skills/flash-esp32/SKILL.md"
expect_failure "flash preview full-head artifact" "$fixture" \
  "signed-preview consumer must bind artifact name to PR/full head SHA and version to metadata"

fixture="$WORK/flash-preview-leading-zero"; make_fixture "$fixture"
perl -0pi -e 's/\Q(0|[1-9][0-9]*)\E/[0-9]+/' \
  "$fixture/.agents/skills/flash-esp32/SKILL.md"
expect_failure "flash preview canonical core" "$fixture" \
  "signed-preview consumer must bind artifact name to PR/full head SHA and version to metadata"

fixture="$WORK/flash-preview-capture"; make_fixture "$fixture"
perl -0pi -e 's/BASH_REMATCH\[4\]/BASH_REMATCH[3]/' \
  "$fixture/.agents/skills/flash-esp32/SKILL.md"
expect_failure "flash preview PR capture" "$fixture" \
  "signed-preview consumer must bind artifact name to PR/full head SHA and version to metadata"

fixture="$WORK/ship-production-authority"; make_fixture "$fixture"
perl -0pi -e 's#scripts/ota-signing-public-key\.sha256#scripts/unreviewed-ship-key.sha256#g' \
  "$fixture/.agents/skills/ship/SKILL.md"
expect_failure "ship production authority" "$fixture" \
  "production-authority verification contract before flash"

fixture="$WORK/ship-usb-only-verification"; make_fixture "$fixture"
perl -0pi -e 's/^(python3 scripts\/check-firmware-artifacts\.py[^\n]+\n)//m or die "missing verifier"; my $verify=$1; s/^(APP_INFO=)/$verify$1/m or die "missing USB branch";' \
  "$fixture/.agents/skills/ship/SKILL.md"
expect_failure "ship OTA cannot skip consumer verification" "$fixture" \
  "verify the selected app in the common block before USB or OTA delivery"

fixture="$WORK/ship-main-artifact-head"; make_fixture "$fixture"
perl -0pi -e 's/tesla-key-esp32-\$VERSION-\$RUN_SHA/tesla-key-esp32-\$VERSION/' \
  "$fixture/.agents/skills/ship/SKILL.md"
expect_failure "ship main artifact full SHA" "$fixture" \
  "main artifact consumer must bind full run SHA and derive version from metadata"

fixture="$WORK/ship-main-artifact-leading-zero"; make_fixture "$fixture"
perl -0pi -e 's/\Q(0|[1-9][0-9]*)\E/[0-9]+/' \
  "$fixture/.agents/skills/ship/SKILL.md"
expect_failure "ship main artifact canonical core" "$fixture" \
  "main artifact consumer must bind full run SHA and derive version from metadata"

fixture="$WORK/ship-main-artifact-version-length"; make_fixture "$fixture"
perl -0pi -e 's/<= 31/<= 63/' "$fixture/.agents/skills/ship/SKILL.md"
expect_failure "ship main artifact version length" "$fixture" \
  "main artifact consumer must bind full run SHA and derive version from metadata"

fixture="$WORK/ota-release-stable-tag"; make_fixture "$fixture"
perl -0pi -e 's/(\[\[ "\$RELEASE_TAG" =~ [^\n]+)\$ \]\]/$1(-[0-9A-Za-z.-]+)?\$ ]]/g' \
  "$fixture/.agents/skills/ota-release-verify/SKILL.md"
expect_failure "OTA verifier stable Release" "$fixture" \
  "canonical <=31-byte stable Release tag"

fixture="$WORK/usb-release-stable-tag"; make_fixture "$fixture"
perl -0pi -e 's/(\[\[ "\$RELEASE_TAG" =~ [^\n]+)\$ \]\]/$1(-[0-9A-Za-z.-]+)?\$ ]]/' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "USB recovery stable Release" "$fixture" \
  "Release selection must be canonical, stable and <=31 bytes"

fixture="$WORK/usb-production-authority"; make_fixture "$fixture"
perl -0pi -e 's#scripts/ota-signing-public-key\.sha256#scripts/unreviewed-recovery-key.sha256#g' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery production authority" "$fixture" \
  "production-authority verification contract before flash"

fixture="$WORK/usb-main-artifact-head"; make_fixture "$fixture"
perl -0pi -e 's/SIGNED_ART="tesla-key-esp32-\$VERSION-\$SOURCE_SHA"/SIGNED_ART="tesla-key-esp32-\$VERSION"/' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery main artifact full SHA" "$fixture" \
  "main artifact consumer must bind full run SHA and derive version from metadata"

fixture="$WORK/usb-main-artifact-version"; make_fixture "$fixture"
perl -0pi -e 's/VERSION=\$\(sed -n '\''s\/\^display_version=\/\/p'\'' "\$META"\)/VERSION="\${ART#tesla-key-esp32-}"/' \
  "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery main artifact metadata version" "$fixture" \
  "main artifact consumer must bind full run SHA and derive version from metadata"

fixture="$WORK/device-diag-owner"; make_fixture "$fixture"
perl -0pi -e 's/\[`docs\/ARCHITECTURE\.md`\]\(\.\.\/\.\.\/\.\.\/docs\/ARCHITECTURE\.md\) owns pairing lifecycle and invalidation\./`AGENTS.md` owns pairing lifecycle and invalidation./' \
  "$fixture/.agents/skills/device-diag/SKILL.md"
expect_failure "device-diag owner contract" "$fixture" "documentation-owner contract"

fixture="$WORK/vehicle-audit-owner"; make_fixture "$fixture"
perl -0pi -e 's/\[`docs\/API\.md`\]\(\.\.\/\.\.\/\.\.\/docs\/API\.md\) owns the HTTP command catalog\./`AGENTS.md` owns the HTTP command catalog./' \
  "$fixture/.agents/skills/vehicle-command-audit/SKILL.md"
expect_failure "vehicle audit owner contract" "$fixture" "documentation-owner contract"

fixture="$WORK/feature-template-path"; make_fixture "$fixture"
perl -0pi -e 's/\.github\/PULL_REQUEST_TEMPLATE\.md/.github\/MISSING_TEMPLATE.md/g' \
  "$fixture/.agents/skills/feature-docs/SKILL.md"
expect_failure "feature-docs PR template path" "$fixture" "omits a relevance-scope path"

fixture="$WORK/skill-audit-release-path"; make_fixture "$fixture"
perl -0pi -e 's/scripts\/release-relevance\.sh/scripts\/release-relevance-missing.sh/' \
  "$fixture/.agents/skills/skill-audit/SKILL.md"
expect_failure "skill-audit release relevance path" "$fixture" "omits a relevance-scope path"

fixture="$WORK/project-review-baseline-pin"; make_fixture "$fixture"
perl -0pi -e 's/Step 0 — pin the baseline/Step 0 — unpinned baseline/' \
  "$fixture/.agents/skills/project-review/SKILL.md"
expect_failure "project-review baseline pin contract" "$fixture" "missing baseline pinning contract"

fixture="$WORK/skill-audit-baseline-pin"; make_fixture "$fixture"
perl -0pi -e 's/Step 0 — pin the baseline/Step 0 — unpinned baseline/' \
  "$fixture/.agents/skills/skill-audit/SKILL.md"
expect_failure "skill-audit baseline pin contract" "$fixture" "missing baseline pinning contract"

fixture="$WORK/safety"; make_fixture "$fixture"
python3 - "$fixture/tools/agent-config/safety-invariants.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
value = json.loads(path.read_text())
value["invariants"].append({"id": "missing-canary", "pattern": "NEVER_PRESENT_CANARY"})
path.write_text(json.dumps(value, indent=2) + "\n")
PY
expect_failure "missing safety invariant" "$fixture" "missing-canary"

# Each bound of the AGENTS.md $ci-heal exception is load-bearing: dropping one broadens it.
fixture="$WORK/ci-heal-exception-any-caller"; make_fixture "$fixture"
perl -0pi -e "s/\\(not an agent's or another/(an agent's or another/" "$fixture/AGENTS.md"
expect_failure "ci-heal exception without the own-invocation bound" "$fixture" "ci-heal-exception-bounded"

fixture="$WORK/ci-heal-exception-review"; make_fixture "$fixture"
perl -0pi -e 's/never authorizes a commit or a review;/never authorizes a commit;/' "$fixture/AGENTS.md"
expect_failure "ci-heal exception without the review bound" "$fixture" "ci-heal-exception-bounded"

fixture="$WORK/ci-heal-exception-merge"; make_fixture "$fixture"
perl -0pi -e 's/a merge still needs the user/a merge needs the user/' "$fixture/AGENTS.md"
expect_failure "ci-heal exception without the merge bound" "$fixture" "ci-heal-exception-bounded"

fixture="$WORK/multi-target-publication-dag"; make_fixture "$fixture"
perl -0pi -e 's/Protected publish requires both joins and both host jobs to succeed/Protected publish requires only the producer join/' \
  "$fixture/.agents/agents/multi_target_build_reviewer.md"
expect_failure "multi-target publication DAG" "$fixture" \
  "multi-target reviewer is missing the independent-rebuild/publication DAG contract"

fixture="$WORK/multi-target-independent-legs"; make_fixture "$fixture"
perl -0pi -e 's/Independent-rebuild joins prepare and every\s+independent target leg/Independent-rebuild joins prepare/' \
  "$fixture/.agents/agents/multi_target_build_reviewer.md"
expect_failure "multi-target independent-leg dependency" "$fixture" \
  "multi-target reviewer is missing the independent-rebuild/publication DAG contract"

fixture="$WORK/multi-target-independent-prepare"; make_fixture "$fixture"
perl -0pi -e 's/using the same release version/using a separate release version/' \
  "$fixture/.agents/agents/multi_target_build_reviewer.md"
expect_failure "multi-target prepared-version dependency" "$fixture" \
  "multi-target reviewer is missing the independent-rebuild/publication DAG contract"

fixture="$WORK/multi-target-pre-key-compare"; make_fixture "$fixture"
perl -0pi -e 's/exact-source inventories and bytes before key use/exact-source inventories and bytes after key use/' \
  "$fixture/.agents/agents/multi_target_build_reviewer.md"
expect_failure "multi-target pre-key byte comparison" "$fixture" \
  "multi-target reviewer is missing the independent-rebuild/publication DAG contract"

fixture="$WORK/multi-target-host-gate"; make_fixture "$fixture"
perl -0pi -e 's/and both host jobs to succeed/to succeed/' \
  "$fixture/.agents/agents/multi_target_build_reviewer.md"
expect_failure "multi-target host-gate dependency" "$fixture" \
  "multi-target reviewer is missing the independent-rebuild/publication DAG contract"

fixture="$WORK/multi-target-skipped-build"; make_fixture "$fixture"
perl -0pi -e 's/build joins prepare and the producer matrix/build joins prepare only/' \
  "$fixture/.agents/agents/multi_target_build_reviewer.md"
expect_failure "multi-target fail-closed build join" "$fixture" \
  "multi-target reviewer is missing the independent-rebuild/publication DAG contract"

fixture="$WORK/multi-target-host-gate-concurrency"; make_fixture "$fixture"
perl -0pi -e 's/prepare classifies publication relevance/prepare does nothing/' \
  "$fixture/.agents/agents/multi_target_build_reviewer.md"
expect_failure "multi-target host-gate concurrency" "$fixture" \
  "multi-target reviewer is missing the independent-rebuild/publication DAG contract"

fixture="$WORK/stale-pin"; make_fixture "$fixture"
perl -0pi -e 's/version: "v6.4.0"/version: "v6.3.0"/' "$fixture/main/idf_component.yml"
expect_failure "stale pin assertion" "$fixture" \
  "pin assertion does not match idf_component.yml pin"

echo "== hook configuration =="

fixture="$WORK/antigravity-hook-description"; make_fixture "$fixture"
python3 - "$fixture/.agents/hooks.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
value = json.loads(path.read_text())
value["description"] = "invalid top-level description"
path.write_text(json.dumps(value, indent=2) + "\n")
PY
expect_failure "Antigravity description residue" "$fixture" ".agents/hooks.json must contain only"

fixture="$WORK/antigravity-hook-matcher"; make_fixture "$fixture"
python3 - "$fixture/.agents/hooks.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
value = json.loads(path.read_text())
value["pre-tool-guards"]["PreToolUse"][0]["matcher"] = value["pre-tool-guards"]["PreToolUse"][0]["matcher"].removeprefix("^")
path.write_text(json.dumps(value, indent=2) + "\n")
PY
expect_failure "Antigravity unanchored blocking matcher" "$fixture" "Antigravity pre-tool guard matcher drifted"

fixture="$WORK/antigravity-hook-async"; make_fixture "$fixture"
python3 - "$fixture/.agents/hooks.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
value = json.loads(path.read_text())
value["pre-tool-guards"]["PreToolUse"][0]["hooks"][0]["async"] = True
path.write_text(json.dumps(value, indent=2) + "\n")
PY
expect_failure "Antigravity async blocking hook" "$fixture" "must not be async"

fixture="$WORK/antigravity-hook-status-message"; make_fixture "$fixture"
python3 - "$fixture/.agents/hooks.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
value = json.loads(path.read_text())
value["pre-tool-guards"]["PreToolUse"][0]["hooks"][0]["statusMessage"] = "legacy"
path.write_text(json.dumps(value, indent=2) + "\n")
PY
expect_failure "Antigravity non-spec statusMessage field" "$fixture" "command keys drifted"

echo
python3 "$ROOT/test/test_agent_hooks_setup.py"
python3 "$ROOT/test/test_deploy_target.py"
python3 "$ROOT/test/test_ship_ota_probation.py"
echo "agent-config selftest: all $passes mutation canaries caught"
