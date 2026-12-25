#!/usr/bin/env python3
"""Exercise unified Antigravity pre-tool hook payloads and fail-closed results without executing a tool."""
import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/agent-hooks"))
import agent_hook as HOOK  # noqa: E402

checks = 0


def run_pre_tool(payload):
    global checks
    raw = payload if isinstance(payload, str) else json.dumps(payload)
    p = subprocess.run([sys.executable, str(ROOT / "tools/agent-hooks/agent_hook.py"), "pre-tool"],
                       input=raw, text=True, capture_output=True, check=True, timeout=30)
    checks += 1
    return json.loads(p.stdout)


def ag_tool(name, args, cwd=ROOT):
    return {"conversationId": "fixture", "workspacePaths": [str(cwd)],
            "toolCall": {"name": name, "args": args}}


def allowed(value):
    return value == {"decision": "allow"}


def denied(value):
    return value.get("decision") == "deny"


assert allowed(run_pre_tool(ag_tool("run_command", {"CommandLine": "git status --short", "Cwd": str(ROOT)})))

# Real native publication guards must bind the execution Git root, even when a
# foreign repository is physically nested below the approved checkout. No tool runs.
with tempfile.TemporaryDirectory(prefix="agent-source-canary-", dir=ROOT) as directory:
    fixture = Path(directory)
    ordinary = fixture / "ordinary"
    ordinary.mkdir()
    nested = fixture / "independent-repo"
    nested.mkdir()
    subprocess.run(["git", "init", "-q", str(nested)], check=True, capture_output=True)
    # This synthetic commit must also work when the operator signs their own commits by default.
    subprocess.run(["git", "-C", str(nested), "-c", "user.name=Fixture", "-c",
                    "user.email=fixture@example.invalid", "-c", "core.hooksPath=/dev/null",
                    "-c", "commit.gpgsign=false", "commit", "--no-gpg-sign", "--quiet", "--allow-empty",
                    "-m", "Independent nested repository fixture"], check=True, capture_output=True)
    subprocess.run(["git", "-C", str(nested), "remote", "add", "origin",
                    "https://github.com/example/unreviewed.git"], check=True, capture_output=True)
    head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    nested_head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=nested, text=True).strip()
    assert head != nested_head
    body = fixture / "body.md"
    body.write_text(f"- [x] $skill-audit clean — PR create/push gate @ {head}\n"
                    f"- [x] $pr-hygiene clean — content gate @ {head}\n")
    command = f"gh pr create --body-file {body}"
    assert allowed(run_pre_tool(ag_tool("run_command", {"CommandLine": command, "Cwd": str(ordinary)})))
    assert allowed(run_pre_tool(ag_tool("run_command", {
        "CommandLine": f'gh pr create --body-file {body} --title "chore(agent): retire Codex"',
        "Cwd": str(ordinary),
    })))
    assert allowed(run_pre_tool(ag_tool("run_command", {
        "CommandLine": f"gh pr create --body-file {body} --title 'feat(ble): a & b | (c)'",
        "Cwd": str(ordinary),
    })))
    assert denied(run_pre_tool(ag_tool("run_command", {
        "CommandLine": f'gh pr create --body-file {body} --title "chore(agent): $(whoami)"',
        "Cwd": str(ordinary),
    })))
    assert denied(run_pre_tool(ag_tool("run_command", {
        "CommandLine": f'gh pr create --body-file {body} --title "chore(agent): ok" && git push',
        "Cwd": str(ordinary),
    })))
    assert allowed(run_pre_tool(ag_tool("run_command", {
        "CommandLine": f'gh pr create --title "chore(agent): ok" --body-file {body}',
        "Cwd": str(ordinary),
    })))
    for bad_create in (
        f'gh pr create --title "chore(agent): ok" --fill',
        f'gh pr create --body-file {body} --web',
        f'gh pr create --body-file {body} --body "extra"',
    ):
        bad_res = run_pre_tool(ag_tool("run_command", {"CommandLine": bad_create, "Cwd": str(ordinary)}))
        assert denied(bad_res) and "gh pr create needs one literal --body/--body-file source." in bad_res.get("reason", ""), bad_create
    missing_hygiene = fixture / "missing_hygiene.md"
    missing_hygiene.write_text(f"- [x] $skill-audit clean — PR create/push gate @ {head}\n")
    no_hygiene_res = run_pre_tool(ag_tool("run_command", {
        "CommandLine": f'gh pr create --body-file {missing_hygiene} --title "chore(agent): ok"',
        "Cwd": str(ordinary),
    }))
    assert denied(no_hygiene_res) and f"$pr-hygiene record for {head}." in no_hygiene_res.get("reason", "")
    for blocked_cmd in [
        f'true && \'gh\' pr create --body-file {body} --title "chore(agent): x"',
        'true && \'git\' push origin main -o "a(b)"',
        'true && gh pr new --body "a(b)"',
        f'gh pr create --body-file {body} --title "chore(agent): x" -dR owner/foreign',
        f'gh pr create --body-file {body} --title "chore(agent): x" -dH other-branch',
        f'gh pr create --body-file {body} --title "chore(agent): x" -dF {missing_hygiene}',
        f'gh pr create --body-file {body} --title "chore(agent): x" -db unreviewed',
    ]:
        assert denied(run_pre_tool(ag_tool("run_command", {"CommandLine": blocked_cmd, "Cwd": str(ordinary)}))), blocked_cmd
    assert denied(run_pre_tool(ag_tool("run_command", {"CommandLine": command, "Cwd": str(nested)})))
    subprocess.run(["git", "-C", str(nested), "config", "core.worktree", str(ROOT)],
                   check=True, capture_output=True)
    aliased_top = subprocess.check_output(["git", "rev-parse", "--show-toplevel"],
                                          cwd=nested, text=True).strip()
    assert aliased_top == str(ROOT)
    assert denied(run_pre_tool(ag_tool("run_command", {"CommandLine": command, "Cwd": str(nested)})))

