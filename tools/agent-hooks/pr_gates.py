#!/usr/bin/env python3
"""Unified PR-gate validator, Markdown stamper, and Git/GitHub helpers for tesla-key-esp32.

Python 3.9+ stdlib only. Replaces duplicated Bash+Python logic across require-pr-gates.sh,
pr-gate-lib.sh, and stamp-pr-gates.sh so every PR gate check runs in one Python process with
one authoritative CommonMark-aware gate parser.
"""

from __future__ import annotations

import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from typing import Any

_HOOK_DIR = Path(__file__).resolve().parent
if str(_HOOK_DIR) not in sys.path:
    sys.path.insert(0, str(_HOOK_DIR))
import merge_payload  # noqa: E402

REPO_SLUG = "0Bu/tesla-key-esp32"

GATE_SPECS: tuple[tuple[str, str, str], ...] = (
    ("local-checks", "passed", "pre-push verification"),
    ("skill-audit", "clean", "PR create/push gate"),
    ("project-review", "clean", "merge gate"),
    ("pr-hygiene", "clean", "content gate"),
    ("feature-docs", "synced", "merge gate"),
    ("vehicle-command-audit", "clean", "merge gate"),
)
GATE_SPEC_MAP = {name: (word, phrase) for name, word, phrase in GATE_SPECS}
CONDITIONAL_GATES = frozenset({"feature-docs", "vehicle-command-audit"})

FEATURE_DOCS_RE = re.compile(
    r"^(?:main/|test/|sdkconfig\.defaults(?:$|\.)|partitions\.csv$|AGENTS\.md$|\.agents/|"
    r"scripts/with-host-python\.sh$|\.github/PULL_REQUEST_TEMPLATE\.md$|tools/agent-hooks/|"
    r"tools/agent-config/|docs/(?:index\.html|installer-bootstrap\.mjs|esp-serial-flasher\.mjs|"
    r"improv-serial\.mjs|serial-port-release\.mjs|web-installer\.mjs|vendor/)|"
    r"\.github/workflows/(?:build|signed-pr-preview|pr-preview-cleanup|"
    r"pr-policy|bench-acceptance)\.yml$|scripts/release-relevance\.sh$)"
)
VEHICLE_COMMAND_RE = re.compile(
    r"^(?:sdkconfig\.defaults(?:$|\.)|main/(?:command_exec\.cpp|vehicle_commands\.cpp|"
    r"vehicle_ctrl\.(?:cpp|hpp)|vehicle_ctrl_internal\.hpp|vehicle_telemetry\.cpp|"
    r"vehicle_pairing\.cpp|ble_client\.(?:cpp|hpp)|crypto_warmup\.hpp|"
    r"logic/(?:command_registry|command_runner|command_deadline|ble_dispatcher|ble_readiness|"
    r"ble_phase|ble_row|rx_framing|session_state|session_availability|command_result|"
    r"command_fault|vcsec_response|key_rotation|ble_chunk|ble_deferred_event|ble_deferred_queue|"
    r"connect_outcome|charge_control|vehicle_data|link_state|auto_enrollment|wake_poll|"
    r"active_window|telemetry_poll|nimble_start_gate|identity_recovery|vin_transition|"
    r"status_completion|crypto_warmup)\.hpp|idf_component\.yml)|patches/tesla-ble/|"
    r"\.agents/skills/vehicle-command-audit/|test/test_tesla_ble_harness\.cpp|"
    r"scripts/test-tesla-ble-harness\.sh|scripts/(?:apply-tesla-ble-patches\.(?:sh|py)|"
    r"tesla-ble-patch-state\.json|check-dependency-contract\.py)$|docs/adr/0005-tesla-ble-seam\.md)"
)
RENOVATE_PATHS = frozenset({".github/workflows/renovate.yaml", ".github/renovate.json"})

RAW_HTML_TAGS = frozenset({
    "pre", "script", "style", "textarea", "details", "div", "table", "section", "article",
    "aside", "blockquote", "body", "ul", "ol", "li", "p", "form", "header", "footer",
    "main", "nav", "figure", "figcaption", "summary",
})
TAG_CLOSE_HTML_TAGS = frozenset({"pre", "script", "style", "textarea", "details"})
FENCE_RE = re.compile(r"^ {0,3}(`{3,}|~{3,})(.*)$")
TASK_RE = re.compile(r"^[-*+]\s+\[([ xX])\]\s+(.*)$")
EVIDENCE_RE = re.compile(r"^  <!--\s*(?:evidence|gate):\s*(?P<ev>.*?)\s*-->\s*$")
GITHUB_ORIGIN_RE = re.compile(
    r"^(?:https://github\.com/|git@github\.com:|ssh://git@github\.com/)"
    r"([A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+?)(?:\.git)?$"
)
TOKEN_RE = re.compile(r"^[A-Za-z0-9_.=-]+$")
SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
SHA40_CI_RE = re.compile(r"^[0-9a-fA-F]{40}$")

