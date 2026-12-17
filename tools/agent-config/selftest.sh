#!/usr/bin/env bash
# Mutation canaries for the canonical project-agent configuration, workflow scripts, and hook core.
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
  mkdir -p "$dest/.agents" "$dest/.github" "$dest/docs" "$dest/tools" "$dest/main" "$dest/scripts"
  cp "$ROOT/AGENTS.md" "$dest/AGENTS.md"
  cp "$ROOT/.github/PULL_REQUEST_TEMPLATE.md" "$dest/.github/PULL_REQUEST_TEMPLATE.md"
  cp "$ROOT/.agents/hooks.json" "$dest/.agents/hooks.json"
  cp -R "$ROOT/.agents/agents" "$dest/.agents/agents"
  cp -R "$ROOT/.agents/rules" "$dest/.agents/rules"
  cp -R "$ROOT/.agents/skills" "$dest/.agents/skills"
  cp "$ROOT/docs/FEATURES.md" "$dest/docs/FEATURES.md"
  cp -R "$ROOT/tools/agent-config" "$dest/tools/agent-config"
  cp -R "$ROOT/tools/agent-hooks" "$dest/tools/agent-hooks"
  cp "$ROOT/main/idf_component.yml" "$dest/main/idf_component.yml"
  cp "$ROOT/scripts/ship-deliver.sh" "$ROOT/scripts/usb-recovery.sh" \
     "$ROOT/scripts/ota-release-verify.sh" "$ROOT/scripts/flash-esp32.sh" "$dest/scripts/"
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

for retired_pair in \
  "claude-residue|.claude|dir|.claude metadata must remain retired" \
  "codex-residue|.codex|dir|.codex metadata must remain retired" \
  "subagents-json|.agents/subagents.json|file|.agents/subagents.json must remain retired" \
  "mcp-json|.mcp.json|file|.mcp.json must remain retired"
do
  IFS='|' read -r label rel kind needle <<< "$retired_pair"
  fixture="$WORK/$label"; make_fixture "$fixture"
  if [ "$kind" = dir ]; then mkdir "$fixture/$rel"; else printf '{}' > "$fixture/$rel"; fi
  expect_failure "retired $rel" "$fixture" "$needle"
done

fixture="$WORK/budget"; make_fixture "$fixture"
set +e
output="$(AGENT_CONFIG_ROOT="$fixture" AGENT_INSTRUCTIONS_BUDGET_BYTES=1 \
  node "$ROOT/tools/agent-config/check.mjs" 2>&1)"; rc=$?
set -e
[ "$rc" -ne 0 ] && printf '%s' "$output" | grep -qF "over the 1-byte budget" \
  || fail "AGENTS budget mutation was not caught"
echo "  PASS  AGENTS budget"
passes=$((passes + 1))

echo "== reviewers, skills, workflow scripts, and safety invariants =="
fixture="$WORK/reviewer-frontmatter"; make_fixture "$fixture"
perl -0pi -e 's/^mainAgent:/invalid_key: x\nmainAgent:/m' "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "invalid reviewer frontmatter" "$fixture" "frontmatter keys drifted"

fixture="$WORK/reviewer-exec-policy"; make_fixture "$fixture"
perl -0pi -e 's/commandExecutionPolicy: "off"/commandExecutionPolicy: "on"/' "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "reviewer execution policy drift" "$fixture" "commandExecutionPolicy must be off"

fixture="$WORK/reviewer-mcp-inherit"; make_fixture "$fixture"
perl -0pi -e 's/inheritMcp: false/inheritMcp: true/' "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "reviewer MCP inheritance drift" "$fixture" "must disable MCP inheritance"

fixture="$WORK/reviewer-tools"; make_fixture "$fixture"
perl -0pi -e 's/tools: \[read_file\]/tools: [run_command]/' "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "writable reviewer tools" "$fixture" "tools must remain read-only"

fixture="$WORK/reviewer-missing"; make_fixture "$fixture"
rm "$fixture/.agents/agents/heap_safety_reviewer.md"
expect_failure "missing reviewer" "$fixture" "canonical reviewer inventory differs from .agents/agents"

fixture="$WORK/skill-name"; make_fixture "$fixture"
perl -0pi -e 's/^name: add-logic-test$/name: wrong-canary/m' "$fixture/.agents/skills/add-logic-test/SKILL.md"
expect_failure "skill name mismatch" "$fixture" "frontmatter name mismatch"

fixture="$WORK/skill-frontmatter"; make_fixture "$fixture"
perl -0pi -e 's/^description:/model: canary\ndescription:/m' "$fixture/.agents/skills/add-logic-test/SKILL.md"
expect_failure "skill frontmatter" "$fixture" "frontmatter keys must be exactly"

fixture="$WORK/unreviewed-skill"; make_fixture "$fixture"
mkdir "$fixture/.agents/skills/unreviewed"
printf '%s\n' '---' 'name: unreviewed' 'description: Canary.' '---' 'no self id' > "$fixture/.agents/skills/unreviewed/SKILL.md"
expect_failure "skill missing self id" "$fixture" "must identify itself as \$unreviewed"

fixture="$WORK/pr-hygiene-ranges"; make_fixture "$fixture"
perl -0pi -e 's/192\.0\.2\.0\/24/192.168.0.0\/16/' "$fixture/.agents/skills/pr-hygiene/SKILL.md"
expect_failure "pr-hygiene documentation ranges" "$fixture" "privacy/language gate contract"