# Literal jq/search syntax must remain data through both guards. These
# payloads are inspected only; no GitHub, device, partition or shell command runs.
literal_reads = [
    "gh api --method GET repos/0Bu/tesla-key-esp32 --jq '{private,allow_auto_merge}'",
    "gh run view 40698697009 --json status,conclusion,jobs --jq '{status,conclusion,jobs:[.jobs[]|{name,status,conclusion,startedAt,completedAt}]}'",
    r"rg --no-config -n 'otaCheck|ota/check|set_time|vehicle_data|setInterval|fetch\(|query.*pr|URLSearchParams|ota-channel' main/www/app.js",
    "rg --no-config -n 'check-partition-contract|partition.*protected|PR policy could|require-pr' tools/agent-hooks/agent_hook.py",
    "rg --no-config -n 'partition|def .*table|md5|argparse' scripts/check-firmware-artifacts.py scripts/check-bootloader-compat.py scripts/ci-build-verify.sh",
    "rg --no-config -n 'first\nquery.*pr|sh < input' docs/DEVELOPMENT.md",
    r'rg --no-config -n "literal\|text\{x\}" main/www/app.js',
    "rg --no-config -n '$RG_ARGS|sh < input' scripts/ci-build-verify.sh",
]
validator = "python3 -I -S scripts/check-partition-contract.py --csv partitions.csv"
# The hook checks file ownership; the validator separately checks table bytes.
for command in [*literal_reads, validator, validator + " --binary partitions.csv"]:
    assert allowed(run_pre_tool(ag_tool("run_command", {"CommandLine": command, "Cwd": str(ROOT)}))), command

for command in [
    "gh api --method GET repos/0Bu/tesla-key-esp32/pulls/1/merge --method PUT",
    validator.replace(" -I -S", ""),
    validator + " --self-test",
    validator + " --csv partitions.csv",
    validator + " --binary a.bin --binary b.bin",
    validator + " --unknown value",
    validator.replace("--csv partitions.csv", "--csv other.csv --binary partitions.csv"),
    validator.replace("scripts/check-", "./scripts/check-"),
    validator.replace("python3 ", "python3 -c "),
    validator.replace("python3 ", "env python3 "),
    validator + " > output.txt",
    validator + " && true",
    validator + " | cat",
    validator + ' --binary "${TABLE}"',
    validator + ' --binary "$(echo table.bin)"',
    validator + " --binary ota_signing_key.pem",
    literal_reads[0] + "; git push origin main",
    literal_reads[1] + " && gh pr merge 1 --admin",
    'gh pr create --body-file "${BODY_FILE}"',
    'git push origin "${BRANCH}"',
    'rg -n "$(gh pr merge 1 --admin)" main/www/app.js',
]:
    value = run_pre_tool(ag_tool("run_command", {"CommandLine": command, "Cwd": str(ROOT)}))
    assert value and denied(value), command