# Single authoritative allowlist imported by agent_hook.py (prevents reason drift).
STATIC_PR_GATE_REASONS = frozenset({
    "gh pr create needs one literal --body/--body-file source.",
    "PR create/push must be a standalone, statically bound command.",
    "git push must publish only current HEAD to the current branch on origin.",
    "merge-like shell action is not the exact canonical merge command.",
    "merge must name one numeric PR.",
    "merge must bind one full lowercase 40-hex head SHA.",
    "merge execution cwd is outside this worktree.",
    "merge target must be exactly github.com/0Bu/tesla-key-esp32.",
    "multiple PR publish actions are not atomic.",
    "MCP PR publication/merge cannot bind the local audited bytes; use the guarded CLI path.",
    "unsupported or suffix-manipulated tool name carries a protected PR action.",
    "PR publish execution cwd is missing or outside this worktree.",
    "protected PR actions require the exact github.com/0Bu/tesla-key-esp32 origin.",
    "inherited GH_HOST targets a foreign GitHub host.",
    "inherited GH_REPO targets a foreign repository.",
    "existing-PR state is unreadable; PR gates fail closed.",
    "PR body/head discovery failed closed.",
    "paginated changed-file discovery failed or was truncated.",
    "canonical merge expected-head, PR head, and local HEAD differ.",
    "the PR head changed after this check was requested.",
    "PR head or body changed during this check.",
    "requested PR-gate project is not this tesla-key-esp32 worktree.",
    "malformed hook JSON or payload schema.",
    "shell hook payload has no command.",
    "conflicting or non-string command/cmd fields",
    "conflicting or non-string workdir/cwd fields",
    "relative workdir without base cwd",
    "empty hook payload cannot prove that no protected PR action is present.",
    "PR inputs are absent and network discovery is disabled.",
    "discovered PR head is not a full commit SHA.",
    "changed-files input is malformed or exceeds the rename-expanded limit.",
    "internal PR-gate action classification failed.",
})
SHA_PR_GATE_REASON_RES = (
    re.compile(r"^gh pr create requires one current top-level \$(?:skill-audit|pr-hygiene) record for [0-9a-f]{40}\.$"),
    re.compile(r"^git push to an open PR requires one current top-level \$(?:skill-audit|pr-hygiene) record for [0-9a-f]{40}\.$"),
    re.compile(
        r"^(?:merge/check|feature-relevant merge/check|vehicle-command-relevant merge/check) "
        r"requires one current top-level \$(?:local-checks|project-review|pr-hygiene|skill-audit|feature-docs|vehicle-command-audit) "
        r"record for [0-9a-fA-F]{40}\.$"
    ),
)


def eligible_top_level_lines(lines: list[str]) -> set[int]:
    """Return 0-based line indices outside code fences, indents, blockquotes, and HTML blocks."""
    fence: tuple[str, int] | None = None
    raw: tuple[str, str] | None = None
    eligible: set[int] = set()
    for idx, line in enumerate(lines):
        token = FENCE_RE.match(line)
        if fence is not None:
            if token and token.group(1)[0] == fence[0] and len(token.group(1)) >= fence[1] and not token.group(2).strip():
                fence = None
            continue
        if raw is not None:
            kind, end = raw
            if (
                (kind == "blank" and not line.strip())
                or (kind == "delim" and end in line)
                or (kind == "tag" and re.search(rf"</{end}\s*>", line, re.I))
            ):
                raw = None
            continue
        if token and not (token.group(1)[0] == "`" and "`" in token.group(2)):
            fence = (token.group(1)[0], len(token.group(1)))
            continue
        if line.startswith(("    ", "\t")) or line.lstrip().startswith(">"):
            continue
        text = line.lstrip(" ")
        if len(line) - len(text) <= 3:
            is_html_decl = False
            for opener, closer in (("<!--", "-->"), ("<?", "?>"), ("<![CDATA[", "]]>"), ("<!", ">")):
                if text.startswith(opener):
                    if closer not in text[len(opener) :]:
                        raw = ("delim", closer)
                    is_html_decl = True
                    break
            if is_html_decl:
                continue
            tag = re.match(r"^</?([A-Za-z][A-Za-z0-9-]*)(?=[\s/>]|$)", text)
            if tag and (tag.group(1).lower() in RAW_HTML_TAGS or ">" in text):
                name = tag.group(1).lower()
                if name in TAG_CLOSE_HTML_TAGS:
                    if not re.search(rf"</{name}\s*>", text, re.I):
                        # Only stay open across blank lines when a matching closing tag exists later.
                        has_closer = any(re.search(rf"</{name}\s*>", later, re.I) for later in lines[idx + 1 :])
                        raw = ("tag", name) if has_closer else ("blank", "")
                else:
                    raw = ("blank", "")
                continue
            eligible.add(idx)
    return eligible


def gate_checkbox_status(content: str, key: str) -> str:
    if key not in GATE_SPEC_MAP:
        return "absent"
    success, phrase = GATE_SPEC_MAP[key]
    lines = content.splitlines()
    eligible = eligible_top_level_lines(lines)
    tasks: list[tuple[str, str]] = []
    for idx in sorted(eligible):
        tm = TASK_RE.match(lines[idx])
        if tm:
            tasks.append((tm.group(1), tm.group(2).rstrip()))
    tok = re.compile(rf"(?<![A-Za-z0-9-])(?:[$/]{re.escape(key)})(?![A-Za-z0-9-])", re.I)
    hits = [(m, t) for m, t in tasks if tok.search(t)]
    if not hits:
        return "absent"
    if len(hits) != 1:
        return "ambiguous"
    mark, text = hits[0]
    rec = re.fullmatch(
        rf"`?[$/]{re.escape(key)}`?\s+{re.escape(success)}\s+—\s+{re.escape(phrase)}\s+@\s+([0-9a-f]{{40}})",
        text,
        re.I,
    )
    if not rec or rec.group(1) != rec.group(1).lower():
        return "absent"
    if mark.lower() != "x":
        return "unchecked"
    return "checked " + rec.group(1)


