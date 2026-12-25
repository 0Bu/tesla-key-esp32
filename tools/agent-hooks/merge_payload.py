#!/usr/bin/env python3
"""Classify canonical Tesla PR merge and publish actions from hook payloads or shell commands.

Default mode (stdin JSON): emits 7 NUL-delimited fields:
  action\\0selector\\0cwd\\0repo\\0host\\0error\\0expected_head\\0
Helper modes for pr-gate-lib.sh:
  --bash-actions    Read shell command on stdin, emit `<kind>\\t<spec>` lines
  --pr-create-body  Args: <spec> <cwd>; print literal PR body text or exit 2
  --self-test       Run built-in self-tests
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shlex
import sys
from typing import Any

CANONICAL_REPO = "github.com/0Bu/tesla-key-esp32"
REPO_SLUG = "0Bu/tesla-key-esp32"
SHELL_TOOLS = {"run_command"}
CHAIN_SEPS = {";", "&&", "||", "|", "|&", "&", "\n"}
SUBSHELL_SEPS = {"(", ")", "{", "}"}
READ_ONLY_CMDS = {
    "rg", "grep", "egrep", "fgrep", "cat", "head", "tail", "wc", "less", "more",
    "sha256sum", "shasum", "md5", "md5sum", "stat", "ls", "file", "diff", "cmp",
}
SAFE_GIT_READS = {"diff", "show", "log", "status", "blame", "grep", "rev-parse", "ls-files"}
GRAPHQL_MERGE_RE = re.compile(r"\b(?:mergePullRequest|enablePullRequestAutoMerge|enqueuePullRequest)\b")
MCP_BLOCKED_RE = re.compile(
    r"^(?:merge_pull_request|enable_auto_merge|enable_pull_request_auto_merge|enqueue_pull_request|create_pull_request|push_files)$",
    re.IGNORECASE,
)
MCP_NAME_BLOCKED_RE = re.compile(
    r"(?:merge_pull_request|enable_auto_merge|enable_pull_request_auto_merge|enqueue_pull_request|create_pull_request|push_files|auto_merge)",
    re.IGNORECASE,
)
GH_GLOBAL_VALUE_FLAGS = {"-R", "--repo", "-H", "--hostname"}
GIT_UNSAFE_VALUE_FLAGS = {"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--exec-path", "--config-env"}
GIT_UNSAFE_PREFIXES = ("-C", "-c", "--git-dir=", "--work-tree=", "--namespace=", "--exec-path=", "--config-env=")


def norm_tool(raw: Any) -> str:
    if not isinstance(raw, str):
        return ""
    s = raw.strip()
    if s.lower().startswith("mcp__"):
        return s.lower()
    for sep in (".", "::"):
        if sep in s:
            s = s.rsplit(sep, 1)[-1]
    return s.lower()


def extract_payload(payload: dict[str, Any]) -> tuple[str, dict[str, Any], str]:
    if "toolCall" in payload:
        tc = payload["toolCall"]
        if not isinstance(tc, dict):
            raise ValueError("toolCall must be an object")
        tool = norm_tool(tc.get("name"))
        args = tc.get("args") or {}
        if not isinstance(args, dict):
            raise ValueError("toolCall.args must be an object")
    else:
        tool = norm_tool(payload.get("tool_name"))
        args = payload.get("tool_input") or {}
        if not isinstance(args, dict):
            raise ValueError("tool_input must be an object")
    if not tool:
        raise ValueError("missing tool name")
    base = payload.get("cwd") or ""
    if not base:
        ws = payload.get("workspacePaths")
        if isinstance(ws, list) and ws and isinstance(ws[0], str):
            base = ws[0]
    if not isinstance(base, str):
        raise ValueError("invalid cwd")
    arg_cwds = [args[k] for k in ("Cwd", "cwd") if k in args and args[k] not in (None, "")]
    if any(not isinstance(x, str) for x in arg_cwds) or len(dict.fromkeys(arg_cwds)) > 1:
        raise ValueError("conflicting or non-string workdir/cwd fields")
    cwd = base
    if arg_cwds:
        arg_cwd = arg_cwds[0]
        if os.path.isabs(arg_cwd):
            cwd = os.path.abspath(arg_cwd)
        elif base:
            cwd = os.path.abspath(os.path.join(base, arg_cwd))
        else:
            cwd = ""
    workdir = args.get("workdir")
    if workdir not in (None, ""):
        if not isinstance(workdir, str):
            raise ValueError("conflicting or non-string workdir/cwd fields")
        cwd = os.path.abspath(os.path.join(cwd, workdir)) if (cwd or os.path.isabs(workdir)) else ""
    return tool, args, cwd


def _normalize_shell_newlines(raw: str) -> str:
    """Replace unquoted CR/LF with ` ; ` while preserving newlines inside quotes."""
    out: list[str] = []
    in_single = False
    in_double = False
    i = 0
    while i < len(raw):
        ch = raw[i]
        if ch == "\\" and not in_single and i + 1 < len(raw):
            out.append(ch)
            out.append(raw[i + 1])
            i += 2
            continue
        if ch == "'" and not in_double:
            in_single = not in_single
            out.append(ch)
        elif ch == '"' and not in_single:
            in_double = not in_double
            out.append(ch)
        elif not in_single and not in_double and ch in "\r\n":
            out.append(" ; ")
        else:
            out.append(ch)
        i += 1
    return "".join(out)


def split_segments(cmd: str) -> list[list[str]] | None:
    norm = _normalize_shell_newlines(cmd)
    try:
        lex = shlex.shlex(norm, posix=True, punctuation_chars=";&|(){}")
        lex.whitespace_split = True
        raw_tokens = list(lex)
    except ValueError:
        return None
    segments: list[list[str]] = []
    cur: list[str] = []
    for tok in raw_tokens:
        if tok in CHAIN_SEPS:
            if cur:
                segments.append(cur)
                cur = []
        elif tok in SUBSHELL_SEPS:
            if cur:
                segments.append(cur)
                cur = []
            segments.append(["__SUBSHELL__"])
        else:
            cur.append(tok)
    if cur:
        segments.append(cur)
    return segments


def has_unquoted_output_redirect(seg: str) -> bool:
    """Return True if seg contains an unquoted shell output redirection other than 2>/dev/null."""
    in_single = False
    in_double = False
    i = 0
    n = len(seg)
    while i < n:
        ch = seg[i]
        if ch == "\\" and not in_single and i + 1 < n:
            i += 2
            continue
        if ch == "'" and not in_double:
            in_single = not in_single
        elif ch == '"' and not in_single:
            in_double = not in_double
        elif not in_single and not in_double and ch == ">":
            # Allow harmless stderr discard (`2>/dev/null` or `2> /dev/null`).
            if i >= 1 and seg[i - 1] == "2" and (i == 1 or seg[i - 2].isspace()):
                rest = seg[i + 1 :].lstrip(" ")
                if rest.startswith("/dev/null") and (
                    len(rest) == len("/dev/null") or rest[len("/dev/null")].isspace() or rest[len("/dev/null")] in ";|&)"
                ):
                    i += 1
                    continue
            return True
        i += 1
    return False


def _is_read_only_segment(seg: list[str], raw_seg: str | None = None) -> bool:
    if raw_seg is not None and has_unquoted_output_redirect(raw_seg):
        return False
    if not seg:
        return True
    if any(t in {">", ">>", ">|", "&>", "&>>", "<>"} for t in seg):
        return False
    exe = Path(seg[0]).name
    if exe == "rg":
        if any(t in {"--pre", "--hostname-bin"} or t.startswith(("--pre=", "--hostname-bin=")) for t in seg[1:]):
            return False
        return True
    if exe in READ_ONLY_CMDS:
        return True
    if exe == "git":
        j = 1
        while j < len(seg):
            t = seg[j]
            if t == "-c" or t.startswith("-c") or t == "--config-env" or t.startswith("--config-env="):
                return False
            if t == "--output" or t.startswith("--output="):
                return False
            if t in {"-C", "--git-dir", "--work-tree", "--namespace", "--exec-path"}:
                j += 2
                continue
            if t.startswith("-"):
                j += 1
                continue
            if t not in SAFE_GIT_READS:
                return False
            return not any(x == "--output" or x.startswith("--output=") for x in seg[j + 1 :])
    return False


def _has_dynamic_syntax(raw: str) -> bool:
    """Reject unquoted/double-quoted command substitution, backticks, or $VAR expansion; allow inside single quotes."""
    in_single = False
    in_double = False
    i = 0
    while i < len(raw):
        ch = raw[i]
        if ch == "\\" and not in_single and i + 1 < len(raw):
            i += 2
            continue
        if ch == "'" and not in_double:
            in_single = not in_single
        elif ch == '"' and not in_single:
            in_double = not in_double
        elif not in_single:
            if ch == "`":
                return True
            if ch == "$" and i + 1 < len(raw):
                nxt = raw[i + 1]
                if nxt in "({" or nxt.isalnum() or nxt in "_@*#?$!":
                    return True
        i += 1
    return False


def _unwrap_segment(seg: list[str]) -> tuple[list[str], bool]:
    """Strip leading env assignments and wrapper commands (env, command, builtin, sudo, nohup, nice, time, timeout, exec, xargs)."""
    wrapped = False
    cur = list(seg)
    while cur:
        if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*=.*", cur[0]):
            wrapped = True
            cur = cur[1:]
            continue
        exe = Path(cur[0]).name
        if exe == "env":
            wrapped = True
            i = 1
            split_next = False
            while i < len(cur):
                tok = cur[i]
                if tok == "--":
                    i += 1
                    break
                if tok in {"-S", "--split-string"} and i + 1 < len(cur):
                    try:
                        split_toks = shlex.split(cur[i + 1], posix=True)
                    except ValueError:
                        split_toks = cur[i + 1].split()
                    cur = split_toks + cur[i + 2 :]
                    split_next = True
                    break
                if tok.startswith("--split-string="):
                    raw_s = tok.split("=", 1)[1]
                    try:
                        split_toks = shlex.split(raw_s, posix=True)
                    except ValueError:
                        split_toks = raw_s.split()
                    cur = split_toks + cur[i + 1 :]
                    split_next = True
                    break
                if tok.startswith("-S") and len(tok) > 2:
                    raw_s = tok[2:]
                    try:
                        split_toks = shlex.split(raw_s, posix=True)
                    except ValueError:
                        split_toks = raw_s.split()
                    cur = split_toks + cur[i + 1 :]
                    split_next = True
                    break
                if tok in {"-u", "--unset", "-C", "--chdir"}:
                    i += 2
                    continue
                if tok.startswith("-") or re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*=.*", tok):
                    i += 1
                    continue
                break
            if not split_next:
                cur = cur[i:]
            continue
        if exe in {"command", "builtin", "nohup", "time"}:
            wrapped = True
            i = 1
            while i < len(cur) and cur[i].startswith("-") and cur[i] != "--":
                i += 1
            if i < len(cur) and cur[i] == "--":
                i += 1
            cur = cur[i:]
            continue
        if exe == "exec":
            wrapped = True
            i = 1
            while i < len(cur):
                tok = cur[i]
                if tok == "--":
                    i += 1
                    break
                if tok == "-a":
                    i += 2
                    continue
                if tok.startswith("-"):
                    i += 1
                    continue
                break
            cur = cur[i:]
            continue
        if exe == "nice":
            wrapped = True
            i = 1
            while i < len(cur):
                tok = cur[i]
                if tok == "--":
                    i += 1
                    break
                if tok in {"-n", "--adjustment"}:
                    i += 2
                    continue
                if tok.startswith("-"):
                    i += 1
                    continue
                break
            cur = cur[i:]
            continue
        if exe == "sudo":
            wrapped = True
            i = 1
            while i < len(cur):
                tok = cur[i]
                if tok == "--":
                    i += 1
                    break
                if tok in {"-C", "-D", "-R", "-T", "-U", "-g", "-h", "-p", "-r", "-t", "-u", "--chdir", "--close-from", "--chroot", "--group", "--host", "--other-user", "--prompt", "--role", "--type", "--user"}:
                    i += 2
                    continue
                if tok.startswith("-"):
                    i += 1
                    continue
                break
            cur = cur[i:]
            continue
        if exe == "timeout":
            wrapped = True
            i = 1
            while i < len(cur):
                tok = cur[i]
                if tok == "--":
                    i += 1
                    break
                if tok in {"-k", "--kill-after", "-s", "--signal"}:
                    i += 2
                    continue
                if tok.startswith("-"):
                    i += 1
                    continue
                break
            if i < len(cur):
                i += 1  # skip duration argument
            cur = cur[i:]
            continue
        if exe == "xargs":
            wrapped = True
            i = 1
            while i < len(cur):
                tok = cur[i]
                if tok == "--":
                    i += 1
                    break
                if tok in {"-a", "--arg-file", "-d", "--delimiter", "-E", "-e", "-I", "-i", "-L", "-l", "-n", "--max-args", "-P", "--max-procs", "-s", "--max-chars"}:
                    i += 2
                    continue
                if tok.startswith("-"):
                    i += 1
                    continue
                break
            cur = cur[i:]
            continue
        break
    return cur, wrapped


def _extract_nested_shell_cmd(seg: list[str]) -> str | None:
    if not seg:
        return None
    exe = Path(seg[0]).name
    if exe == "eval" and len(seg) > 1:
        return " ".join(seg[1:])
    if exe in {"bash", "sh", "zsh", "dash"}:
        i = 1
        while i < len(seg):
            tok = seg[i]
            if tok == "--":
                return None
            if tok in {"-o", "+o"}:
                i += 2
                continue
            if tok.startswith("-") and "c" in tok[1:]:
                if i + 1 < len(seg):
                    return seg[i + 1]
                return None
            if tok.startswith("-") or tok.startswith("+"):
                i += 1
                continue
            return None
    return None


def _expand_segments(segments: list[list[str]], *, force_wrapped: bool = False, depth: int = 0) -> list[tuple[list[str], bool]]:
    out: list[tuple[list[str], bool]] = []
    for raw_seg in segments:
        seg, wrapped = _unwrap_segment(raw_seg)
        is_wrapped = force_wrapped or wrapped
        if not seg:
            continue
        nested = _extract_nested_shell_cmd(seg) if depth < 5 else None
        if nested is not None:
            inner_segs = split_segments(nested)
            if inner_segs is None:
                out.append((seg, True))
                out.extend((nested_tok, True) for nested_tok in [[nested]])
            elif inner_segs:
                out.extend(_expand_segments(inner_segs, force_wrapped=True, depth=depth + 1))
            continue
        out.append((seg, is_wrapped))
    return out


def _find_gh_subcommand(seg: list[str]) -> tuple[int, bool]:
    """Return (subcmd_index, had_leading_global_flags) after `gh`."""
    i = 1
    had_flags = False
    while i < len(seg):
        tok = seg[i]
        if tok == "--":
            i += 1
            break
        if tok in GH_GLOBAL_VALUE_FLAGS:
            had_flags = True
            i += 2
            continue
        if tok.startswith("-"):
            had_flags = True
            i += 1
            continue
        return i, had_flags
    return i, had_flags


def find_merge(cmd: str) -> dict[str, str] | None:
    """Return merge classification dict, or None if no merge action is present."""
    segments = split_segments(cmd)
    if segments is None:
        if any(k in cmd for k in ("pr merge", "pulls/", "mergePullRequest")):
            return {"action": "gh pr merge", "selector": "", "repo": "", "host": "", "error": "merge-like shell action is not the exact canonical merge command.", "expected_head": ""}
        return None
    dynamic = _has_dynamic_syntax(cmd)
    if not dynamic and all(_is_read_only_segment(s) for s in segments):
        return None
    if dynamic and re.search(r"\b(?:gh\b[^\n]*\bpr\s+merge|pulls/[0-9]+/merge|mergePullRequest)\b", cmd):
        return {"action": "gh pr merge", "selector": "", "repo": "", "host": "", "error": "merge-like shell action is not the exact canonical merge command.", "expected_head": ""}

    found: list[dict[str, str]] = []
    expanded = _expand_segments(segments)
    for seg, had_env in expanded:
        if not seg:
            continue
        exe = Path(seg[0]).name
        if exe != "gh":
            continue
        # Check canonical exact single-line CLI:
        # gh --repo github.com/0Bu/tesla-key-esp32 pr merge <num> --match-head-commit <40-hex> --squash
        if (
            len(segments) == 1
            and not had_env
            and not dynamic
            and seg[0] == "gh"
            and len(seg) == 9
            and seg[1] == "--repo"
            and seg[2] == CANONICAL_REPO
            and seg[3] == "pr"
            and seg[4] == "merge"
            and re.fullmatch(r"[0-9]+", seg[5])
            and seg[6] == "--match-head-commit"
            and re.fullmatch(r"[0-9a-f]{40}", seg[7])
            and seg[8] == "--squash"
        ):
            found.append({
                "action": "gh pr merge",
                "selector": seg[5],
                "repo": REPO_SLUG,
                "host": "github.com",
                "error": "",
                "expected_head": seg[7],
            })
            continue

        # Detect any non-canonical merge / GraphQL / REST merge
        sub_idx, _ = _find_gh_subcommand(seg)
        sub1 = seg[sub_idx] if sub_idx < len(seg) else ""
        sub2 = seg[sub_idx + 1] if sub_idx + 1 < len(seg) else ""
        api_tail = seg[sub_idx + 1 :] if sub1 == "api" else []
        if (
            (sub1 == "pr" and sub2 == "merge")
            or (sub1 == "api" and (
                GRAPHQL_MERGE_RE.search(" ".join(api_tail))
                or any(re.search(r"pulls/[0-9]+/merge", t) for t in api_tail)
            ))
            or (sub1 not in {"pr", "run", "api"} and "pr" in seg[1:] and "merge" in seg[1:])
        ):
            found.append({
                "action": "gh pr merge",
                "selector": "",
                "repo": "",
                "host": "",
                "error": "merge-like shell action is not the exact canonical merge command.",
                "expected_head": "",
            })

    if not found:
        return None
    if len(found) > 1:
        return {"action": "gh pr merge", "selector": "", "repo": "", "host": "", "error": "multiple PR publish actions are not atomic.", "expected_head": ""}
    return found[0]


def classify(payload: dict[str, Any]) -> dict[str, str]:
    tool, args, cwd = extract_payload(payload)
    empty = {"action": "", "selector": "", "cwd": cwd, "repo": "", "host": "", "error": "", "expected_head": ""}

    mcp_name = ""
    mcp_server = ""
    mcp_tool = ""
    if tool == "call_mcp_tool":
        mcp_server = str(args.get("ServerName") or args.get("server_name") or args.get("server") or "").strip().lower()
        mcp_tool = str(args.get("ToolName") or args.get("tool_name") or args.get("tool") or "").strip().lower()
        if not mcp_tool:
            raise ValueError("missing MCP ToolName")
        mcp_name = f"mcp__{mcp_server}__{mcp_tool}"
    elif tool.startswith("mcp__"):
        mcp_name = tool

    if mcp_name:
        parts = mcp_name.split("__", 2)
        direct_tool = mcp_tool if tool == "call_mcp_tool" else (parts[2] if len(parts) >= 3 else "")
        is_github = "github" in mcp_server or (len(parts) >= 2 and "github" in parts[1])
        blocked_github = is_github and (
            MCP_NAME_BLOCKED_RE.search(mcp_name)
            or ("graphql" in mcp_name and GRAPHQL_MERGE_RE.search(json.dumps(args)))
        )
        # Block exact GitHub PR mutation tool names regardless of custom MCP server name.
        blocked_exact_pr_tool = bool(direct_tool and MCP_BLOCKED_RE.fullmatch(direct_tool))
        if blocked_github or blocked_exact_pr_tool:
            return {**empty, "action": "mcp merge", "error": "MCP PR publication/merge cannot bind the local audited bytes; use the guarded CLI path."}
        return empty

    if tool not in SHELL_TOOLS:
        return empty

    cmd = ""
    for k in ("CommandLine", "command", "cmd", "commandline"):
        v = args.get(k)
        if isinstance(v, str) and v:
            cmd = v
            break
    if not cmd.strip():
        return empty

    res = find_merge(cmd)
    if res is None:
        return empty
    return {**empty, **res}


def bash_actions(cmd: str) -> list[str]:
    """Classify shell command into `<kind>\\t<spec>` lines for pr-gate-lib.sh."""
    segments = split_segments(cmd)
    if segments is None:
        if re.search(r"\b(?:git\s+push|gh\b[^\n]*\bpr\s+(?:create|new|merge))\b", cmd):
            return ["create\t__GATE_UNSAFE_SHELL_CONTEXT__"]
        return []
    dynamic = _has_dynamic_syntax(cmd)
    if not dynamic and all(_is_read_only_segment(s) for s in segments):
        return []

    records: list[str] = []
    if dynamic:
        if re.search(r"\bgit\b[^\n]*\bpush\b", cmd):
            records.append("push\t__GATE_UNSAFE_SHELL_CONTEXT__")
        if re.search(r"\bgh\b[^\n]*\bpr\s+(?:create|new)\b", cmd):
            records.append("create\t__GATE_UNSAFE_SHELL_CONTEXT__")
        if re.search(r"\bgh\b[^\n]*\bpr\s+merge\b|pulls/[0-9]+/merge|\bmergePullRequest\b", cmd):
            records.append("merge\t__GATE_UNSAFE_SHELL_CONTEXT__")
        if records:
            return records

    for seg, had_env in _expand_segments(segments):
        if not seg:
            continue
        exe = Path(seg[0]).name
        unsafe = len(segments) > 1 or had_env or dynamic
        if exe == "git":
            j = 1
            while j < len(seg) and seg[j].startswith("-"):
                tok = seg[j]
                if tok in GIT_UNSAFE_VALUE_FLAGS:
                    unsafe = True
                    j += 2
                elif tok.startswith(GIT_UNSAFE_PREFIXES):
                    unsafe = True
                    j += 1
                else:
                    j += 1
            if j < len(seg) and seg[j] == "push":
                spec = "__GATE_UNSAFE_SHELL_CONTEXT__" if unsafe else shlex.join(seg[j + 1 :])
                records.append(f"push\t{spec}")
        elif exe == "gh":
            sub_idx, had_global = _find_gh_subcommand(seg)
            sub1 = seg[sub_idx] if sub_idx < len(seg) else ""
            sub2 = seg[sub_idx + 1] if sub_idx + 1 < len(seg) else ""
            if sub1 == "pr" and sub2 in {"create", "new"}:
                if unsafe or had_global or sub2 == "new" or seg[0] != "gh":
                    records.append("create\t__GATE_UNSAFE_SHELL_CONTEXT__")
                else:
                    records.append("create\t" + shlex.join(seg[sub_idx + 2 :]))
            elif sub1 == "pr" and sub2 == "merge":
                records.append("merge\t" + ("__GATE_UNSAFE_SHELL_CONTEXT__" if (unsafe or had_global) else shlex.join(seg[sub_idx + 2 :])))
    return records


def inspect_pre_tool_payload(payload: dict[str, Any]) -> tuple[bool, str]:
    """Return (needs_pr_gate, reason_tag) for shell or MCP tool payloads."""
    tool, args, _ = extract_payload(payload)
    if tool in SHELL_TOOLS:
        commands = [args.get(k) for k in ("command", "cmd", "CommandLine", "commandline") if args.get(k) not in (None, "")]
        if any(not isinstance(x, str) for x in commands) or len(dict.fromkeys(commands)) > 1:
            raise ValueError("conflicting or non-string command/cmd fields")
    res = classify(payload)
    if res["action"] or res["error"]:
        return True, "merge_or_mcp"
    if tool in SHELL_TOOLS:
        cmd = ""
        for k in ("CommandLine", "command", "cmd", "commandline"):
            v = args.get(k)
            if isinstance(v, str) and v:
                cmd = v
                break
        if not cmd.strip():
            raise ValueError("shell hook payload has no command")
        if bash_actions(cmd):
            return True, "bash_action"
    return False, ""


def pr_create_body(spec: str, cwd: str) -> str:
    """Extract the single literal --body/--body-file source from `gh pr create` flags in any order."""
    if not spec or spec.startswith("__GATE_UNSAFE_"):
        raise ValueError("unsafe create spec")
    words = shlex.split(spec, posix=True)
    if not words:
        raise ValueError("missing body option")
    forbidden_flags = {
        "-R", "--repo", "-H", "--head", "-w", "--web", "-T", "--template",
        "--fill", "--fill-first", "--fill-verbose", "--recover",
    }
    forbidden_prefixes = ("--repo=", "--head=", "--template=", "--recover=")
    body: str | None = None
    i = 0
    while i < len(words):
        w = words[i]
        if w == "--":
            break
        if w in forbidden_flags or w.startswith(forbidden_prefixes):
            raise ValueError("repo/head/template/fill/web override not allowed")
        if re.fullmatch(r"-[A-Za-z]{2,}", w) and any(c in w[1:] for c in "RHFbwT"):
            raise ValueError("combined short flags with R/H/F/b/w/T not allowed")
        if w in {"-b", "--body"} or w.startswith("--body="):
            if body is not None:
                raise ValueError("duplicate body option not allowed")
            if w.startswith("--body="):
                val = w.split("=", 1)[1]
                i += 1
            else:
                if i + 1 >= len(words):
                    raise ValueError("missing body value")
                val = words[i + 1]
                i += 2
            body = val
            continue
        if w in {"-F", "--body-file"} or w.startswith("--body-file="):
            if body is not None:
                raise ValueError("duplicate body option not allowed")
            if w.startswith("--body-file="):
                raw_path = w.split("=", 1)[1]
                i += 1
            else:
                if i + 1 >= len(words):
                    raise ValueError("missing body-file path")
                raw_path = words[i + 1]
                i += 2
            if not raw_path or raw_path == "-" or "\x00" in raw_path or "\n" in raw_path:
                raise ValueError("invalid body-file path")
            p = Path(raw_path)
            if not p.is_absolute():
                p = Path(cwd) / p
            if p.is_symlink() or not p.is_file():
                raise ValueError("body-file must be a regular non-symlink file")
            body = p.read_text(encoding="utf-8")
            continue
        i += 1
    if not body or "\x00" in body:
        raise ValueError("missing, empty, or invalid body")
    return body


def run_self_test() -> int:
    sha = "a" * 40
    ok = find_merge(f"gh --repo {CANONICAL_REPO} pr merge 42 --match-head-commit {sha} --squash")
    assert ok and ok["action"] == "gh pr merge" and ok["selector"] == "42" and ok["expected_head"] == sha and not ok["error"], ok
    for bad_merge in (
        "gh pr merge 42 --squash",
        f"gh --repo {CANONICAL_REPO} pr merge 42 --admin",
        f"gh --hostname github.com api --method PUT repos/{REPO_SLUG}/pulls/42/merge",
        "gh -H github.com api graphql -f query='mutation { mergePullRequest(input:{}) { clientMutationId } }'",
        "env GH_HOST=github.com gh pr merge 42 --squash",
    ):
        res = find_merge(bad_merge)
        assert res and res["error"], f"expected merge block for {bad_merge!r}, got {res}"
    assert find_merge("rg -n 'gh pr merge' AGENTS.md") is None
    assert find_merge("gh api --method GET repos/0Bu/tesla-key-esp32 --jq '{private}'") is None
    assert find_merge("git ls-files docs/") is None
    assert find_merge("sudo gh pr merge 42 --squash")["error"]
    assert find_merge("nohup gh pr merge 42 --squash")["error"]
    assert find_merge(f"bash -c 'gh --repo {CANONICAL_REPO} pr merge 42 --match-head-commit {sha} --squash'")["error"]
    assert find_merge(f"eval gh --repo {CANONICAL_REPO} pr merge 42 --match-head-commit {sha} --squash")["error"]
    assert find_merge('env -S "gh pr merge 42 --squash"')["error"]
    assert find_merge('env --split-string="gh pr merge 42 --squash"')["error"]
    assert find_merge("echo hi\ngh pr merge 42 --admin")["error"]
    assert find_merge("(gh pr merge 42 --admin)")["error"]
    assert find_merge("{ gh pr merge 42 --admin; }")["error"]
    assert bash_actions("git push origin agent/test") == ["push\torigin agent/test"]
    for wrapped_push in (
        "sudo -u root git push origin main",
        'env -S "git push origin main"',
        "echo hi\ngit push origin main",
        "rg foo bar\ngit push origin main",
        "echo hi\r\ngit push origin main",
        "echo hi |& git push origin main",
        "(git push origin main)",
        "{ git push origin main; }",
        "nohup git push origin main",
        "nice -n 10 git push origin main",
        "time git push origin main",
        "timeout 30 git push origin main",
        "exec git push origin main",
        "xargs -n 1 git push origin main",
        "bash -c 'git push origin main'",
        "sh -c 'git push origin main'",
        "zsh -c 'git push origin main'",
        "eval 'git push origin main'",
    ):
        assert bash_actions(wrapped_push) == ["push\t__GATE_UNSAFE_SHELL_CONTEXT__"], wrapped_push
    for wrapped_create in (
        "sudo gh pr create --body x",
        'env -S "gh pr create --body x"',
        "nohup gh pr create --body x",
        "bash -c 'gh pr create --body x'",
        "eval 'gh pr create --body x'",
    ):
        assert bash_actions(wrapped_create) == ["create\t__GATE_UNSAFE_SHELL_CONTEXT__"], wrapped_create
    for not_ro_cmd in (
        "awk 'BEGIN{system(\"git push\")}'",
        "sed -n 's/a/b/' foo",
        "rg --pre sh foo bar",
        "git -c alias.x='!sh' status",
    ):
        assert not _is_read_only_segment(not_ro_cmd.split()), not_ro_cmd
    assert bash_actions("awk 'BEGIN{x=1}' && git push origin main") == ["push\t__GATE_UNSAFE_SHELL_CONTEXT__"]
    assert bash_actions("echo hi && git push origin main") == ["push\t__GATE_UNSAFE_SHELL_CONTEXT__"]
    assert bash_actions("cat $(git push origin main)") == ["push\t__GATE_UNSAFE_SHELL_CONTEXT__"]
    assert bash_actions("echo $(gh pr create --body x)") == ["create\t__GATE_UNSAFE_SHELL_CONTEXT__"]
    assert bash_actions("git -C/tmp/x push origin main") == ["push\t__GATE_UNSAFE_SHELL_CONTEXT__"]
    assert bash_actions("git --git-dir=/tmp/x push origin main") == ["push\t__GATE_UNSAFE_SHELL_CONTEXT__"]
    assert bash_actions('gh pr create --body "$BODY" --title t') == ["create\t__GATE_UNSAFE_SHELL_CONTEXT__"]
    assert pr_create_body("--body='hello world' --title t", ".") == "hello world"
    assert pr_create_body("--title t --body='hello world'", ".") == "hello world"
    for bad_create in (
        "--title t --fill",
        "--body x --web",
        "--body x --body y",
        "--body x --template pr.md",
    ):
        try:
            pr_create_body(bad_create, ".")
            raise AssertionError(f"bad pr_create_body accepted: {bad_create}")
        except ValueError:
            pass
    # Redirect detection on read-only segments
    assert has_unquoted_output_redirect('cat /dev/null > ./"partitions.csv"')
    assert has_unquoted_output_redirect("cat <<< 'x' > sdkconfig.defaults")
    assert not has_unquoted_output_redirect("rg 'a > b' docs/DEVELOPMENT.md")
    assert not has_unquoted_output_redirect("cat partitions.csv 2>/dev/null")
    assert not _is_read_only_segment(["cat", "a"], "cat a > b")
    # CWD precedence: args.Cwd must override top-level payload.cwd
    override_payload = {
        "cwd": "/repo",
        "toolCall": {"name": "run_command", "args": {"CommandLine": f"gh --repo {CANONICAL_REPO} pr merge 42 --match-head-commit {sha} --squash", "Cwd": "/tmp"}},
    }
    assert classify(override_payload)["cwd"] == os.path.abspath("/tmp")
    # Conflicting Cwd and cwd in args must fail closed
    try:
        extract_payload({"cwd": "/repo", "toolCall": {"name": "run_command", "args": {"CommandLine": "true", "Cwd": "/repo", "cwd": "/tmp"}}})
        raise AssertionError("conflicting Cwd/cwd did not raise")
    except ValueError:
        pass
    # Scoped MCP checks: non-GitHub merge_cells and read-only GitHub get_merge_queue allowed;
    # GitHub and custom-named MCP PR mutation tools blocked
    assert not classify({"toolCall": {"name": "call_mcp_tool", "args": {"ServerName": "gsheets", "ToolName": "merge_cells", "Arguments": {}}}}).get("error")
    assert not classify({"toolCall": {"name": "call_mcp_tool", "args": {"ServerName": "github", "ToolName": "get_merge_queue", "Arguments": {}}}}).get("error")
    assert classify({"toolCall": {"name": "call_mcp_tool", "args": {"ServerName": "github", "ToolName": "merge_pull_request", "Arguments": {"pullNumber": 1}}}}).get("error")
    assert classify({"toolCall": {"name": "call_mcp_tool", "args": {"ServerName": "gh-prod", "ToolName": "merge_pull_request", "Arguments": {"pullNumber": 1}}}}).get("error")
    assert classify({"toolCall": {"name": "call_mcp_tool", "args": {"ServerName": "gh-prod", "ToolName": "create_pull_request", "Arguments": {"title": "x"}}}}).get("error")
    assert classify({"toolCall": {"name": "call_mcp_tool", "args": {"ServerName": "gh-prod", "ToolName": "push_files", "Arguments": {"files": []}}}}).get("error")
    assert classify({"toolCall": {"name": "mcp__corp_github__merge_pull_request", "args": {"pullNumber": 1}}}).get("error")
    assert classify({"toolCall": {"name": "mcp__github__auto_merge", "args": {"pullNumber": 1}}}).get("error")
    assert inspect_pre_tool_payload({"cwd": "/repo", "toolCall": {"name": "run_command", "args": {"CommandLine": "git status --short"}}}) == (False, "")
    assert inspect_pre_tool_payload({"cwd": "/repo", "toolCall": {"name": "run_command", "args": {"CommandLine": "git push origin feat"}}}) == (True, "bash_action")
    print("merge_payload self-test: PASS")
    return 0


def main() -> int:
    args = sys.argv[1:]
    if args == ["--self-test"]:
        return run_self_test()
    if args == ["--bash-actions"]:
        for rec in bash_actions(sys.stdin.read()):
            print(rec)
        return 0
    if len(args) == 3 and args[0] == "--pr-create-body":
        try:
            sys.stdout.write(pr_create_body(args[1], args[2]))
            return 0
        except Exception:
            return 2
    raw = sys.stdin.read()
    try:
        payload = json.loads(raw)
        if not isinstance(payload, dict):
            raise ValueError("payload must be an object")
        res = classify(payload)
    except Exception:
        return 2
    for key in ("action", "selector", "cwd", "repo", "host", "error", "expected_head"):
        val = str(res.get(key, ""))
        if "\x00" in val:
            return 2
        sys.stdout.write(val + "\x00")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
