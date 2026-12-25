#!/usr/bin/env python3
"""Canonical Antigravity agent configuration validator for tesla-key-esp32."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile

RETIRED_PATHS = [
    (".claude", ".claude metadata must remain retired"),
    (".codex", ".codex metadata must remain retired"),
    (".agents/subagents.json", ".agents/subagents.json must remain retired"),
    (".mcp.json", ".mcp.json must remain retired"),
]

HIGH_RISK_SKILLS = {"deploy", "deploy-bench", "flash-esp32", "ship", "usb-recovery"}
READ_ONLY_SKILLS = {
    "device-diag",
    "mock-test",
    "ota-release-verify",
    "pr-hygiene",
    "project-review",
    "skill-audit",
    "vehicle-command-audit",
}
SKILL_SCRIPT_LINKS = {
    "ship": "scripts/ship-deliver.sh",
    "usb-recovery": "scripts/usb-recovery.sh",
    "ota-release-verify": "scripts/ota-release-verify.sh",
    "flash-esp32": "scripts/flash-esp32.sh",
}
EXPECTED_REVIEWERS = [
    "agent_config_reviewer",
    "doc_drift_checker",
    "heap_safety_reviewer",
    "multi_target_build_reviewer",
]
EXPECTED_RULES = ["ble-tesla-protocol.md", "firmware-size-budget.md"]
EXPECTED_HOOK_CORE = {
    "agent_hook.py",
    "merge_payload.py",
    "parallel-checks.sh",
    "pr-gate-lib.sh",
    "pr_gates.py",
    "require-pr-gates.sh",
    "run_with_timeout.py",
    "selftest.sh",
}

SAFETY_INVARIANTS: list[tuple[str, str]] = [
    ("read-only-default", r"analysis[\s\S]{0,120}(?:review|audit)[\s\S]{0,120}read-only by[\s\S]{0,20}default"),
    ("implementation-not-publication", r"implementation request[\s\S]{0,180}(?:does[\s*]*not|not)[\s\S]{0,30}authorize[\s\S]{0,120}(?:commit|push|merge|release)"),
    ("ci-heal-exception-bounded", r"user's own invocation of `\$ci-heal`[\s\S]{0,120}not an agent's[\s\S]{0,300}never authorizes a commit or a review[\s\S]{0,40}merge still needs"),
    ("four-target-contract", r"esp32[\s\S]{0,80}esp32s3[\s\S]{0,80}esp32c3[\s\S]{0,80}esp32c6"),
    ("toolchain-pin", r"ESP-IDF[\s\S]{0,40}v?6\.1\.1(?![.0-9])"),
    ("tesla-ble-pin", r"tesla-ble[\s\S]{0,40}v?6\.4\.0"),
    ("nvs-layout-secret", r"NVS[\s\S]{0,300}secret[\s\S]{0,800}0x9000[\s\S]{0,80}0x6000"),
    ("unsigned-not-flashable", r"unsigned images?[\s*>]{1,24}(?:are|is)[\s*>]{1,24}not[\s*>]{1,24}flashable"),
    ("real-signing-key-boundary", r"OTA_SIGNING_KEY[\s\S]{0,220}(?:PR code|unavailable)"),
    ("vehicle-wake-boundary", r"live reads?[\s\S]{0,120}wake[\s\S]{0,600}(?:explicit user authorization|user explicitly authorizes)"),
    ("contiguous-heap", r"largest[\s\S]{0,30}contiguous[\s\S]{0,30}free block[\s\S]{0,80}not total"),
]

FOREIGN_RESIDUE_RE = re.compile(
    r"daikin|x10a|heat.?pump|hp_modbus|victorialogs|schematic|absence|ui-use-case", re.IGNORECASE
)
HOOK_MATCHER = r"^(?:run_command|read_file|edit_file|write_file|view_file|replace_file_content|multi_replace_file_content|write_to_file|call_mcp_tool|run_workflow)$"
HOOK_DISPATCH = 'top="$(git rev-parse --show-toplevel)" && env -u OTA_SIGNING_KEY -u OTA_SIGNING_KEY_FILE python3 "$top/tools/agent-hooks/agent_hook.py" pre-tool'
HOOK_FALLBACK = """printf '%s\\n' '{"decision":"deny","reason":"Project hook bootstrap failed"}'"""


class ConfigError(Exception):
    def __init__(self, message: str, code: int = 1) -> None:
        super().__init__(message)
        self.code = code


def positive_int(value: str, label: str) -> int:
    if not re.fullmatch(r"[1-9][0-9]*", value):
        raise ConfigError(f"{label} must be a positive integer", 2)
    return int(value)


def norm_prose(text: str) -> str:
    return re.sub(r"\s+", " ", text).strip()


def regular_file(root: Path, relative: str, label: str) -> os.stat_result:
    cur = root
    for part in relative.split("/"):
        cur = cur / part
        try:
            info = cur.lstat()
        except OSError:
            raise ConfigError(f"{label} is missing: {relative}")
        if stat.S_ISLNK(info.st_mode):
            raise ConfigError(f"{label} must not traverse symlink: {relative}")
    if not stat.S_ISREG(info.st_mode):
        raise ConfigError(f"{label} must be a regular file: {relative}")
    return info


def parse_frontmatter(path: Path, label: str) -> tuple[dict[str, str], str, str]:
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        raise ConfigError(f"{label} is unreadable: {exc}")
    lines = text.splitlines()
    if not lines or lines[0] != "---":
        raise ConfigError(f"{label} has no YAML frontmatter")
    try:
        end = lines.index("---", 1)
    except ValueError:
        raise ConfigError(f"{label} has unterminated YAML frontmatter")
    values: dict[str, str] = {}
    for line in lines[1:end]:
        if not line.strip():
            continue
        m = re.match(r"^([A-Za-z0-9_-]+):\s*(.+)$", line)
        if not m:
            raise ConfigError(f"{label} has invalid YAML frontmatter line: {line}")
        k, v = m.group(1), m.group(2).strip()
        if k in values:
            raise ConfigError(f"{label} duplicates frontmatter key {k}")
        values[k] = v
    body = "\n".join(lines[end + 1 :]).strip()
    if not body:
        raise ConfigError(f"{label} has an empty body")
    return values, body, text


def unquote(raw: str, label: str) -> str:
    if raw.startswith('"'):
        try:
            val = json.loads(raw)
            if isinstance(val, str):
                return val
        except json.JSONDecodeError:
            raise ConfigError(f"{label} has invalid quoted scalar")
    return raw


def check_hooks(root: Path) -> None:
    regular_file(root, ".agents/hooks.json", "hooks config")
    try:
        doc = json.loads((root / ".agents/hooks.json").read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ConfigError(f".agents/hooks.json is invalid JSON: {exc}", 2)
    if not isinstance(doc, dict) or set(doc) != {"pre-tool-guards"} or not isinstance(doc["pre-tool-guards"], dict):
        raise ConfigError(".agents/hooks.json must contain only pre-tool-guards")
    pre = doc["pre-tool-guards"].get("PreToolUse")
    if not isinstance(pre, list) or len(pre) != 1 or not isinstance(pre[0], dict):
        raise ConfigError("PreToolUse group count drifted")
    grp = pre[0]
    if set(grp) != {"matcher", "hooks"} or grp.get("matcher") != HOOK_MATCHER:
        raise ConfigError("PreToolUse matcher or keys drifted")
    hooks = grp["hooks"]
    if not isinstance(hooks, list) or len(hooks) != 1 or not isinstance(hooks[0], dict):
        raise ConfigError("PreToolUse must contain exactly one command hook")
    hk = hooks[0]
    if set(hk) != {"type", "command", "timeout"} or hk.get("type") != "command":
        raise ConfigError("PreToolUse hook keys or type drifted")
    if hk.get("command") != f"{HOOK_DISPATCH} || {HOOK_FALLBACK}" or hk.get("timeout") != 200:
        raise ConfigError("PreToolUse hook command or timeout drifted")

    core_dir = root / "tools/agent-hooks"
    if not core_dir.is_dir() or core_dir.is_symlink():
        raise ConfigError("tools/agent-hooks directory is missing", 2)
    actual_core = {p.name for p in core_dir.iterdir() if p.is_file() or p.is_symlink()}
    if actual_core != EXPECTED_HOOK_CORE:
        raise ConfigError(f"tools/agent-hooks inventory drifted: {sorted(actual_core)}")
    for name in sorted(EXPECTED_HOOK_CORE):
        regular_file(root, f"tools/agent-hooks/{name}", "hook core file")
        if FOREIGN_RESIDUE_RE.search((core_dir / name).read_text(encoding="utf-8")):
            raise ConfigError(f"foreign-project policy residue found in tools/agent-hooks/{name}")
    # Verify _CANONICAL_PARTITION_SHA256 in agent_hook.py matches scripts/check-partition-contract.py.
    part_script = root / "scripts/check-partition-contract.py"
    if part_script.is_file():
        hook_text = (core_dir / "agent_hook.py").read_text(encoding="utf-8")
        m_sha = re.search(r'^_CANONICAL_PARTITION_SHA256\s*=\s*"([0-9a-f]{64})"', hook_text, re.M)
        actual_sha = hashlib.sha256(part_script.read_bytes()).hexdigest()
        if not m_sha or m_sha.group(1) != actual_sha:
            raise ConfigError("agent_hook.py _CANONICAL_PARTITION_SHA256 drifted from scripts/check-partition-contract.py")


def check_repo(root: Path, *, budget: int = 24000) -> tuple[int, int]:
    for retired, msg in RETIRED_PATHS:
        if (root / retired).exists() or (root / retired).is_symlink():
            raise ConfigError(msg)

    agents_size = regular_file(root, "AGENTS.md", "canonical instructions").st_size
    if agents_size > budget:
        raise ConfigError(f"AGENTS.md is {agents_size} bytes, over {budget}-byte budget")
    agents_text = (root / "AGENTS.md").read_text(encoding="utf-8")
    for inv_id, pattern in SAFETY_INVARIANTS:
        if not re.search(pattern, agents_text, re.IGNORECASE | re.MULTILINE):
            raise ConfigError(f"safety invariant {inv_id} is missing from AGENTS.md")
    if "`$pr-hygiene` is required at PR creation, every push, and every merge" not in norm_prose(agents_text):
        raise ConfigError("AGENTS.md is missing the $pr-hygiene contract")

    for rel, needles in [
        (".github/PULL_REQUEST_TEMPLATE.md", [
            "`$local-checks` passed — pre-push verification @ <full-40-hex-sha>",
            "`$pr-hygiene` clean — content gate @ <full-40-hex-sha>",
        ]),
        ("docs/FEATURES.md", [
            "Runner-neutral agent policy and SHA-bound PR records",
            "publishing personal/private identifiers or non-English PR/docs content",
        ]),
    ]:
        regular_file(root, rel, rel)
        text = norm_prose((root / rel).read_text(encoding="utf-8"))
        for needle in needles:
            if needle not in text:
                raise ConfigError(f"{rel} is missing PR-policy contract: {needle}")

    # Pin from main/idf_component.yml (fail closed if missing or missing expected pin)
    regular_file(root, "main/idf_component.yml", "IDF component manifest")
    idf_yml = root / "main/idf_component.yml"
    m = re.search(r'git:\s*"https://github\.com/yoziru/tesla-ble\.git"\s+version:\s*"([^"]+)"', idf_yml.read_text(encoding="utf-8"))
    if not m:
        raise ConfigError("main/idf_component.yml is missing expected yoziru/tesla-ble pin")
    pin = m.group(1)

    # Skills
    skills_dir = root / ".agents/skills"
    if not skills_dir.is_dir() or skills_dir.is_symlink():
        raise ConfigError(".agents/skills must be a real directory")
    skills = sorted(p.name for p in skills_dir.iterdir() if p.is_dir())
    if not skills:
        raise ConfigError(".agents/skills is empty")
    for name in skills:
        rel = f".agents/skills/{name}/SKILL.md"
        regular_file(root, rel, f"skill {name}")
        fm, _, text = parse_frontmatter(root / rel, f"skill {name}")
        if set(fm) != {"name", "description"} or fm["name"] != name or not fm["description"].strip():
            raise ConfigError(f"{rel} frontmatter drifted")
        if re.search(rf"(^|[\s`(])/{re.escape(name)}(?=$|[\s`.,;)])", text, re.MULTILINE):
            raise ConfigError(f"{rel} uses legacy /{name} invocation")
        if f"${name}" not in text:
            raise ConfigError(f"{rel} must identify itself as ${name}")
        if name in HIGH_RISK_SKILLS and not re.search(r"explicit user (?:authorization|approval)|user explicitly authoriz", text, re.IGNORECASE):
            raise ConfigError(f"high-risk skill {name} must require explicit user authorization")
        if name in READ_ONLY_SKILLS and not re.search(r"read-only|does not (?:edit|modify)|must not (?:edit|modify)", text, re.IGNORECASE):
            raise ConfigError(f"read-only skill {name} must state its read-only boundary")
        linked = SKILL_SCRIPT_LINKS.get(name)
        if linked and linked not in text:
            raise ConfigError(f"skill {name} must reference {linked}")
        if pin and name in {"vehicle-command-audit", "skill-audit", "project-review"} and pin not in text:
            raise ConfigError(f"skill {name} pin assertion does not match idf_component.yml ({pin})")

    # Extracted workflow scripts retain prod public-key digest pin and executable 31-char display version guard
    regular_file(root, "scripts/lib-usb-flash.sh", "shared USB flash helper")
    if FOREIGN_RESIDUE_RE.search((root / "scripts/lib-usb-flash.sh").read_text(encoding="utf-8")):
        raise ConfigError("foreign-project policy residue found in scripts/lib-usb-flash.sh")
    prod_pin = "--expected-public-key-digest scripts/ota-signing-public-key.sha256"
    len31_re = re.compile(r"^\s*(?!#).*(?:\(\(.*<= 31\s*\)\)|-le\s+31)", re.M)
    for rel in SKILL_SCRIPT_LINKS.values():
        regular_file(root, rel, "extracted workflow script")
        stext = (root / rel).read_text(encoding="utf-8")
        if prod_pin not in stext or not len31_re.search(stext):
            raise ConfigError(f"{rel} is missing signing-key digest pin or 31-char version guard")

    # Reviewers
    agents_dir = root / ".agents/agents"
    if not agents_dir.is_dir() or agents_dir.is_symlink():
        raise ConfigError(".agents/agents must be a real directory")
    expected_rev_files = sorted(f"{n}.md" for n in EXPECTED_REVIEWERS)
    actual_rev_files = sorted(p.name for p in agents_dir.iterdir())
    if actual_rev_files != expected_rev_files:
        raise ConfigError("canonical reviewer inventory drifted")
    req_rev_keys = {"commandExecutionPolicy", "description", "inheritMcp", "mainAgent", "name", "subagent", "tools"}
    for name in EXPECTED_REVIEWERS:
        rel = f".agents/agents/{name}.md"
        regular_file(root, rel, f"reviewer {name}")
        fm, body, _ = parse_frontmatter(root / rel, f"reviewer {name}")
        if set(fm) != req_rev_keys or unquote(fm["name"], rel) != name or not unquote(fm["description"], rel).strip():
            raise ConfigError(f"reviewer {name} frontmatter drifted")
        if fm["mainAgent"] != "false" or fm["subagent"] != "true" or unquote(fm["commandExecutionPolicy"], rel) != "off" or fm["inheritMcp"] != "false" or fm["tools"] != "[read_file]":
            raise ConfigError(f"reviewer {name} must remain read-only")
        if pin and name == "multi_target_build_reviewer" and f"yoziru/tesla-ble remains {pin}" not in norm_prose(body):
            raise ConfigError(f"multi_target_build_reviewer pin assertion does not match {pin}")
        if pin and name == "doc_drift_checker" and f"yoziru/tesla-ble {pin}" not in norm_prose(body):
            raise ConfigError(f"doc_drift_checker pin assertion does not match {pin}")

    # Rules
    rules_dir = root / ".agents/rules"
    if not rules_dir.is_dir() or rules_dir.is_symlink():
        raise ConfigError(".agents/rules must be a real directory")
    if sorted(p.name for p in rules_dir.iterdir()) != EXPECTED_RULES:
        raise ConfigError("canonical rule inventory drifted")
    for fname in EXPECTED_RULES:
        rel = f".agents/rules/{fname}"
        regular_file(root, rel, f"rule {fname}")
        fm, _, _ = parse_frontmatter(root / rel, f"rule {fname}")
        trig = unquote(fm.get("trigger", ""), rel)
        if trig not in {"always_on", "model_decision", "glob", "manual"}:
            raise ConfigError(f"rule {fname} has invalid trigger")
        if trig == "glob":
            if set(fm) != {"trigger", "globs", "description"}:
                raise ConfigError(f"glob rule {fname} frontmatter drifted")
            raw_globs = unquote(fm["globs"], rel)
            patterns = [p.strip() for p in raw_globs.split(",") if p.strip()]
            if not patterns:
                raise ConfigError(f"rule {fname} has empty globs")
            if (root / "main/app_main.cpp").is_file():
                for pat in patterns:
                    if not any(root.glob(pat)):
                        raise ConfigError(f"rule {fname} glob matches no files: {pat}")

    check_hooks(root)
    return len(skills), agents_size


def run_self_test(repo_root: Path) -> int:
    skill_count, size = check_repo(repo_root)
    assert skill_count > 0 and size > 0

    with tempfile.TemporaryDirectory(prefix="tesla-agent-config-") as td:
        fix = Path(td)
        shutil.copytree(repo_root / ".agents", fix / ".agents")
        (fix / ".github").mkdir()
        shutil.copy2(repo_root / ".github/PULL_REQUEST_TEMPLATE.md", fix / ".github/PULL_REQUEST_TEMPLATE.md")
        (fix / "docs").mkdir()
        shutil.copy2(repo_root / "docs/FEATURES.md", fix / "docs/FEATURES.md")
        (fix / "main").mkdir()
        shutil.copy2(repo_root / "main/idf_component.yml", fix / "main/idf_component.yml")
        (fix / "scripts").mkdir()
        for rel in SKILL_SCRIPT_LINKS.values():
            shutil.copy2(repo_root / rel, fix / rel)
        shutil.copy2(repo_root / "scripts/lib-usb-flash.sh", fix / "scripts/lib-usb-flash.sh")
        shutil.copy2(repo_root / "scripts/check-partition-contract.py", fix / "scripts/check-partition-contract.py")
        shutil.copytree(repo_root / "tools/agent-hooks", fix / "tools/agent-hooks", ignore=shutil.ignore_patterns("__pycache__"))
        shutil.copy2(repo_root / "AGENTS.md", fix / "AGENTS.md")
        check_repo(fix)

        def expect_fail(mutator, label: str) -> None:
            mutator()
            try:
                check_repo(fix)
            except ConfigError:
                return
            raise AssertionError(f"expected ConfigError for: {label}")

        claude = fix / ".claude"
        expect_fail(lambda: claude.mkdir(), "retired .claude")
        claude.rmdir()

        orig_agents = (fix / "AGENTS.md").read_text(encoding="utf-8")
        expect_fail(lambda: (fix / "AGENTS.md").write_text(orig_agents.replace("0x9000", "0x8000"), encoding="utf-8"), "missing invariant")
        expect_fail(lambda: (fix / "AGENTS.md").write_text(orig_agents + "\n" + ("x" * 25000), encoding="utf-8"), "over budget")
        (fix / "AGENTS.md").write_text(orig_agents, encoding="utf-8")

        rev = fix / ".agents/agents/heap_safety_reviewer.md"
        orig_rev = rev.read_text(encoding="utf-8")
        expect_fail(lambda: rev.write_text(orig_rev.replace("tools: [read_file]", "tools: [edit_file]"), encoding="utf-8"), "writable reviewer")
        rev.write_text(orig_rev, encoding="utf-8")

        hooks = fix / ".agents/hooks.json"
        orig_hooks = hooks.read_text(encoding="utf-8")
        expect_fail(lambda: hooks.write_text('{"pre-tool-guards":{}}', encoding="utf-8"), "drifted hooks.json")
        hooks.write_text(orig_hooks, encoding="utf-8")

        residue = fix / "tools/agent-hooks/agent_hook.py"
        orig_hook_py = residue.read_text(encoding="utf-8")
        expect_fail(lambda: residue.write_text(orig_hook_py + "\n# daikin x10a\n", encoding="utf-8"), "foreign residue")
        residue.write_text(orig_hook_py, encoding="utf-8")

    print(f"agent-config self-test: PASS ({skill_count} skills, {len(EXPECTED_RULES)} rules, {len(EXPECTED_REVIEWERS)} reviewers, {len(SAFETY_INVARIANTS)} invariants, hooks)")
    return 0


def main() -> int:
    repo_root = Path(os.environ.get("AGENT_CONFIG_ROOT") or Path(__file__).resolve().parents[2]).resolve()
    args = sys.argv[1:]
    if args == ["--self-test"]:
        return run_self_test(repo_root)
    if args:
        print(f"agent-config: unknown argument: {args[0]}", file=sys.stderr)
        return 2
    try:
        budget = positive_int(os.environ.get("AGENT_INSTRUCTIONS_BUDGET_BYTES", "24000"), "AGENTS budget")
        skill_count, size = check_repo(repo_root, budget=budget)
    except ConfigError as exc:
        print(f"agent-config: {exc}", file=sys.stderr)
        return exc.code
    print(f"agent-config: {skill_count} skills, {len(EXPECTED_RULES)} rules, {len(EXPECTED_REVIEWERS)} reviewers, {len(SAFETY_INVARIANTS)} invariants, and hooks clean ({size}/{budget} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