def apply_gate_stamps(body: str, sha: str, raw_gates: list[str]) -> str:
    only_confirmed = not body
    lines = body.splitlines()
    eligible = eligible_top_level_lines(lines)
    owned: set[int] = set()
    existing_present: set[str] = set()
    existing_evidence: dict[str, str] = {}
    existing_checked_same_sha: set[str] = set()

    for idx in sorted(eligible):
        for name, word, role in GATE_SPECS:
            pat = rf"^[-*+]\s+\[(?P<mark>[ xX])\]\s+`?[$/]{re.escape(name)}`?\s+{word}\s+—\s+{re.escape(role)}\s+@\s+(?P<sha>[0-9a-f]{{40}}|<full-40-hex-sha>)\s*$"
            m = re.fullmatch(pat, lines[idx])
            if not m:
                continue
            owned.add(idx)
            existing_present.add(name)
            if m.group("mark").lower() == "x" and m.group("sha") == sha:
                existing_checked_same_sha.add(name)
            if idx + 1 < len(lines):
                em = EVIDENCE_RE.fullmatch(lines[idx + 1])
                if em:
                    owned.add(idx + 1)
                    existing_evidence[name] = em.group("ev")
            break

    evidence_map: dict[str, str] = {}
    for item in raw_gates:
        if not item:
            continue
        if "=" in item:
            k, v = item.split("=", 1)
            if k not in GATE_SPEC_MAP:
                raise ValueError(f"unknown gate name: {k}")
            if not v or any(c in v for c in ("\r", "\n")) or "-->" in v:
                raise ValueError(f"evidence token contains forbidden characters: {v!r}")
            evidence_map[k] = v
        else:
            if item not in GATE_SPEC_MAP:
                raise ValueError(f"unknown gate name: {item}")
            evidence_map[item] = existing_evidence.get(item, "passed")

    records: list[str] = []
    for name, status_word, role in GATE_SPECS:
        if name in evidence_map:
            rec = f"- [x] `${name}` {status_word} — {role} @ {sha}"
            ev = evidence_map[name]
            if ev:
                rec += f"\n  <!-- evidence: {ev} -->"
            records.append(rec)
        elif name in existing_checked_same_sha:
            rec = f"- [x] `${name}` {status_word} — {role} @ {sha}"
            ev = existing_evidence.get(name, "")
            if ev:
                rec += f"\n  <!-- evidence: {ev} -->"
            records.append(rec)
        elif not only_confirmed:
            # Preserve intentional deletion of unarmed conditional gates.
            if name in CONDITIONAL_GATES and name not in existing_present:
                continue
            records.append(f"- [ ] `${name}` {status_word} — {role} @ <full-40-hex-sha>")

    if only_confirmed:
        return "\n".join(records)

    new_lines: list[str] = []
    stamped = False
    for idx, line in enumerate(lines):
        if idx in owned:
            if not stamped:
                new_lines.extend(records)
                stamped = True
        else:
            new_lines.append(line)
    if not stamped:
        new_lines.append("\n<!-- Stamped PR Gates -->")
        new_lines.extend(records)
    return "\n".join(new_lines)


def record_ok(body: str, key: str, anchor: str) -> bool:
    if not SHA40_CI_RE.fullmatch(anchor):
        return False
    status = gate_checkbox_status(body, key)
    if not status.startswith("checked "):
        return False
    stamp = status[len("checked ") :]
    return bool(SHA40_RE.fullmatch(stamp) and stamp == anchor.lower())


def is_feature_docs_relevant(paths: list[str]) -> bool:
    return any(bool(FEATURE_DOCS_RE.search(p)) for p in paths)


def is_vehicle_command_relevant(paths: list[str]) -> bool:
    return any(bool(VEHICLE_COMMAND_RE.search(p)) for p in paths)


def is_renovate_maintenance(paths: list[str]) -> bool:
    non_empty = [p for p in paths if p]
    return bool(non_empty) and all(p in RENOVATE_PATHS for p in non_empty)


def valid_dockerfile_patch(text: Any) -> bool:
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


def valid_dockerfile_git_diff(text: str) -> bool:
    if not text or len(text) > 65536 or "\x00" in text or "\r" in text:
        return False
    lines = (text[:-1] if text.endswith("\n") else text).split("\n")
    return (
        len(lines) >= 7
        and lines[0] == "diff --git a/tools/browser/Dockerfile b/tools/browser/Dockerfile"
        and bool(re.fullmatch(r"index [0-9a-f]{7,64}\.\.[0-9a-f]{7,64} 100644", lines[1]))
        and lines[2] == "--- a/tools/browser/Dockerfile"
        and lines[3] == "+++ b/tools/browser/Dockerfile"
        and valid_dockerfile_patch("\n".join(lines[4:]))
    )


def _read_regular_no_symlink(path: str, max_bytes: int = 1048576) -> bytes | None:
    try:
        fd = os.open(path, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0))
        try:
            if not stat.S_ISREG(os.fstat(fd).st_mode):
                return None
            chunks: list[bytes] = []
            total = 0
            while True:
                chunk = os.read(fd, min(65536, max_bytes + 1 - total))
                if not chunk:
                    break
                chunks.append(chunk)
                total += len(chunk)
                if total > max_bytes:
                    return None
            return b"".join(chunks)
        finally:
            os.close(fd)
    except OSError:
        return None


def valid_dockerfile_digest_pages(pages_file: str) -> bool:
    raw = _read_regular_no_symlink(pages_file)
    if raw is None:
        return False
    try:
        env = json.loads(raw.decode("utf-8"))
    except Exception:
        return False
    if not isinstance(env, dict) or env.get("expected") != 1 or isinstance(env.get("expected"), bool):
        return False
    pages = env.get("pages")
    if not isinstance(pages, list):
        return False
    if pages and all(isinstance(x, dict) for x in pages):
        pages = [pages]
    recs = [r for p in pages if isinstance(p, list) and len(p) <= 100 for r in p]
    if len(recs) != 1 or not isinstance(recs[0], dict):
        return False
    r = recs[0]
    return (
        r.get("filename") == "tools/browser/Dockerfile"
        and r.get("previous_filename") is None
        and r.get("status") == "modified"
        and r.get("additions") == 1
        and r.get("deletions") == 1
        and r.get("changes") == 2
        and not any(isinstance(r.get(k), bool) for k in ("additions", "deletions", "changes"))
        and valid_dockerfile_patch(r.get("patch"))
    )


def is_renovate_maintenance_pr(paths: list[str], pages_file: str = "") -> bool:
    if is_renovate_maintenance(paths):
        return True
    non_empty = [p for p in paths if p]
    if len(non_empty) == 1 and non_empty[0] == "tools/browser/Dockerfile" and pages_file:
        return valid_dockerfile_digest_pages(pages_file)
    return False


def _run_cmd(args: list[str], *, cwd: str | None = None, env: dict[str, str] | None = None, timeout: int = 30) -> subprocess.CompletedProcess[str]:
    return subprocess.run(args, cwd=cwd, env=env, text=True, capture_output=True, timeout=timeout, check=False)


def _git(proj: str, *args: str) -> subprocess.CompletedProcess[str]:
    return _run_cmd(["git", "-C", proj, *args], timeout=15)