for args in [
    {"CommandLine": validator, "Cwd": "/tmp"},
    {"CommandLine": validator, "Cwd": str(ROOT), "cwd": "/tmp"},
    {"CommandLine": validator, "Cwd": 7},
]:
    assert denied(run_pre_tool(ag_tool("run_command", args))), args

# Exercise validator identity independently of filename, without modifying the
# repository's validator or executing any copy of it.
with tempfile.TemporaryDirectory(prefix="partition-validator-canary-") as directory:
    fixture_root = Path(directory).resolve()
    fixture_script = fixture_root / "scripts/check-partition-contract.py"
    fixture_script.parent.mkdir()
    fixture_csv = fixture_root / "partitions.csv"
    fixture_csv.write_bytes((ROOT / "partitions.csv").read_bytes())
    fixture_script.write_bytes((ROOT / "scripts/check-partition-contract.py").read_bytes())
    assert HOOK.canonical_partition_read(validator, fixture_root, fixture_root)
    fixture_script.write_text('print("replacement")\n')
    assert not HOOK.canonical_partition_read(validator, fixture_root, fixture_root)
    fixture_script.unlink()
    fixture_script.symlink_to(ROOT / "scripts/check-partition-contract.py")
    assert not HOOK.canonical_partition_read(validator, fixture_root, fixture_root)
    fixture_script.unlink()
    assert not HOOK.canonical_partition_read(validator, fixture_root, fixture_root)
    checks += 4

assert denied(run_pre_tool(ag_tool("run_command", {"CommandLine": "printenv", "Cwd": str(ROOT)})))
assert denied(run_pre_tool(ag_tool("apply_patch", {"command": "*** Begin Patch\n*** Update File: partitions.csv\n@@\n-old\n+new\n*** End Patch"})))
assert denied(run_pre_tool(ag_tool("run_command", {"CommandLine": "gh --repo github.com/0Bu/tesla-key-esp32 pr merge 1 --admin", "Cwd": str(ROOT)})))
assert denied(run_pre_tool({"toolCall": {"name": "run_command"}}))
assert denied(run_pre_tool("{bad"))
assert denied(run_pre_tool(ag_tool("Unknown", {})))
sentinel = "UNTRUSTED_VALUE_MUST_NOT_BE_LOGGED"
value = run_pre_tool(ag_tool("view_file", {"AbsolutePath": f"/tmp/{sentinel}/ota_signing_key.pem"}))
assert denied(value) and sentinel not in json.dumps(value)
read_file_secret = run_pre_tool(ag_tool("read_file", {"Path": f"/tmp/{sentinel}/ota_signing_key.pem"}))
assert denied(read_file_secret) and sentinel not in json.dumps(read_file_secret)
assert allowed(run_pre_tool(ag_tool("read_file", {"Path": "docs/SECURITY.md"})))
assert denied(run_pre_tool(ag_tool("edit_file", {"Path": "partitions.csv", "Target": "old", "Replacement": "new"})))
assert denied(run_pre_tool(ag_tool("edit_file", {"Path": "sdkconfig.defaults", "Target": "CONFIG_X=y", "Replacement": "-Os"})))
assert allowed(run_pre_tool(ag_tool("edit_file", {"Path": "docs/README.md", "Target": "a", "Replacement": "b"})))
assert denied(run_pre_tool(ag_tool("write_file", {"Path": "partitions.csv", "Content": "nvs,data,nvs,0x9000,0x6000,"})))
assert denied(run_pre_tool(ag_tool("write_file", {"Path": "main/www/app.js", "Content": "eval(x)"})))
assert allowed(run_pre_tool(ag_tool("write_file", {"Path": "main/www/app.js", "Content": "revalidate(x)"})))
assert denied(run_pre_tool(ag_tool("multi_replace_file_content", {"TargetFile": "partitions.csv", "ReplacementChunks": [{"ReplacementContent": "x"}]})))
assert denied(run_pre_tool(ag_tool("multi_replace_file_content", {"TargetFile": "sdkconfig.defaults", "ReplacementChunks": [{"ReplacementContent": "CONFIG_COMPILER_OPTIMIZATION_SIZE=y"}]})))
assert denied(run_pre_tool(ag_tool("multi_replace_file_content", {"TargetFile": "managed_components/foo/a.c", "ReplacementChunks": [{"ReplacementContent": "x"}]})))
assert allowed(run_pre_tool(ag_tool("multi_replace_file_content", {"TargetFile": "docs/README.md", "ReplacementChunks": [{"ReplacementContent": "ok"}]})))