fixture="$WORK/ship-hygiene-gate"; make_fixture "$fixture"
perl -0pi -e 's/\$pr-hygiene clean — content gate/\$project-review clean — content gate/' "$fixture/.agents/skills/ship/SKILL.md"
expect_failure "ship pr-hygiene merge gate" "$fixture" "ship is missing a merge-gate contract"

fixture="$WORK/usb-live-boundary"; make_fixture "$fixture"
perl -0pi -e 's/USB-write approval does not authorize live verification/USB write also authorizes live verification/g' "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery live boundary" "$fixture" "exact live-verification contract"

fixture="$WORK/usb-contradiction"; make_fixture "$fixture"
printf '\nLive verification needs no separate approval.\n' >> "$fixture/.agents/skills/usb-recovery/SKILL.md"
expect_failure "usb recovery contradiction" "$fixture" "contradicts the live-verification contract"

fixture="$WORK/project-review-owner"; make_fixture "$fixture"
perl -0pi -e 's/\[`docs\/API\.md`\]\(\.\.\/\.\.\/\.\.\/docs\/API\.md\) owns HTTP API, commands, and MQTT topics\./`AGENTS.md` owns hardware, HTTP API, and commands./' "$fixture/.agents/skills/project-review/SKILL.md"
expect_failure "project-review owner contract" "$fixture" "documentation-owner contract"

fixture="$WORK/ship-script-pin"; make_fixture "$fixture"
perl -0pi -e 's#scripts/ota-signing-public-key\.sha256#scripts/unreviewed-key.sha256#g' "$fixture/scripts/ship-deliver.sh"
expect_failure "ship script production pin" "$fixture" "missing workflow safety contract"

fixture="$WORK/usb-script-pin"; make_fixture "$fixture"
perl -0pi -e 's#scripts/ota-signing-public-key\.sha256#scripts/unreviewed-key.sha256#g' "$fixture/scripts/usb-recovery.sh"
expect_failure "usb-recovery script production pin" "$fixture" "missing workflow safety contract"

fixture="$WORK/flash-script-pin"; make_fixture "$fixture"
perl -0pi -e 's#scripts/ota-signing-public-key\.sha256#scripts/unreviewed-key.sha256#g' "$fixture/scripts/flash-esp32.sh"
expect_failure "flash-esp32 script production pin" "$fixture" "missing workflow safety contract"

fixture="$WORK/ota-verify-script-pin"; make_fixture "$fixture"
perl -0pi -e 's#scripts/ota-signing-public-key\.sha256#scripts/unreviewed-key.sha256#g' "$fixture/scripts/ota-release-verify.sh"
expect_failure "ota-release-verify script production pin" "$fixture" "missing workflow safety contract"

fixture="$WORK/safety"; make_fixture "$fixture"
python3 - "$fixture/tools/agent-config/safety-invariants.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
value = json.loads(path.read_text())
value["invariants"].append({"id": "missing-canary", "pattern": "NEVER_PRESENT_CANARY"})
path.write_text(json.dumps(value, indent=2) + "\n")
PY
expect_failure "missing safety invariant" "$fixture" "missing-canary"

fixture="$WORK/ci-heal-bound"; make_fixture "$fixture"
perl -0pi -e "s/\\(not an agent's or another/(an agent's or another/" "$fixture/AGENTS.md"
expect_failure "ci-heal exception bound" "$fixture" "ci-heal-exception-bounded"

fixture="$WORK/stale-pin"; make_fixture "$fixture"
perl -0pi -e 's/version: "v6.4.0"/version: "v6.3.0"/' "$fixture/main/idf_component.yml"
expect_failure "stale pin assertion" "$fixture" "pin assertion does not match idf_component.yml pin"

echo "== hook configuration =="
fixture="$WORK/antigravity-hook-description"; make_fixture "$fixture"
python3 - "$fixture/.agents/hooks.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
value = json.loads(path.read_text())
value["description"] = "invalid"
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

fixture="$WORK/rule-trigger"; make_fixture "$fixture"
perl -0pi -e 's/^trigger: glob$/trigger: invalid_mode/m' "$fixture/.agents/rules/ble-tesla-protocol.md"
expect_failure "rule trigger drift" "$fixture" "has invalid trigger"

fixture="$WORK/rule-missing-globs"; make_fixture "$fixture"
perl -0pi -e 's/^globs:.*\n//m' "$fixture/.agents/rules/firmware-size-budget.md"
expect_failure "glob rule missing globs" "$fixture" "frontmatter keys must be trigger, globs, and description"

fixture="$WORK/antigravity-hook-async"; make_fixture "$fixture"
python3 - "$fixture/.agents/hooks.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
value = json.loads(path.read_text())
value["pre-tool-guards"]["PreToolUse"][0]["hooks"][0]["async"] = True
path.write_text(json.dumps(value, indent=2) + "\n")
PY
expect_failure "Antigravity async blocking hook" "$fixture" "must not be async"

echo
python3 "$ROOT/test/test_agent_hooks_setup.py"
python3 "$ROOT/test/test_deploy_target.py"
python3 "$ROOT/test/test_ship_ota_probation.py"
python3 "$ROOT/test/test_bootloader_preflight.py"
echo "agent-config selftest: all $passes mutation canaries caught"