def workdir_matches(root: str, requested: str) -> bool:
    if not requested:
        return False
    try:
        root_real = os.path.realpath(root)
        req_real = os.path.realpath(requested)
    except OSError:
        return False
    if not os.path.isdir(root_real) or not os.path.isdir(req_real):
        return False
    if root_real == req_real:
        return True
    r1 = _git(root_real, "rev-parse", "--show-toplevel")
    r2 = _git(req_real, "rev-parse", "--show-toplevel")
    if r1.returncode != 0 or r2.returncode != 0 or r1.stdout.strip() != r2.stdout.strip():
        return False
    g1 = _git(root_real, "rev-parse", "--absolute-git-dir")
    g2 = _git(req_real, "rev-parse", "--absolute-git-dir")
    return g1.returncode == 0 and g2.returncode == 0 and g1.stdout.strip() == g2.stdout.strip()


def origin_github_slug(proj: str) -> str | None:
    res = _git(proj, "remote", "get-url", "--all", "origin")
    if res.returncode != 0:
        return None
    urls = [u.strip() for u in res.stdout.splitlines() if u.strip()]
    if len(urls) != 1:
        return None
    m = GITHUB_ORIGIN_RE.fullmatch(urls[0])
    return m.group(1) if m else None


def _origin_fetch_equals_push(proj: str) -> bool:
    r_fetch = _git(proj, "remote", "get-url", "--all", "origin")
    r_push = _git(proj, "remote", "get-url", "--push", "--all", "origin")
    if r_fetch.returncode != 0 or r_push.returncode != 0:
        return False
    f_urls = [u.strip() for u in r_fetch.stdout.splitlines() if u.strip()]
    p_urls = [u.strip() for u in r_push.stdout.splitlines() if u.strip()]
    return len(f_urls) == 1 and f_urls == p_urls


def full_head_sha(proj: str) -> str | None:
    res = _git(proj, "rev-parse", "--verify", "HEAD^{commit}")
    sha = res.stdout.strip()
    return sha if res.returncode == 0 and SHA40_RE.fullmatch(sha) else None


def current_branch(proj: str) -> str | None:
    res = _git(proj, "rev-parse", "--abbrev-ref", "HEAD")
    branch = res.stdout.strip()
    return branch if res.returncode == 0 and branch and branch != "HEAD" else None


def push_head_sha(spec: str, proj: str) -> str | None:
    if spec.startswith("__GATE_UNSAFE_") or any(c in spec for c in ('"', "'", "\\")):
        return None
    words = spec.split()
    branch = current_branch(proj)
    head = full_head_sha(proj)
    if not branch or not head:
        return None
    safe_flags = {
        "-u", "--set-upstream", "-f", "--force", "--force-if-includes", "--atomic", "--no-atomic",
        "--no-verify", "--porcelain", "-q", "--quiet", "-v", "--verbose", "-n", "--dry-run",
        "--progress", "--ipv4", "--ipv6", "--force-with-lease", "--signed", "--no-signed",
    }
    safe_prefixes = ("--force-with-lease=", "--signed=", "--push-option=")
    positional: list[str] = []
    after_opts = False
    idx = 0
    while idx < len(words):
        tok = words[idx]
        idx += 1
        if not after_opts:
            if tok == "--":
                after_opts = True
                continue
            if tok in {"--all", "--mirror", "--tags", "--delete", "-d"}:
                return None
            if tok in safe_flags or tok.startswith(safe_prefixes):
                continue
            if tok in {"-o", "--push-option"}:
                if idx >= len(words):
                    return None
                idx += 1
                continue
            if tok.startswith("-"):
                return None
        positional.append(tok)

    if positional:
        remote = positional[0]
    else:
        remote = ""
        for cfg in (f"branch.{branch}.pushRemote", "remote.pushDefault", f"branch.{branch}.remote"):
            r = _git(proj, "config", "--get", cfg)
            if r.returncode == 0 and r.stdout.strip():
                remote = r.stdout.strip()
                break
        remote = remote or "origin"
    if remote != "origin" or not _origin_fetch_equals_push(proj):
        return None
    for bool_cfg in ("push.followTags", f"remote.{remote}.mirror", f"remote.{remote}.pushMirror"):
        r = _git(proj, "config", "--bool", "--get", bool_cfg)
        if r.returncode == 0 and r.stdout.strip() == "true":
            return None
    if _git(proj, "config", "--get-all", f"remote.{remote}.push").stdout.strip():
        return None

    refs = positional[1:]
    if len(refs) > 1:
        return None
    if not refs:
        pd = _git(proj, "config", "--get", "push.default").stdout.strip() or "simple"
        if pd not in {"simple", "current"}:
            return None
    else:
        ref = refs[0][1:] if refs[0].startswith("+") else refs[0]
        if not ref:
            return None
        if ":" in ref:
            source, dest = ref.split(":", 1)
            if not source or not dest:
                return None
        else:
            source, dest = ref, branch
        if source not in {"HEAD", branch, f"refs/heads/{branch}"}:
            return None
        if dest not in {branch, f"refs/heads/{branch}"}:
            return None
    return head


def push_is_branch_delete(spec: str, proj: str) -> bool:
    if spec.startswith("__GATE_UNSAFE_") or any(c in spec for c in ('"', "'", "\\")):
        return False
    words = spec.split()
    if len(words) < 2:
        return False
    is_del = False
    positional: list[str] = []
    for tok in words:
        if tok in {"--delete", "-d"}:
            is_del = True
        elif tok in {"--porcelain", "-q", "--quiet"}:
            continue
        elif tok.startswith("-"):
            return False
        else:
            positional.append(tok)
    if not is_del or len(positional) != 2 or positional[0] != "origin":
        return False
    if not _origin_fetch_equals_push(proj):
        return False
    target = positional[1]
    if target.startswith("refs/heads/"):
        bname = target[len("refs/heads/") :]
    elif target.startswith(("refs/", "heads/", "tags/", "remotes/")):
        return False
    else:
        bname = target
    if not re.fullmatch(r"[0-9A-Za-z._/-]+", bname):
        return False
    if (
        bname in {"main", "master", "gh-pages", "HEAD", ""}
        or bname.startswith(("-", "/"))
        or bname.endswith(("/", ".lock"))
        or ".." in bname
    ):
        return False
    if _git(proj, "rev-parse", "--verify", "--quiet", f"refs/tags/{bname}").returncode == 0:
        return False
    return (
        _git(proj, "rev-parse", "--verify", "--quiet", f"refs/heads/{bname}").returncode == 0
        or _git(proj, "rev-parse", "--verify", "--quiet", f"refs/remotes/origin/{bname}").returncode == 0
    )