# GitHub MCP routing (legacy mcp__* and Antigravity call_mcp_tool), oversized payload, and redaction checks.
assert allowed(run_pre_tool(ag_tool("mcp__github__get_issue", {"issue_number": 1})))
assert denied(run_pre_tool(ag_tool("mcp__github__merge_pull_request", {"pullNumber": 1})))
assert denied(run_pre_tool(ag_tool("mcp__corp_github__merge_pull_request", {"pullNumber": 1})))
assert allowed(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "github", "ToolName": "get_issue", "Arguments": {"issue_number": 1}})))
assert allowed(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "github", "ToolName": "get_merge_queue", "Arguments": {}})))
assert allowed(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "gsheets", "ToolName": "merge_cells", "Arguments": {}})))
assert allowed(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "chrome-devtools", "ToolName": "list_pages", "Arguments": {}})))
assert denied(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "github", "ToolName": "merge_pull_request", "Arguments": {"pullNumber": 1}})))
assert denied(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "gh-prod", "ToolName": "merge_pull_request", "Arguments": {"pullNumber": 1}})))
assert denied(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "gh-prod", "ToolName": "create_pull_request", "Arguments": {"title": "x"}})))
assert denied(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "gh-prod", "ToolName": "push_files", "Arguments": {"files": []}})))
assert denied(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "github", "ToolName": "create_pull_request", "Arguments": {"title": "x"}})))
assert denied(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "github", "ToolName": "push_files", "Arguments": {"files": []}})))
assert denied(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "github", "ToolName": "graphql", "Arguments": {"query": "mutation { mergePullRequest(input:{}) { clientMutationId } }"}})))
assert denied(run_pre_tool(ag_tool("call_mcp_tool", {"ServerName": "github"})))
# False-positive fixes, bypass closures, and run_workflow guard
for allowed_cmd in (
    "git log --grep env --oneline",
    "echo check env",
    "env -u FOO git status --short",
    r"rg '\.env' docs/",
    "git grep CONFIG_COMPILER_OPTIMIZATION_SIZE=y sdkconfig.defaults",
):
    assert allowed(run_pre_tool(ag_tool("run_command", {"CommandLine": allowed_cmd, "Cwd": str(ROOT)}))), allowed_cmd
for blocked_cmd in (
    "git diff --output=partitions.csv HEAD~1",
    "git show --output partitions.csv HEAD",
    "(env)",
    "(printenv)",
    "echo -Os >> sdkconfig.defaults",
):
    assert denied(run_pre_tool(ag_tool("run_command", {"CommandLine": blocked_cmd, "Cwd": str(ROOT)}))), blocked_cmd
assert allowed(run_pre_tool(ag_tool("run_workflow", {"Script": "log('hello')"})))
assert denied(run_pre_tool(ag_tool("run_workflow", {"Script": "call_tool('run_command', CommandLine='cat .env')"})))
assert denied(run_pre_tool(ag_tool("run_workflow", {"Script": "call_tool('run_command', CommandLine='git push origin main')"})))
assert denied(run_pre_tool(ag_tool("run_workflow", {"Script": "query = 'mutation { enablePullRequestAutoMerge(input:{}) { clientMutationId } }'"})))
assert denied(run_pre_tool(ag_tool("run_workflow", {"ScriptPath": "/tmp/tesla_ota_signing_key.pem"})))
oversized = json.dumps(ag_tool("run_command", {"CommandLine": "x" * 1048577, "Cwd": str(ROOT)}))
assert denied(run_pre_tool(oversized))
redacted_pr = run_pre_tool(ag_tool("run_command", {"CommandLine": f"gh pr merge 1 --admin #{sentinel}", "Cwd": str(ROOT)}))
assert denied(redacted_pr) and sentinel not in json.dumps(redacted_pr)
repo_head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
redacted_repo = run_pre_tool(ag_tool("run_command", {
    "CommandLine": f'gh --repo "https://evil/{sentinel}" pr merge 1 --match-head-commit {repo_head} --squash',
    "Cwd": str(ROOT),
}))
assert denied(redacted_repo) and sentinel not in json.dumps(redacted_repo)