def _github_api_get(url: str, token: str, timeout: int = 12) -> Any:
    import urllib.request

    req = urllib.request.Request(
        url,
        headers={
            "Authorization": f"Bearer {token}",
            "Accept": "application/vnd.github+json",
            "User-Agent": "tesla-key-esp32-pr-gates",
        },
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def fetch_pr(proj: str, selector: str = "", expected_base: str = "") -> tuple[int, str, str]:
    """Return (rc, head_sha, body). rc: 0=found, 1=no open PR (empty selector), 2=error."""
    slug = origin_github_slug(proj)
    if not slug:
        return 2, "", ""
    fields = "body,headRefOid,baseRefOid" if expected_base else "body,headRefOid"
    data: Any = None
    if shutil.which("gh"):
        env = {**os.environ, "GH_HOST": "github.com", "GH_REPO": f"github.com/{slug}"}
        try:
            if selector:
                if not re.fullmatch(r"[0-9]+", selector):
                    return 2, "", ""
                r = _run_cmd(["gh", "pr", "view", selector, "--json", fields], cwd=proj, env=env, timeout=30)
                if r.returncode != 0:
                    return 2, "", ""
                data = json.loads(r.stdout)
            else:
                branch = current_branch(proj)
                if not branch:
                    return 2, "", ""
                r = _run_cmd(
                    ["gh", "pr", "list", "--head", branch, "--state", "open", "--json", "number,body,headRefOid"],
                    cwd=proj, env=env, timeout=30,
                )
                if r.returncode != 0:
                    return 2, "", ""
                items = json.loads(r.stdout)
                if not isinstance(items, list):
                    return 2, "", ""
                if len(items) == 0:
                    return 1, "", ""
                if len(items) != 1:
                    return 2, "", ""
                data = items[0]
        except Exception:
            return 2, "", ""
    else:
        tok = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""
        if not tok or not TOKEN_RE.fullmatch(tok):
            return 2, "", ""
        try:
            if selector:
                if not re.fullmatch(r"[0-9]+", selector):
                    return 2, "", ""
                data = _github_api_get(f"https://api.github.com/repos/{slug}/pulls/{selector}", tok)
            else:
                branch = current_branch(proj)
                if not branch:
                    return 2, "", ""
                owner = slug.split("/", 1)[0]
                items = _github_api_get(f"https://api.github.com/repos/{slug}/pulls?head={owner}:{branch}&state=open", tok)
                if not isinstance(items, list):
                    return 2, "", ""
                if len(items) == 0:
                    return 1, "", ""
                if len(items) != 1:
                    return 2, "", ""
                data = items[0]
        except Exception:
            return 2, "", ""

    if not isinstance(data, dict):
        return 2, "", ""
    head = data.get("headRefOid") or (data.get("head") or {}).get("sha") or ""
    base = data.get("baseRefOid") or (data.get("base") or {}).get("sha") or ""
    if expected_base and base != expected_base:
        return 2, "", ""
    body = "" if data.get("body") is None else data.get("body")
    if not isinstance(head, str) or not SHA40_CI_RE.fullmatch(head) or not isinstance(body, str) or "\x00" in body:
        return 2, "", ""
    return 0, head, body


def extract_changed_pages(pages: Any, expected: int) -> list[str] | None:
    if not isinstance(expected, int) or isinstance(expected, bool) or not 0 <= expected <= 3000:
        return None
    if not isinstance(pages, list):
        return None
    if pages and all(isinstance(x, dict) for x in pages):
        pages = [pages]
    recs: list[dict[str, Any]] = []
    for p in pages:
        if not isinstance(p, list) or len(p) > 100:
            return None
        for r in p:
            if not isinstance(r, dict):
                return None
            recs.append(r)
    if len(recs) != expected:
        return None
    paths: list[str] = []
    seen: set[str] = set()
    for r in recs:
        vals = [r.get("filename")] + ([r.get("previous_filename")] if r.get("previous_filename") is not None else [])
        for val in vals:
            if not isinstance(val, str) or not val or "\n" in val or "\x00" in val:
                return None
            pp = PurePosixPath(val)
            if pp.is_absolute() or ".." in pp.parts:
                return None
            if val not in seen:
                seen.add(val)
                paths.append(val)
    return paths


def write_changed_pages_envelope(pages: Any, expected: int, out_file: str) -> bool:
    if not out_file or not isinstance(expected, int) or isinstance(expected, bool) or not 0 <= expected <= 3000:
        return False
    if not isinstance(pages, list):
        return False
    out = Path(out_file)
    if out.is_symlink():
        return False
    out.write_text(json.dumps({"expected": expected, "pages": pages}), encoding="utf-8")
    return True


def pr_changed_files(proj: str, selector: str = "", pages_out: str = "") -> list[str] | None:
    slug = origin_github_slug(proj)
    if not slug:
        return None
    if shutil.which("gh"):
        env = {**os.environ, "GH_HOST": "github.com", "GH_REPO": f"github.com/{slug}"}
        try:
            cmd = ["gh", "pr", "view"]
            if selector:
                if not re.fullmatch(r"[0-9]+", selector):
                    return None
                cmd.append(selector)
            cmd += ["--json", "number,changedFiles"]
            r = _run_cmd(cmd, cwd=proj, env=env, timeout=30)
            if r.returncode != 0:
                return None
            meta = json.loads(r.stdout)
            number = meta.get("number")
            expected = meta.get("changedFiles")
            if type(number) is not int or number <= 0 or type(expected) is not int or not 0 <= expected <= 3000:
                return None
            r2 = _run_cmd(
                ["gh", "api", "--hostname", "github.com", "--paginate", "--slurp", f"repos/{slug}/pulls/{number}/files?per_page=100"],
                cwd=proj, env=env, timeout=60,
            )
            if r2.returncode != 0:
                return None
            pages = json.loads(r2.stdout)
        except Exception:
            return None
    else:
        tok = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""
        if not tok or not TOKEN_RE.fullmatch(tok) or not selector or not re.fullmatch(r"[0-9]+", selector):
            return None
        try:
            meta = _github_api_get(f"https://api.github.com/repos/{slug}/pulls/{selector}", tok)
            expected = meta.get("changed_files")
            if type(expected) is not int or not 0 <= expected <= 3000:
                return None
            deadline = time.monotonic() + 60.0
            pages = []
            retrieved = 0
            page = 1
            while True:
                if time.monotonic() >= deadline or page > 30:
                    return None
                page_items = _github_api_get(f"https://api.github.com/repos/{slug}/pulls/{selector}/files?per_page=100&page={page}", tok)
                if not isinstance(page_items, list) or len(page_items) > 100:
                    return None
                pages.append(page_items)
                retrieved += len(page_items)
                if retrieved > expected:
                    return None
                if retrieved == expected:
                    break
                if len(page_items) != 100:
                    return None
                page += 1
        except Exception:
            return None

    if pages_out and not write_changed_pages_envelope(pages, expected, pages_out):
        return None
    return extract_changed_pages(pages, expected)


def _block(msg: str) -> int:
    sys.stderr.write(f"BLOCKED: {msg}\n")
    return 2


def run_check_gate(argv: list[str]) -> int:
    canonical_root = str(_HOOK_DIR.parents[1])
    body_file = os.environ.get("AGENT_PR_BODY_FILE", "")
    head_sha = os.environ.get("AGENT_PR_HEAD_SHA", "")
    files_file = os.environ.get("AGENT_CHANGED_FILES_FILE", "")
    pages_file = os.environ.get("AGENT_CHANGED_FILES_PAGES_FILE", "")
    selector = os.environ.get("AGENT_PR_SELECTOR", "")
    requested_root = os.environ.get("AGENT_PROJECT_DIR") or os.environ.get("PROJECT_DIR") or canonical_root
    payload_file = ""
    event_head = ""
    event_base = ""
    force_check = os.environ.get("AGENT_POLICY_CI", "0") == "1"
    allow_discovery = not force_check

    i = 0
    while i < len(argv):
        a = argv[i]
        if a in {"--body-file", "--head-sha", "--changed-files-file", "--changed-files-pages-file", "--pr", "--project-dir", "--payload-file", "--expected-head", "--expected-base"}:
            if i + 1 >= len(argv):
                return 2
            val = argv[i + 1]
            if a == "--body-file":
                body_file = val
            elif a == "--head-sha":
                head_sha = val
            elif a == "--changed-files-file":
                files_file = val
            elif a == "--changed-files-pages-file":
                pages_file = val
            elif a == "--pr":
                selector = val
                force_check = True
            elif a == "--project-dir":
                requested_root = val
            elif a == "--payload-file":
                payload_file = val
            elif a == "--expected-head":
                if not SHA40_RE.fullmatch(val):
                    return 2
                event_head = val
            elif a == "--expected-base":
                if not SHA40_RE.fullmatch(val):
                    return 2
                event_base = val
            i += 2
        elif a == "--check":
            force_check = True
            i += 1
        elif a == "--no-discovery":
            allow_discovery = False
            i += 1
        else:
            return _block(f"unknown PR-gate argument: {a}")

    top = _git(canonical_root, "rev-parse", "--show-toplevel")
    root = top.stdout.strip() if top.returncode == 0 and top.stdout.strip() else canonical_root
    if not workdir_matches(root, requested_root):
        return _block("requested PR-gate project is not this tesla-key-esp32 worktree.")
    os.chdir(root)

    payload_raw = ""
    payload_expected = False
    if payload_file:
        payload_expected = True
        raw_bytes = _read_regular_no_symlink(payload_file)
        if raw_bytes is None:
            return _block("hook payload file is missing, unreadable, or a symlink.")
        payload_raw = raw_bytes.decode("utf-8", errors="strict")
    elif not force_check and not (body_file or head_sha or files_file or pages_file):
        payload_expected = True
        payload_raw = sys.stdin.read()
    if payload_expected and not payload_raw:
        return _block("empty hook payload cannot prove that no protected PR action is present.")

    kind = ""
    spec = ""
    expected_head = ""
    payload_cwd = ""
    if payload_raw:
        try:
            payload = json.loads(payload_raw)
            if not isinstance(payload, dict):
                raise ValueError("not object")
            merge_res = merge_payload.classify(payload)
        except Exception:
            return _block("malformed hook JSON or payload schema.")

        if merge_res["action"]:
            if merge_res["error"]:
                return _block(merge_res["error"])
            if not re.fullmatch(r"[0-9]+", merge_res["selector"]):
                return _block("merge must name one numeric PR.")
            if not SHA40_RE.fullmatch(merge_res["expected_head"]):
                return _block("merge must bind one full lowercase 40-hex head SHA.")
            if not merge_res["cwd"] or not workdir_matches(root, merge_res["cwd"]):
                return _block("merge execution cwd is outside this worktree.")
            if merge_res["host"] != "github.com" or merge_res["repo"] != REPO_SLUG:
                return _block("merge target must be exactly github.com/0Bu/tesla-key-esp32.")
            kind = "merge"
            selector = merge_res["selector"]
            expected_head = merge_res["expected_head"]
        else:
            try:
                tool, args, payload_cwd = merge_payload.extract_payload(payload)
            except ValueError as exc:
                msg = str(exc)
                if msg in STATIC_PR_GATE_REASONS:
                    return _block(msg)
                return _block("malformed hook JSON or payload schema.")
            commands = [args.get(k) for k in ("command", "cmd", "CommandLine", "commandline") if args.get(k) not in (None, "")]
            if any(not isinstance(x, str) for x in commands) or len(dict.fromkeys(commands)) > 1:
                return _block("conflicting or non-string command/cmd fields")
            cmd = commands[0] if commands else ""
            if tool in merge_payload.SHELL_TOOLS:
                if not cmd:
                    return _block("shell hook payload has no command.")
                records = merge_payload.bash_actions(cmd)
                if any(r.startswith("merge\t") for r in records):
                    return _block("merge-like shell action is not the exact canonical merge command.")
                publish = [r for r in records if r.startswith(("create\t", "push\t"))]
                if len(publish) > 1:
                    return _block("multiple PR publish actions are not atomic.")
                if len(publish) == 1:
                    kind, spec = publish[0].split("\t", 1)
                    if spec.startswith("__GATE_UNSAFE_"):
                        return _block("PR create/push must be a standalone, statically bound command.")
            elif tool == "call_mcp_tool" or tool.startswith("mcp__"):
                # Already classified above by merge_payload.classify().
                pass
            else:
                if re.search(r"(?:^|[;&|\s])(?:git\s+push|gh\s+pr\s+(?:create|merge))", cmd):
                    return _block("unsupported or suffix-manipulated tool name carries a protected PR action.")
            if kind and (not payload_cwd or not workdir_matches(root, payload_cwd)):
                return _block("PR publish execution cwd is missing or outside this worktree.")

    if body_file or head_sha or files_file or pages_file:
        force_check = True
        if not body_file or _read_regular_no_symlink(body_file) is None:
            return _block("AGENT_PR_BODY_FILE is missing, unreadable, or a symlink.")
        if not files_file or _read_regular_no_symlink(files_file) is None:
            return _block("AGENT_CHANGED_FILES_FILE is missing, unreadable, or a symlink.")
        if pages_file and _read_regular_no_symlink(pages_file) is None:
            return _block("AGENT_CHANGED_FILES_PAGES_FILE is missing, unreadable, or a symlink.")
        if not SHA40_CI_RE.fullmatch(head_sha):
            return _block("AGENT_PR_HEAD_SHA must be one full 40-hex SHA.")
        kind = "check"

    if force_check and not kind:
        kind = "check"
    if not kind:
        return 0

    if event_base:
        if not (kind == "check" and selector and event_head):
            return _block("event base is not an ancestor of the trusted policy checkout.")
        if _git(root, "merge-base", "--is-ancestor", f"{event_base}^{{commit}}", "HEAD").returncode != 0:
            return _block("event base is not an ancestor of the trusted policy checkout.")

    if origin_github_slug(root) != REPO_SLUG:
        return _block("protected PR actions require the exact github.com/0Bu/tesla-key-esp32 origin.")

    if os.environ.get("GH_HOST", "") not in {"", "github.com"}:
        return _block("inherited GH_HOST targets a foreign GitHub host.")
    if os.environ.get("GH_REPO", "") not in {"", REPO_SLUG, f"github.com/{REPO_SLUG}"}:
        return _block("inherited GH_REPO targets a foreign repository.")

    fetched_snapshot: tuple[str, str] | None = None
    with tempfile.TemporaryDirectory(prefix="pr-gates-") as tmpdir:
        if kind == "create":
            try:
                body = merge_payload.pr_create_body(spec, payload_cwd)
            except Exception:
                return _block("gh pr create needs one literal --body/--body-file source.")
            anchor = full_head_sha(root)
            if not anchor:
                return 2
            if not record_ok(body, "skill-audit", anchor):
                return _block(f"gh pr create requires one current top-level $skill-audit record for {anchor}.")
            if not record_ok(body, "pr-hygiene", anchor):
                return _block(f"gh pr create requires one current top-level $pr-hygiene record for {anchor}.")
        elif kind == "push":
            if push_is_branch_delete(spec, root):
                return 0
            anchor = push_head_sha(spec, root)
            if not anchor:
                return _block("git push must publish only current HEAD to the current branch on origin.")
            rc, pr_head, body = fetch_pr(root, "")
            if rc == 1:
                return 0
            if rc != 0:
                return _block("existing-PR state is unreadable; PR gates fail closed.")
            if not SHA40_CI_RE.fullmatch(pr_head):
                return 2
            if not record_ok(body, "skill-audit", anchor):
                return _block(f"git push to an open PR requires one current top-level $skill-audit record for {anchor}.")
            if not record_ok(body, "pr-hygiene", anchor):
                return _block(f"git push to an open PR requires one current top-level $pr-hygiene record for {anchor}.")
        elif kind in {"merge", "check"}:
            if not (body_file or head_sha or files_file):
                if not allow_discovery:
                    return _block("PR inputs are absent and network discovery is disabled.")
                rc, head_sha, body = fetch_pr(root, selector, event_base)
                if rc != 0:
                    return _block("PR body/head discovery failed closed.")
                fetched_snapshot = (head_sha, body)
                pages_file = os.path.join(tmpdir, "files-pages.json")
                changed = pr_changed_files(root, selector, pages_file)
                if changed is None:
                    return _block("paginated changed-file discovery failed or was truncated.")
                body_file = os.path.join(tmpdir, "body.md")
                files_file = os.path.join(tmpdir, "files.txt")
                Path(body_file).write_text(body, encoding="utf-8")
                Path(files_file).write_text("\n".join(changed), encoding="utf-8")
            if not SHA40_CI_RE.fullmatch(head_sha):
                return _block("discovered PR head is not a full commit SHA.")
            if event_head and head_sha != event_head:
                return _block("the PR head changed after this check was requested.")
            if kind == "merge":
                local_head = full_head_sha(root)
                if local_head != head_sha or expected_head != head_sha.lower():
                    return _block("canonical merge expected-head, PR head, and local HEAD differ.")

            raw_files = _read_regular_no_symlink(files_file)
            if raw_files is None:
                return _block("changed-files input is malformed or exceeds the rename-expanded limit.")
            changed_lines = raw_files.decode("utf-8", errors="strict").splitlines()
            if len(changed_lines) > 6000:
                return _block("changed-files input is malformed or exceeds the rename-expanded limit.")
            for val in changed_lines:
                pp = PurePosixPath(val)
                if not val or "\x00" in val or pp.is_absolute() or ".." in pp.parts:
                    return _block("changed-files input is malformed or exceeds the rename-expanded limit.")

            raw_body = _read_regular_no_symlink(body_file)
            if raw_body is None:
                return 2
            body = raw_body.decode("utf-8", errors="strict")

            if not is_renovate_maintenance_pr(changed_lines, pages_file):
                for gate_key in ("local-checks", "project-review", "pr-hygiene", "skill-audit"):
                    if not record_ok(body, gate_key, head_sha):
                        return _block(f"merge/check requires one current top-level ${gate_key} record for {head_sha}.")
                if is_feature_docs_relevant(changed_lines) and not record_ok(body, "feature-docs", head_sha):
                    return _block(f"feature-relevant merge/check requires one current top-level $feature-docs record for {head_sha}.")
                if is_vehicle_command_relevant(changed_lines) and not record_ok(body, "vehicle-command-audit", head_sha):
                    return _block(f"vehicle-command-relevant merge/check requires one current top-level $vehicle-command-audit record for {head_sha}.")
        else:
            return _block("internal PR-gate action classification failed.")

    if event_head and selector and fetched_snapshot is not None:
        rc2, latest_head, latest_body = fetch_pr(root, selector, event_base)
        if rc2 != 0:
            return 2
        if (latest_head, latest_body) != fetched_snapshot:
            return _block("PR head or body changed during this check.")

    if any(k in payload_raw for k in ('"conversationId"', '"workspacePaths"', '"toolCall"')):
        print('{"decision":"allow"}')
    else:
        print(f"agent PR gates: {kind} policy satisfied")
    return 0


def run_self_test() -> int:
    sha = "0123456789abcdef0123456789abcdef01234567"
    # N2: inline <!-- in prose must not swallow gate records below it.
    inline_body = (
        "Fixed parser handling of `<!--` comments in Markdown.\n\n"
        f"- [x] `$skill-audit` clean — PR create/push gate @ {sha}\n"
    )
    assert gate_checkbox_status(inline_body, "skill-audit") == f"checked {sha}"

    # B1: HTML blocks (<details>, <pre>, <script>, <div>) must be ignored identically to stamp-pr-gates.
    html_body = (
        "<details>\n"
        "<summary>Example</summary>\n\n"
        f"- [ ] `$skill-audit` clean — PR create/push gate @ {sha}\n"
        "</details>\n\n"
        "<div>\n"
        f"- [ ] `$pr-hygiene` clean — content gate @ {sha}\n"
        "</div>\n\n"
        f"- [x] `$skill-audit` clean — PR create/push gate @ {sha}\n"
        f"- [x] `$pr-hygiene` clean — content gate @ {sha}\n"
    )
    assert gate_checkbox_status(html_body, "skill-audit") == f"checked {sha}"
    assert gate_checkbox_status(html_body, "pr-hygiene") == f"checked {sha}"

    # B2.1: deleted conditional gates stay deleted unless explicitly passed.
    trimmed = (
        "## Summary\nDocs change.\n\n"
        "- [ ] `$local-checks` passed — pre-push verification @ <full-40-hex-sha>\n"
        "- [ ] `$skill-audit` clean — PR create/push gate @ <full-40-hex-sha>\n"
        "- [ ] `$project-review` clean — merge gate @ <full-40-hex-sha>\n"
        "- [ ] `$pr-hygiene` clean — content gate @ <full-40-hex-sha>\n"
    )
    stamped = apply_gate_stamps(trimmed, sha, ["skill-audit=clean", "pr-hygiene=clean"])
    assert "$feature-docs" not in stamped and "$vehicle-command-audit" not in stamped
    assert gate_checkbox_status(stamped, "skill-audit") == f"checked {sha}"
    stamped_with_feat = apply_gate_stamps(trimmed, sha, ["feature-docs=synced"])
    assert gate_checkbox_status(stamped_with_feat, "feature-docs") == f"checked {sha}"
    assert "$vehicle-command-audit" not in stamped_with_feat
    print("pr_gates self-test: PASS")
    return 0


def main() -> int:
    args = sys.argv[1:]
    if not args:
        return 2
    sub = args[0]
    rest = args[1:]
    if sub == "--self-test":
        return run_self_test()
    if sub == "check-gate":
        return run_check_gate(rest)
    if sub == "checkbox-status":
        if len(rest) != 1:
            return 2
        print(gate_checkbox_status(sys.stdin.read(), rest[0]))
        return 0
    if sub == "stamp":
        if len(rest) < 1:
            return 2
        try:
            out = apply_gate_stamps(sys.stdin.read(), rest[0], rest[1:])
        except ValueError as exc:
            sys.stderr.write(f"stamp-pr-gates: {exc}\n")
            return 2
        print(out)
        return 0
    if sub == "dockerfile-check":
        if len(rest) < 1:
            return 2
        mode = rest[0]
        if mode == "patch":
            return 0 if valid_dockerfile_patch(sys.stdin.read()) else 1
        if mode == "git-diff":
            return 0 if valid_dockerfile_git_diff(sys.stdin.read()) else 1
        if mode == "pages" and len(rest) == 2:
            return 0 if valid_dockerfile_digest_pages(rest[1]) else 1
        return 1
    if sub == "push-head-sha":
        if len(rest) != 2:
            return 2
        res = push_head_sha(rest[0], rest[1])
        if res is None:
            return 2
        print(res)
        return 0
    if sub == "push-is-branch-delete":
        if len(rest) != 2:
            return 2
        return 0 if push_is_branch_delete(rest[0], rest[1]) else 2
    if sub == "fetch-pr":
        if len(rest) < 2 or len(rest) > 3:
            return 2
        rc, head, body = fetch_pr(rest[0], rest[1], rest[2] if len(rest) == 3 else "")
        if rc != 0:
            return rc
        print(head)
        sys.stdout.write(body)
        return 0
    if sub == "pr-changed-files":
        if len(rest) < 2 or len(rest) > 3:
            return 2
        paths = pr_changed_files(rest[0], rest[1], rest[2] if len(rest) == 3 else "")
        if paths is None:
            return 2
        sys.stdout.write("\n".join(paths))
        return 0
    if sub == "extract-changed-pages":
        if len(rest) != 1:
            return 2
        try:
            paths = extract_changed_pages(json.load(sys.stdin), int(rest[0]))
        except Exception:
            return 1
        if paths is None:
            return 1
        sys.stdout.write("\n".join(paths))
        return 0
    if sub == "write-changed-pages-envelope":
        if len(rest) != 2:
            return 2
        try:
            ok = write_changed_pages_envelope(json.load(sys.stdin), int(rest[0]), rest[1])
        except Exception:
            return 1
        return 0 if ok else 1
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