# A denied secret/partition call must never start the independent PR gate.
with patch.object(HOOK, "invoke_pr_gate", side_effect=AssertionError("PR gate started after safety denial")):
    captured = io.StringIO()
    with patch.object(sys, "stdin", io.StringIO(json.dumps(ag_tool("run_command", {"CommandLine": "printenv", "Cwd": str(ROOT)})))):
        with contextlib.redirect_stdout(captured):
            assert HOOK.run_pre_tool(HOOK.argparse.Namespace()) == 0
    assert denied(json.loads(captured.getvalue()))
    checks += 1

# Non-PR shell commands and non-GitHub MCP calls stay in-process without invoking require-pr-gates.sh.
with patch.object(HOOK, "invoke_pr_gate", side_effect=AssertionError("PR gate started on non-PR command")):
    for fast_payload in (
        ag_tool("run_command", {"CommandLine": "git status --short", "Cwd": str(ROOT)}),
        ag_tool("call_mcp_tool", {"ServerName": "gsheets", "ToolName": "merge_cells", "Arguments": {}}),
        ag_tool("call_mcp_tool", {"ServerName": "github", "ToolName": "get_merge_queue", "Arguments": {}}),
        ag_tool("run_workflow", {"Script": "log('fast')"}),
    ):
        captured = io.StringIO()
        with patch.object(sys, "stdin", io.StringIO(json.dumps(fast_payload))):
            with contextlib.redirect_stdout(captured):
                assert HOOK.run_pre_tool(HOOK.argparse.Namespace()) == 0
        assert allowed(json.loads(captured.getvalue()))
        checks += 1

# Even an unexpected exception in the unified hook must emit a blocking native result.
for target_attr, error, cmd in [
    ("guard_secrets", KeyError("missing"), "true"),
    ("guard_secrets", TypeError("shape"), "true"),
    ("invoke_pr_gate", subprocess.TimeoutExpired("require-pr-gates", 180), "gh pr merge 1 --squash"),
]:
    captured = io.StringIO()
    with patch.object(HOOK, target_attr, side_effect=error):
        with patch.object(sys, "stdin", io.StringIO(json.dumps(ag_tool("run_command", {"CommandLine": cmd, "Cwd": str(ROOT)})))):
            with contextlib.redirect_stdout(captured):
                assert HOOK.run_pre_tool(HOOK.argparse.Namespace()) == 0
    assert denied(json.loads(captured.getvalue()))
    checks += 1

# Execute the registered shell command in .agents/hooks.json, not just the Python implementation.
registered = json.loads((ROOT / ".agents/hooks.json").read_text())["pre-tool-guards"]["PreToolUse"]
assert len(registered) == 1
with tempfile.TemporaryDirectory(prefix="agent-bootstrap-canary-") as directory:
    tmp = Path(directory)
    reject_python = tmp / "python3"
    reject_python.write_text("#!/bin/sh\nexit 1\n")
    reject_python.chmod(0o755)
    command = registered[0]["hooks"][0]["command"]
    payload = ag_tool("run_command", {"CommandLine": "git status --short", "Cwd": str(ROOT)})
    for source, env, run_cwd in [
        (command, {**os.environ, "PATH": str(tmp) + ":/usr/bin:/bin"}, ROOT),
        (command, os.environ, ROOT / ".agents"),
        (command.replace("/tools/agent-hooks/agent_hook.py", "/tools/agent-hooks/missing-canary.py"), os.environ, ROOT),
    ]:
        p = subprocess.run(["bash", "-c", source], input=json.dumps(payload), text=True,
                           capture_output=True, cwd=run_cwd, env=env, timeout=30)
        expected = allowed if run_cwd == ROOT / ".agents" else denied
        assert p.returncode == 0 and expected(json.loads(p.stdout)), (p.returncode, p.stdout)
        checks += 1

print(f"agent-hooks-setup: PASS ({checks} payload, bootstrap, ordering, redaction and fail-closed checks)")
