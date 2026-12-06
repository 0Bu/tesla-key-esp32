#!/usr/bin/env python3
"""Accept deployed dev Pages against staged local bytes from trusted build, or verify that the
live dev channel serves exactly the bytes its own manifest describes (--verify-live)."""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import re
import stat
import struct
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any, Callable


VERSION_RE = re.compile(r"^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?$")
SOURCE_RE = re.compile(r"^[0-9a-f]{40}$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
MANIFEST_MAX = 128 * 1024
PART_MAX = 4 * 1024 * 1024
Fetcher = Callable[[str, int], bytes]

TARGETS = (
    ("ESP32", "esp32", "", 0x1000),
    ("ESP32-S3", "esp32s3", "-s3", 0),
    ("ESP32-C3", "esp32c3", "-c3", 0),
    ("ESP32-C6", "esp32c6", "-c6", 0),
)


def expected_build_parts(target: str, suffix: str, boot_offset: int) -> tuple[tuple[str, int, int, int], ...]:
    return (
        (f"bootloader-{target}.bin", boot_offset, 1, 0x8000 - boot_offset),
        (f"partition-table-{target}.bin", 0x8000, 1, 0x1000),
        (f"tesla-key-esp32{suffix}.bin", 0x20000, 1, 0x1F0000),
        (f"ota_data_initial-{target}.bin", 0xF000, 0x2000, 0x2000),
    )


class AcceptanceError(RuntimeError):
    pass


def changelog_policy() -> Any:
    path = Path(__file__).resolve().parent / "generate-ota-changelog.py"
    spec = importlib.util.spec_from_file_location("dev_ota_changelog_policy", path)
    if spec is None or spec.loader is None:
        raise AcceptanceError("cannot load the trusted changelog validator")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def read_expected_changelog(
    path: Path | str, version: str, *, dir_fd: int | None = None
) -> bytes:
    policy = changelog_policy()
    try:
        if dir_fd is None:
            return policy.read_validated_document(Path(path), version)
        raw = read_local_bounded(
            str(path), policy.MAX_DOCUMENT_BYTES, "staged changelog", dir_fd=dir_fd
        )
        policy.validate_document_bytes(raw, version)
        return raw
    except (OSError, ValueError, RuntimeError) as exc:
        raise AcceptanceError(f"invalid expected changelog: {exc}") from exc


def require_expected_identity(version: str, source_sha: str) -> None:
    if not isinstance(version, str) or len(version) > 31 or not VERSION_RE.fullmatch(version):
        raise AcceptanceError(f"invalid version format or descriptor length: {version!r}")
    if not isinstance(source_sha, str) or not SOURCE_RE.fullmatch(source_sha):
        raise AcceptanceError(f"invalid source SHA format: {source_sha!r}")


def exact_url(base: str, name: str, cache_key: str | None = None) -> str:
    parsed = urllib.parse.urlsplit(base)
    if (
        parsed.scheme != "https"
        or not parsed.netloc
        or parsed.username is not None
        or parsed.password is not None
        or parsed.query
        or parsed.fragment
    ):
        raise AcceptanceError(f"base URL must be credential-free HTTPS without query/fragment: {base!r}")
    if Path(name).name != name or name in {"", ".", ".."}:
        raise AcceptanceError(f"unsafe remote file name: {name!r}")
    path = parsed.path.rstrip("/") + "/" + urllib.parse.quote(name, safe="-._~")
    query = urllib.parse.urlencode({"accept": cache_key}) if cache_key is not None else ""
    return urllib.parse.urlunsplit(("https", parsed.netloc, path, query, ""))


def fetch_https(url: str, max_bytes: int, timeout: float) -> bytes:
    request = urllib.request.Request(
        url,
        headers={
            "Accept": "application/octet-stream, application/json",
            "Cache-Control": "no-cache",
            "User-Agent": "tesla-key-esp32-dev-pages-acceptance/1",
        },
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:  # noqa: S310 - HTTPS checked
            final = urllib.parse.urlsplit(response.geturl())
            if final.scheme != "https" or not final.netloc:
                raise AcceptanceError("remote fetch redirected away from HTTPS")
            length_header = response.headers.get("Content-Length")
            if length_header is not None:
                try:
                    declared = int(length_header)
                except ValueError as exc:
                    raise AcceptanceError("remote Content-Length is invalid") from exc
                if declared < 0 or declared > max_bytes:
                    raise AcceptanceError(
                        f"remote Content-Length {declared} exceeds bounded maximum {max_bytes}"
                    )
            data = response.read(max_bytes + 1)
    except (OSError, urllib.error.URLError) as exc:
        raise AcceptanceError(f"remote fetch failed for {url}: {exc}") from exc
    if len(data) > max_bytes:
        raise AcceptanceError(f"remote response exceeds bounded maximum {max_bytes}: {url}")
    return data


def parse_dev_manifest_parts(raw: bytes, version: str, source_sha: str) -> list[tuple[str, int, str]]:
    """Return (path, size, sha256) for every part of the four builds; the manifest is the contract.

    Enforces exactly the four targets in TARGETS order, each with the four canonical parts in
    expected_build_parts order, matching paths, offsets, size bounds, and SHA-256.
    """
    require_expected_identity(version, source_sha)
    try:
        manifest = json.loads(raw)
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise AcceptanceError(f"deployed dev manifest is not valid JSON: {exc}") from exc
    if not isinstance(manifest, dict):
        raise AcceptanceError("deployed dev manifest root is not an object")
    expected_top = {"name", "layoutVersion", "sourceSha", "version", "new_install_prompt_erase", "builds"}
    if set(manifest) != expected_top:
        raise AcceptanceError(f"top-level fields must be exactly {sorted(expected_top)}")
    if manifest.get("name") != "tesla-key-esp32" or manifest.get("layoutVersion") != 2:
        raise AcceptanceError("unexpected manifest name or layoutVersion")
    if manifest.get("new_install_prompt_erase") is not True:
        raise AcceptanceError("new_install_prompt_erase must be true")
    if manifest.get("version") != version or manifest.get("sourceSha") != source_sha:
        raise AcceptanceError("deployed dev manifest has not reached expected identity")
    builds = manifest.get("builds")
    if not isinstance(builds, list) or len(builds) != len(TARGETS):
        raise AcceptanceError("deployed dev manifest does not contain exactly four builds")
    parts: list[tuple[str, int, str]] = []
    for build, (chip, target, suffix, boot_offset) in zip(builds, TARGETS, strict=True):
        if not isinstance(build, dict) or set(build) != {"chipFamily", "parts"}:
            raise AcceptanceError("invalid build entry in dev manifest")
        if build.get("chipFamily") != chip:
            raise AcceptanceError(f"build order/chipFamily mismatch: expected {chip}, got {build.get('chipFamily')!r}")
        build_parts = build.get("parts")
        if not isinstance(build_parts, list) or len(build_parts) != 4:
            raise AcceptanceError(f"each dev manifest build must carry exactly four parts for {chip}")
        expected_parts = expected_build_parts(target, suffix, boot_offset)
        for part, (expected_name, expected_offset, min_size, max_size) in zip(build_parts, expected_parts, strict=True):
            is_app = expected_name == f"tesla-key-esp32{suffix}.bin"
            base_keys = {"path", "offset", "size", "sha256"}
            allowed_keys = base_keys | {"elf_sha256"} if is_app else base_keys
            if not isinstance(part, dict) or not base_keys.issubset(part) or not set(part).issubset(allowed_keys):
                raise AcceptanceError(f"invalid part entry in dev manifest for {chip}")
            path = part.get("path")
            offset = part.get("offset")
            size = part.get("size")
            digest = part.get("sha256")
            elf_digest = part.get("elf_sha256")
            if path != expected_name or Path(path).name != path:
                raise AcceptanceError(f"unexpected part path for {chip}: expected {expected_name!r}, got {path!r}")
            if type(offset) is not int or offset != expected_offset:
                raise AcceptanceError(f"unexpected offset for {chip}/{path}: expected {expected_offset}, got {offset}")
            if isinstance(size, bool) or not isinstance(size, int) or size < min_size or size > max_size:
                raise AcceptanceError(f"invalid part size in dev manifest for {chip}/{path}: {size!r}")
            if not isinstance(digest, str) or not SHA256_RE.fullmatch(digest):
                raise AcceptanceError(f"invalid part sha256 in dev manifest for {chip}/{path}")
            if elf_digest is not None and (
                not isinstance(elf_digest, str)
                or not SHA256_RE.fullmatch(elf_digest)
                or elf_digest in ("0" * 64, "f" * 64)
            ):
                raise AcceptanceError(f"invalid part elf_sha256 in dev manifest for {chip}/{path}")
            parts.append((path, size, digest))
    return parts


def parse_dev_manifest(raw: bytes, version: str, source_sha: str) -> list[str]:
    parts = parse_dev_manifest_parts(raw, version, source_sha)
    return [p[0] for p in parts]


def require_polling_bounds(attempts: int, interval: float) -> None:
    if not 1 <= attempts <= 20 or not 0 <= interval <= 60:
        raise AcceptanceError("acceptance polling bounds are invalid")


def extract_part_elf_sha256(path: str, data: bytes) -> str | None:
    if len(data) >= 288 and data[0] == 0xE9 and struct.unpack_from("<I", data, 32)[0] == 0xABCD5432:
        actual = data[176:208].hex()
        if actual in ("0" * 64, "f" * 64):
            raise AcceptanceError(f"dev Pages app {path} carries an invalid all-zero/all-ff app_elf_sha256")
        return actual
    return None


def verify_part_elf_sha256(
    path: str, data: bytes, expected_elf: str | None, *, require_elf_sha256: bool = False
) -> None:
    actual = extract_part_elf_sha256(path, data)
    if expected_elf is None:
        if require_elf_sha256 and actual is not None:
            raise AcceptanceError(f"dev Pages app {path} requires manifest elf_sha256")
        return
    if actual is None:
        raise AcceptanceError(f"dev Pages app {path} declares elf_sha256 without a valid ESP app descriptor")
    if actual != expected_elf:
        raise AcceptanceError(f"dev Pages app {path} elf_sha256 does not match its manifest")


def parse_dev_manifest_elf_map(raw: bytes) -> dict[str, str]:
    manifest = json.loads(raw)
    mapping: dict[str, str] = {}
    for build in manifest.get("builds", ()):
        for part in build.get("parts", ()):
            elf_digest = part.get("elf_sha256")
            if elf_digest is not None:
                mapping[part["path"]] = elf_digest
    return mapping


def verify_remote_parts(
    base: str, parts: list[tuple[str, int, str]], cache_key: str, fetcher: Fetcher,
    elf_map: dict[str, str] | None = None,
    *,
    require_elf_sha256: bool = False,
) -> int:
    if len(parts) != 16:
        raise AcceptanceError(f"dev manifest must contain exactly 16 parts, got {len(parts)}")
    for path, size, digest in parts:
        data = fetcher(exact_url(base, path, cache_key), PART_MAX)
        if len(data) != size:
            raise AcceptanceError(f"dev Pages part {path} is {len(data)} bytes, manifest declares {size}")
        if hashlib.sha256(data).hexdigest() != digest:
            raise AcceptanceError(f"dev Pages part {path} does not match its manifest SHA-256")
        if elf_map is not None:
            verify_part_elf_sha256(path, data, elf_map.get(path), require_elf_sha256=require_elf_sha256)
    return len(parts)


def verify_dev_channel_live(
    pages_base_url: str,
    version: str,
    source_sha: str,
    attempts: int,
    interval: float,
    fetcher: Fetcher,
    expected_manifest_sha: str | None = None,
    sleeper: Callable[[float], None] = time.sleep,
    *,
    expected_changelog: bytes,
) -> int:
    """Fetch the served dev manifest and EVERY part; each must match its declared size and SHA-256.

    A dev baseline whose manifest identity is current but whose served binary is old or damaged
    (a lagging or partially propagated deploy) is not a baseline; the caller must keep the
    reconciliation open instead of skipping it.
    """
    require_expected_identity(version, source_sha)
    if expected_manifest_sha is not None and (
        not isinstance(expected_manifest_sha, str) or not SHA256_RE.fullmatch(expected_manifest_sha)
    ):
        raise AcceptanceError(f"invalid expected manifest SHA format: {expected_manifest_sha!r}")
    require_polling_bounds(attempts, interval)
    metadata_policy = changelog_policy()
    try:
        if not isinstance(expected_changelog, bytes):
            raise AcceptanceError("expected changelog must be immutable bytes")
        metadata_policy.validate_document_bytes(expected_changelog, version)
    except (ValueError, RuntimeError) as exc:
        raise AcceptanceError(f"invalid expected changelog: {exc}") from exc
    dev_base = pages_base_url.rstrip("/") + "/dev"
    last_error: AcceptanceError | None = None
    for attempt in range(1, attempts + 1):
        try:
            cache_key = f"{source_sha}-{attempt}"
            raw_manifest = fetcher(exact_url(dev_base, "manifest.json", cache_key), MANIFEST_MAX)
            if expected_manifest_sha is not None:
                actual_manifest_sha = hashlib.sha256(raw_manifest).hexdigest()
                if actual_manifest_sha != expected_manifest_sha.lower():
                    raise AcceptanceError(
                        f"dev manifest SHA-256 mismatch: expected {expected_manifest_sha}, got {actual_manifest_sha}"
                    )
            parts = parse_dev_manifest_parts(raw_manifest, version, source_sha)
            elf_map = parse_dev_manifest_elf_map(raw_manifest)
            count = verify_remote_parts(dev_base, parts, cache_key, fetcher, elf_map)
            served_changelog = fetcher(
                exact_url(dev_base, "changelog.json", cache_key), metadata_policy.MAX_DOCUMENT_BYTES
            )
            if served_changelog != expected_changelog:
                raise AcceptanceError("deployed dev changelog bytes do not match the expected snapshot")
            return count
        except AcceptanceError as exc:
            last_error = exc
            if attempt < attempts:
                sleeper(min(interval * (2 ** (attempt - 1)), 60))
    raise AcceptanceError(f"dev served-byte snapshot failed to settle after {attempts} attempts: {last_error}")


def read_local_bounded(
    path: Path | str, max_bytes: int, label: str, *, dir_fd: int | None = None
) -> bytes:
    if not hasattr(os, "O_NOFOLLOW"):
        raise AcceptanceError("platform has no fail-closed O_NOFOLLOW support")
    target: Path | str = path
    if dir_fd is not None:
        name = str(path)
        if Path(name).name != name or name in {"", ".", ".."}:
            raise AcceptanceError(f"unsafe relative {label} path: {path}")
        target = name
    flags = os.O_RDONLY | os.O_NOFOLLOW | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_CLOEXEC", 0)
    try:
        fd = os.open(target, flags, dir_fd=dir_fd)
    except OSError as exc:
        raise AcceptanceError(f"missing or unsafe {label}: {path}: {exc}") from exc
    try:
        before = os.fstat(fd)
        if not stat.S_ISREG(before.st_mode):
            raise AcceptanceError(f"{label} must be a regular non-symlink file: {path}")
        if before.st_size > max_bytes:
            raise AcceptanceError(f"{label} exceeds {max_bytes} byte bound: {path}")
        chunks: list[bytes] = []
        remaining = max_bytes + 1
        while remaining > 0:
            chunk = os.read(fd, min(1024 * 1024, remaining))
            if not chunk:
                break
            chunks.append(chunk)
            remaining -= len(chunk)
        data = b"".join(chunks)
        if len(data) > max_bytes:
            raise AcceptanceError(f"{label} exceeds {max_bytes} byte bound: {path}")
        after = os.fstat(fd)
        identity = lambda item: (item.st_dev, item.st_ino, item.st_size, item.st_mtime_ns)
        if identity(before) != identity(after) or len(data) != before.st_size:
            raise AcceptanceError(f"{label} changed while being read: {path}")
        return data
    finally:
        os.close(fd)


def verify_dev_pages(
    pages_base_url: str,
    staged_site: Path,
    version: str,
    source_sha: str,
    attempts: int,
    interval: float,
    fetcher: Fetcher,
    sleeper: Callable[[float], None] = time.sleep,
) -> int:
    require_expected_identity(version, source_sha)
    require_polling_bounds(attempts, interval)
    if not hasattr(os, "O_NOFOLLOW") or not hasattr(os, "O_DIRECTORY"):
        raise AcceptanceError("platform has no fail-closed directory O_NOFOLLOW support")
    dir_flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_DIRECTORY | getattr(os, "O_CLOEXEC", 0)
    try:
        dir_fd = os.open(staged_site, dir_flags)
    except OSError as exc:
        raise AcceptanceError(
            f"staged site must be a valid non-symlink directory: {staged_site}: {exc}"
        ) from exc

    try:
        staged_manifest_bytes = read_local_bounded(
            "manifest.json", MANIFEST_MAX, "staged manifest", dir_fd=dir_fd
        )
        # Immutable local inputs must fail before any remote polling, rather than consuming retries.
        parts = parse_dev_manifest_parts(staged_manifest_bytes, version, source_sha)
        elf_map = parse_dev_manifest_elf_map(staged_manifest_bytes)
        expected_changelog = read_expected_changelog("changelog.json", version, dir_fd=dir_fd)
        metadata_policy = changelog_policy()
        for part_name, size, digest in parts:
            local_bytes = read_local_bounded(
                part_name, PART_MAX, f"local staged part {part_name}", dir_fd=dir_fd
            )
            if len(local_bytes) != size or hashlib.sha256(local_bytes).hexdigest() != digest:
                raise AcceptanceError(f"staged part {part_name} does not match manifest size/SHA-256")
            verify_part_elf_sha256(part_name, local_bytes, elf_map.get(part_name), require_elf_sha256=True)
    finally:
        os.close(dir_fd)
    dev_base = pages_base_url.rstrip("/") + "/dev"
    last_error: AcceptanceError | None = None

    for attempt in range(1, attempts + 1):
        try:
            cache_key = f"{source_sha}-{attempt}"
            raw_manifest = fetcher(exact_url(dev_base, "manifest.json", cache_key), MANIFEST_MAX)
            if hashlib.sha256(raw_manifest).digest() != hashlib.sha256(staged_manifest_bytes).digest():
                raise AcceptanceError("deployed dev manifest bytes do not match staged manifest.json")
            count = verify_remote_parts(dev_base, parts, cache_key, fetcher, elf_map, require_elf_sha256=True)
            served_changelog = fetcher(
                exact_url(dev_base, "changelog.json", cache_key), metadata_policy.MAX_DOCUMENT_BYTES
            )
            if served_changelog != expected_changelog:
                raise AcceptanceError("deployed dev changelog bytes do not match staged changelog.json")
            return count
        except AcceptanceError as exc:
            last_error = exc
            if attempt < attempts:
                sleeper(min(interval * (2 ** (attempt - 1)), 60))

    raise AcceptanceError(f"dev served-byte snapshot failed to settle after {attempts} attempts: {last_error}")


def self_test_identity_schema() -> None:
    import copy
    import tempfile

    source_sha = "a" * 40
    files: dict[str, bytes] = {}
    builds = []
    for chip, target, suffix, boot_offset in TARGETS:
        parts = []
        for name, offset, minimum, _maximum in expected_build_parts(target, suffix, boot_offset):
            content = b"x" * minimum
            files[name] = content
            parts.append({"path": name, "offset": offset, "size": len(content),
                          "sha256": hashlib.sha256(content).hexdigest()})
        builds.append({"chipFamily": chip, "parts": parts})
    base = {"name": "tesla-key-esp32", "layoutVersion": 2, "sourceSha": source_sha,
            "version": "1.2.3-" + "a" * 25, "new_install_prompt_erase": True, "builds": builds}
    assert len(base["version"]) == 31
    cases = [("valid-31-byte-version", base, False)]
    long_version = copy.deepcopy(base)
    long_version["version"] += "a"
    cases.append(("32-byte-version", long_version, True))
    for field in ("version", "sourceSha"):
        bad = copy.deepcopy(base)
        bad[field] = "1.2.3\n" if field == "version" else source_sha + "\n"
        cases.append((field + "-trailing-newline", bad, True))
    for build_index in range(4):
        bad = copy.deepcopy(base)
        bad["builds"][build_index]["unexpected"] = True
        cases.append((f"extra-build-key-{build_index}", bad, True))
        for part_index in range(4):
            bad = copy.deepcopy(base)
            bad["builds"][build_index]["parts"][part_index]["unexpected"] = True
            cases.append((f"extra-part-key-{build_index}-{part_index}", bad, True))
    for label, document, should_refuse in cases:
        raw = json.dumps(document).encode()
        expected_changelog = json.dumps({"version": document["version"], "changelog": "One bounded change."}).encode()
        for mode in ("parser", "staged", "live"):
            calls: list[str] = []
            def fetch(url: str, _maximum: int) -> bytes:
                name = Path(urllib.parse.urlsplit(url).path).name
                calls.append(name)
                return raw if name == "manifest.json" else (expected_changelog if name == "changelog.json" else files[name])
            refused = False
            try:
                if mode == "parser":
                    assert len(parse_dev_manifest_parts(raw, document["version"], document["sourceSha"])) == 16
                elif mode == "live":
                    assert verify_dev_channel_live("https://example.com/firmware", document["version"],
                                                   document["sourceSha"], 1, 0, fetch, expected_changelog=expected_changelog) == 16
                else:
                    with tempfile.TemporaryDirectory(prefix="dev-schema-") as temporary:
                        staged = Path(temporary)
                        (staged / "changelog.json").write_bytes(expected_changelog)
                        (staged / "manifest.json").write_bytes(raw)
                        for name, content in files.items():
                            (staged / name).write_bytes(content)
                        assert verify_dev_pages("https://example.com/firmware", staged, document["version"],
                                                document["sourceSha"], 1, 0, fetch) == 16
            except AcceptanceError:
                refused = True
            assert refused == should_refuse, (label, mode, "wrong admission result")
            if should_refuse:
                assert not calls or (mode == "live" and calls == ["manifest.json"]), (label, mode, calls)
    raw = json.dumps(base).encode()
    expected_changelog = json.dumps({"version": base["version"], "changelog": "One bounded change."}).encode()
    calls = []
    def expected_digest_fetch(url: str, _maximum: int) -> bytes:
        name = Path(urllib.parse.urlsplit(url).path).name
        calls.append(name)
        return raw if name == "manifest.json" else (expected_changelog if name == "changelog.json" else files[name])
    digest = hashlib.sha256(raw).hexdigest()
    assert verify_dev_channel_live("https://example.com/firmware", base["version"], source_sha,
                                   1, 0, expected_digest_fetch, expected_changelog=expected_changelog, expected_manifest_sha=digest) == 16
    for invalid in (digest + "\n", "a" * 63, "g" * 64, True):
        calls.clear()
        try:
            verify_dev_channel_live("https://example.com/firmware", base["version"], source_sha,
                                    1, 0, expected_digest_fetch, expected_changelog=expected_changelog, expected_manifest_sha=invalid)
        except AcceptanceError:
            pass
        else:
            raise AssertionError("invalid expected digest was admitted")
        assert not calls, "invalid expected digest reached remote polling"


def self_test() -> None:
    import tempfile

    self_test_identity_schema()
    version = "1.5.0-dev.1"
    expected_changelog = json.dumps({"version": version, "changelog": "One bounded change."}).encode()
    source_sha = "a" * 40
    pages_base = "https://0bu.github.io/tesla-key-esp32"
    dev_base = pages_base + "/dev"

    def build_test_manifest(file_dict: dict[str, bytes], overrides: dict[str, dict[str, Any]] | None = None) -> dict[str, Any]:
        builds = []
        for chip, target, suffix, boot_offset in TARGETS:
            parts = []
            for name, offset, min_size, max_size in expected_build_parts(target, suffix, boot_offset):
                content = file_dict[name]
                part_entry: dict[str, Any] = {
                    "path": name,
                    "offset": offset,
                    "size": len(content),
                    "sha256": hashlib.sha256(content).hexdigest(),
                }
                if overrides and name in overrides:
                    part_entry.update(overrides[name])
                parts.append(part_entry)
            builds.append({"chipFamily": chip, "parts": parts})
        return {
            "name": "tesla-key-esp32",
            "layoutVersion": 2,
            "sourceSha": source_sha,
            "version": version,
            "new_install_prompt_erase": True,
            "builds": builds,
        }

    # Generate valid files for all 16 parts
    files: dict[str, bytes] = {}
    for chip, target, suffix, boot_offset in TARGETS:
        for name, offset, min_size, max_size in expected_build_parts(target, suffix, boot_offset):
            size = min_size if min_size > 1 else 64
            files[name] = ((f"content_of_{name}".encode("utf-8") * 500) + (b"0" * size))[:size]

    manifest_data = build_test_manifest(files)

    with tempfile.TemporaryDirectory(prefix="dev-pages-test-") as tmpdir:
        staged = Path(tmpdir)
        (staged / "changelog.json").write_bytes(expected_changelog)
        (staged / "manifest.json").write_text(json.dumps(manifest_data), encoding="utf-8")
        for name, content in files.items():
            (staged / name).write_bytes(content)

        remote_files: dict[str, bytes] = {
            urllib.parse.urlsplit(exact_url(dev_base, "manifest.json", source_sha)).path: json.dumps(manifest_data).encode("utf-8")
        }
        remote_files[urllib.parse.urlsplit(exact_url(dev_base, "changelog.json", source_sha)).path] = expected_changelog
        for name, content in files.items():
            remote_files[urllib.parse.urlsplit(exact_url(dev_base, name, source_sha)).path] = content

        def fake_fetch(url: str, max_bytes: int) -> bytes:
            path = urllib.parse.urlsplit(url).path
            if path in remote_files:
                data = remote_files[path]
                if len(data) > max_bytes:
                    raise AcceptanceError(f"exceeds max bytes: {len(data)} > {max_bytes}")
                return data
            raise AcceptanceError(f"404 not found: {url}")

        count = verify_dev_pages(
            pages_base,
            staged,
            version,
            source_sha,
            attempts=2,
            interval=0,
            fetcher=fake_fetch,
        )
        assert count == 16, f"expected 16 verified parts, got {count}"
        first_part_name = list(files.keys())[0]

        def must_fail_deploy(label: str) -> None:
            try:
                verify_dev_pages(pages_base, staged, version, source_sha, attempts=1, interval=0, fetcher=fake_fetch)
            except AcceptanceError:
                return
            raise AssertionError(f"verify_dev_pages accepted: {label}")

        # Tampered manifest bytes in verify_dev_pages (changed-manifest)
        manifest_url_path = urllib.parse.urlsplit(exact_url(dev_base, "manifest.json", source_sha)).path
        remote_files[manifest_url_path] = (json.dumps(manifest_data) + " ").encode("utf-8")
        must_fail_deploy("tampered remote manifest bytes")
        remote_files[manifest_url_path] = json.dumps(manifest_data).encode("utf-8")

        # Staged and remote manifest with wrong layoutVersion (e.g. 999)
        bad_layout_manifest = dict(manifest_data)
        bad_layout_manifest["layoutVersion"] = 999
        bad_layout_bytes = json.dumps(bad_layout_manifest).encode("utf-8")
        (staged / "manifest.json").write_bytes(bad_layout_bytes)
        remote_files[manifest_url_path] = bad_layout_bytes
        must_fail_deploy("manifest with layoutVersion=999")

        # Staged and remote manifest with wrong name
        bad_name_manifest = dict(manifest_data)
        bad_name_manifest["name"] = "wrong-project-name"
        bad_name_bytes = json.dumps(bad_name_manifest).encode("utf-8")
        (staged / "manifest.json").write_bytes(bad_name_bytes)
        remote_files[manifest_url_path] = bad_name_bytes
        must_fail_deploy("manifest with wrong name")

        # Staged and remote manifest with wrong hash for a part
        bad_hash_manifest = json.loads(json.dumps(manifest_data))
        bad_hash_manifest["builds"][0]["parts"][0]["sha256"] = "0" * 64
        bad_hash_bytes = json.dumps(bad_hash_manifest).encode("utf-8")
        (staged / "manifest.json").write_bytes(bad_hash_bytes)
        remote_files[manifest_url_path] = bad_hash_bytes
        must_fail_deploy("manifest declaring wrong part sha256")

        # Staged and remote manifest with wrong size for a part
        bad_size_manifest = json.loads(json.dumps(manifest_data))
        bad_size_manifest["builds"][0]["parts"][0]["size"] = len(files[first_part_name]) + 1
        bad_size_bytes = json.dumps(bad_size_manifest).encode("utf-8")
        (staged / "manifest.json").write_bytes(bad_size_bytes)
        remote_files[manifest_url_path] = bad_size_bytes
        must_fail_deploy("manifest declaring wrong part size")

        # Restore valid manifest bytes
        (staged / "manifest.json").write_bytes(json.dumps(manifest_data).encode("utf-8"))
        remote_files[manifest_url_path] = json.dumps(manifest_data).encode("utf-8")

        # Remote binary corrupted (byte mismatch against staged part)
        part0_url_path = urllib.parse.urlsplit(exact_url(dev_base, first_part_name, source_sha)).path
        orig_part0 = remote_files[part0_url_path]
        remote_files[part0_url_path] = bytes([orig_part0[0] ^ 1]) + orig_part0[1:]
        must_fail_deploy("remote binary byte mismatch")
        remote_files[part0_url_path] = orig_part0

        # Tampered sourceSha
        remote_files[manifest_url_path] = json.dumps({**manifest_data, "sourceSha": "b" * 40}).encode("utf-8")
        must_fail_deploy("stale sourceSha dev manifest")
        remote_files[manifest_url_path] = json.dumps(manifest_data).encode("utf-8")

        # Symlinked staged_site or staged files must fail closed before any remote fetch.
        fetch_calls: list[str] = []
        def no_network_fetch(url: str, max_bytes: int) -> bytes:
            fetch_calls.append(url)
            return fake_fetch(url, max_bytes)
        with tempfile.TemporaryDirectory(prefix="dev-symlink-test-") as parent_tmp:
            symlink_site = Path(parent_tmp) / "symlink_site"
            symlink_site.symlink_to(staged)
            try:
                verify_dev_pages(pages_base, symlink_site, version, source_sha, attempts=1, interval=0, fetcher=no_network_fetch)
            except AcceptanceError as exc:
                assert not fetch_calls, "symlinked staged_site triggered remote fetches"
                assert "non-symlink" in str(exc)
            else:
                raise AssertionError("verify_dev_pages accepted a symlinked staged_site directory")

        for staged_name in ("manifest.json", "changelog.json", first_part_name):
            target_file = staged / staged_name
            backup_file = staged / (staged_name + ".real")
            target_file.rename(backup_file)
            target_file.symlink_to(backup_file)
            try:
                verify_dev_pages(pages_base, staged, version, source_sha, attempts=1, interval=0, fetcher=no_network_fetch)
            except AcceptanceError as exc:
                assert not fetch_calls, f"symlinked {staged_name} triggered remote fetches"
                assert "unsafe" in str(exc)
            else:
                raise AssertionError(f"verify_dev_pages accepted symlinked {staged_name}")
            finally:
                target_file.unlink()
                backup_file.rename(target_file)

        staged_manifest_file = staged / "manifest.json"
        saved_manifest_bytes = staged_manifest_file.read_bytes()
        staged_manifest_file.write_bytes(b" " * (MANIFEST_MAX + 1))
        try:
            verify_dev_pages(pages_base, staged, version, source_sha, attempts=1, interval=0, fetcher=no_network_fetch)
        except AcceptanceError as exc:
            assert not fetch_calls, "oversized staged manifest triggered remote fetches"
            assert "byte bound" in str(exc)
        else:
            raise AssertionError("verify_dev_pages accepted an oversized staged manifest")
        finally:
            staged_manifest_file.write_bytes(saved_manifest_bytes)

        test_dir_fd = os.open(staged, os.O_RDONLY | os.O_NOFOLLOW | os.O_DIRECTORY)
        try:
            try:
                read_local_bounded("../escape", MANIFEST_MAX, "escape", dir_fd=test_dir_fd)
            except AcceptanceError as exc:
                assert "unsafe" in str(exc)
            else:
                raise AssertionError("read_local_bounded accepted relative path escape with dir_fd")
        finally:
            os.close(test_dir_fd)

    # --verify-live: the served bytes must match the manifest's own size/SHA-256, all 16 parts.
    live_files = dict(files)

    def live_manifest(overrides: dict[str, dict[str, Any]] | None = None) -> dict[str, Any]:
        return build_test_manifest(live_files, overrides)

    def live_fetcher(manifest: dict[str, Any], served: dict[str, bytes]) -> Fetcher:
        def fetch(url: str, max_bytes: int) -> bytes:
            name = urllib.parse.urlsplit(url).path.rsplit("/", 1)[-1]
            if name == "manifest.json":
                return json.dumps(manifest).encode("utf-8")
            if name == "changelog.json" and name not in served:
                return expected_changelog
            if name in served:
                return served[name]
            raise AcceptanceError(f"404 not found: {url}")
        return fetch

    valid_manifest_sha = hashlib.sha256(json.dumps(live_manifest()).encode("utf-8")).hexdigest()
    assert verify_dev_channel_live(
        pages_base, version, source_sha, 1, 0, live_fetcher(live_manifest(), live_files),
        expected_changelog=expected_changelog, expected_manifest_sha=valid_manifest_sha,
    ) == 16

    try:
        verify_dev_channel_live(
            pages_base, version, source_sha, 1, 0, live_fetcher(live_manifest(), live_files),
            expected_changelog=expected_changelog, expected_manifest_sha="0" * 64,
        )
    except AcceptanceError:
        pass
    else:
        raise AssertionError("--verify-live accepted mismatched expected_manifest_sha")

    def must_fail(manifest: dict[str, Any], served: dict[str, bytes], label: str) -> None:
        try:
            verify_dev_channel_live(pages_base, version, source_sha, 1, 0, live_fetcher(manifest, served), expected_changelog=expected_changelog)
        except AcceptanceError:
            return
        raise AssertionError(f"--verify-live accepted: {label}")

    # Exercise the parser directly so later byte/hash checks cannot hide a missing guard.
    def reject_parse(manifest: dict[str, Any], label: str) -> None:
        try:
            parse_dev_manifest_parts(json.dumps(manifest).encode(), version, source_sha)
        except AcceptanceError:
            return
        raise AssertionError(f"dev manifest parser accepted: {label}")

    for build_index in range(4):
        for part_index in range(4):
            bad = live_manifest()
            bad["builds"][build_index]["parts"][part_index]["offset"] += 1
            reject_parse(bad, f"wrong offset {build_index}/{part_index}")
    for digest in ("g" * 64, "a" * 63, "A" * 64, "a" * 64 + "\n"):
        bad = live_manifest()
        bad["builds"][0]["parts"][0]["sha256"] = digest
        reject_parse(bad, f"invalid digest {digest!r}")

    part_names = list(files.keys())
    stale = dict(live_files)
    stale[part_names[7]] = b"old-binary-still-served" * 10
    must_fail(live_manifest(), stale, "a stale served part behind a current manifest")

    flipped = dict(live_files)
    p3 = part_names[3]
    flipped[p3] = bytes([flipped[p3][0] ^ 1]) + flipped[p3][1:]
    must_fail(live_manifest(), flipped, "a same-length corrupted part")

    missing = dict(live_files)
    del missing[part_names[15]]
    must_fail(live_manifest(), missing, "a part that is not served")

    p0 = part_names[0]
    must_fail(live_manifest({p0: {"size": len(live_files[p0]) + 1}}),
              live_files, "a manifest size that differs from the served bytes")

    short = live_manifest()
    short["builds"][2]["parts"].pop()
    must_fail(short, live_files, "a build with fewer than four parts")

    nodigest = live_manifest()
    del nodigest["builds"][1]["parts"][0]["sha256"]
    must_fail(nodigest, live_files, "a part without a SHA-256")

    wrong_family = live_manifest()
    wrong_family["builds"][1]["chipFamily"] = "ESP32-WRONG"
    must_fail(wrong_family, live_files, "a build with wrong chipFamily")

    wrong_identity = live_manifest()
    wrong_identity["sourceSha"] = "c" * 40
    must_fail(wrong_identity, live_files, "a manifest for another source SHA")

    bad_name = live_manifest()
    bad_name["name"] = "wrong-name"
    must_fail(bad_name, live_files, "a manifest with wrong name")

    bad_layout = live_manifest()
    bad_layout["layoutVersion"] = 1
    must_fail(bad_layout, live_files, "a manifest with wrong layoutVersion")

    bad_prompt = live_manifest()
    bad_prompt["new_install_prompt_erase"] = False
    must_fail(bad_prompt, live_files, "a manifest with new_install_prompt_erase not True")

    extra_field = live_manifest()
    extra_field["unexpected_key"] = "bad"
    must_fail(extra_field, live_files, "a manifest with extra top-level field")

    # A current manifest can reach a CDN node before any one of its sixteen parts.
    # Exercise real acceptance functions, including a same-size stale object and a transient 404.
    with tempfile.TemporaryDirectory(prefix="dev-pages-propagation-") as directory:
        staged = Path(directory)
        (staged / "changelog.json").write_bytes(expected_changelog)
        raw_manifest = json.dumps(live_manifest()).encode()
        (staged / "manifest.json").write_bytes(raw_manifest)
        for name, data in files.items():
            (staged / name).write_bytes(data)
        for mode in ("live", "staged"):
            def accept(fetch: Fetcher, sleeps: list[float], attempts: int = 2) -> int:
                if mode == "live":
                    return verify_dev_channel_live(
                        pages_base, version, source_sha, attempts, 0.25, fetch,
                        expected_changelog=expected_changelog, expected_manifest_sha=hashlib.sha256(raw_manifest).hexdigest(), sleeper=sleeps.append,
                    )
                return verify_dev_pages(
                    pages_base, staged, version, source_sha, attempts, 0.25, fetch, sleeper=sleeps.append,
                )

            for lagging in part_names:
                for failure in ("length", "hash", "404"):
                    calls: list[tuple[int, str]] = []
                    sleeps: list[float] = []

                    def propagating(url: str, _maximum: int) -> bytes:
                        parsed = urllib.parse.urlsplit(url)
                        key = urllib.parse.parse_qs(parsed.query)["accept"][0]
                        attempt = int(key.removeprefix(source_sha + "-"))
                        name = parsed.path.rsplit("/", 1)[-1]
                        calls.append((attempt, name))
                        if name == "manifest.json":
                            return raw_manifest
                        data = expected_changelog if name == "changelog.json" else files[name]
                        if attempt == 1 and name == lagging:
                            if failure == "404":
                                raise AcceptanceError("not propagated")
                            return data[:-1] if failure == "length" else bytes([data[0] ^ 1]) + data[1:]
                        return data

                    assert accept(propagating, sleeps) == 16
                    assert sleeps == [0.25]
                    assert [name for attempt, name in calls if attempt == 2] == ["manifest.json", *part_names, "changelog.json"]

            # No attempt is complete: successes from different attempts must never be accumulated.
            calls = []
            sleeps = []

            def alternating(url: str, maximum: int) -> bytes:
                parsed = urllib.parse.urlsplit(url)
                attempt = int(urllib.parse.parse_qs(parsed.query)["accept"][0].removeprefix(source_sha + "-"))
                name = parsed.path.rsplit("/", 1)[-1]
                calls.append((attempt, name))
                if name == "manifest.json":
                    return raw_manifest
                if name == part_names[attempt % 2]:
                    raise AcceptanceError("each attempt has a missing part")
                return expected_changelog if name == "changelog.json" else files[name]

            try:
                accept(alternating, sleeps, 3)
            except AcceptanceError:
                pass
            else:
                raise AssertionError(f"{mode} accumulated incomplete propagation attempts")
            assert sleeps == [0.25, 0.5]
            assert [attempt for attempt, name in calls if name == "manifest.json"] == [1, 2, 3]

            # A valid but old HTTP200 manifest may persist beyond the former 50-second window.
            clock = [0.0]
            waits: list[float] = []
            stale_identity = json.loads(raw_manifest)
            stale_identity["sourceSha"] = "f" * 40
            def advance(seconds: float) -> None:
                waits.append(seconds)
                clock[0] += seconds
            def delayed(url: str, _maximum: int) -> bytes:
                name = urllib.parse.urlsplit(url).path.rsplit("/", 1)[-1]
                if name == "manifest.json":
                    return json.dumps(stale_identity).encode() if clock[0] < 60 else raw_manifest
                return expected_changelog if name == "changelog.json" else files[name]
            if mode == "live":
                count = verify_dev_channel_live(
                    pages_base, version, source_sha, 6, 10, delayed,
                    expected_changelog=expected_changelog, expected_manifest_sha=hashlib.sha256(raw_manifest).hexdigest(), sleeper=advance,
                )
            else:
                count = verify_dev_pages(pages_base, staged, version, source_sha, 6, 10, delayed, sleeper=advance)
            assert count == 16 and waits == [10, 20, 40] and clock[0] == 70

        # Bad staged bytes are an immutable build failure, not a Pages propagation condition.
        (staged / part_names[-1]).write_bytes(b"invalid local bytes")
        external_calls: list[str] = []
        sleeps = []
        try:
            verify_dev_pages(
                pages_base, staged, version, source_sha, 3, 0.25,
                lambda url, _maximum: external_calls.append(url) or b"", sleeper=sleeps.append,
            )
        except AcceptanceError:
            pass
        else:
            raise AssertionError("invalid immutable staged bytes were accepted")
        assert not external_calls and not sleeps

    with tempfile.TemporaryDirectory(prefix="dev-changelog-snapshot-") as directory:
        staged = Path(directory)
        raw_manifest = json.dumps(live_manifest()).encode()
        (staged / "manifest.json").write_bytes(raw_manifest)
        metadata_file = staged / "changelog.json"
        metadata_file.write_bytes(expected_changelog)
        for name, data in files.items():
            (staged / name).write_bytes(data)

        def accept_metadata(mode: str, fetch: Fetcher, *, attempts: int = 2,
                            expected: bytes = expected_changelog, override: Any = None) -> int:
            function = override or (verify_dev_channel_live if mode == "live" else verify_dev_pages)
            if mode == "live":
                return function(
                    pages_base, version, source_sha, attempts, 0, fetch,
                    expected_manifest_sha=hashlib.sha256(raw_manifest).hexdigest(),
                    expected_changelog=expected, sleeper=lambda _: None,
                )
            return function(pages_base, staged, version, source_sha, attempts, 0, fetch,
                            sleeper=lambda _: None)

        good = live_fetcher(live_manifest(), live_files)
        for invalid in (
            b"", b"{", b"[]", b"x" * 1026, "not bytes",
            json.dumps({"version": "1.5.0-dev.2", "changelog": "Wrong version."}).encode(),
        ):
            external: list[str] = []
            try:
                accept_metadata("live", lambda url, _max: external.append(url) or b"", expected=invalid)
            except AcceptanceError:
                pass
            else:
                raise AssertionError("invalid immutable live changelog was admitted")
            assert not external
            if isinstance(invalid, bytes):
                metadata_file.write_bytes(invalid)
                try:
                    accept_metadata("staged", lambda url, _max: external.append(url) or b"")
                except AcceptanceError:
                    pass
                else:
                    raise AssertionError("invalid immutable staged changelog was admitted")
                assert not external
        metadata_file.write_bytes(expected_changelog)
        held = staged / "held-changelog.json"
        metadata_file.rename(held)
        for kind in ("missing", "symlink", "directory"):
            if kind == "symlink":
                metadata_file.symlink_to(held)
            elif kind == "directory":
                metadata_file.mkdir()
            external = []
            try:
                accept_metadata("staged", lambda url, _max: external.append(url) or b"")
            except AcceptanceError:
                pass
            else:
                raise AssertionError("foreign immutable staged changelog was admitted: " + kind)
            assert not external
            if kind == "directory":
                metadata_file.rmdir()
            elif kind == "symlink":
                metadata_file.unlink()
        held.rename(metadata_file)

        different_notes = json.dumps({"version": version, "changelog": "Different valid notes."}).encode()
        for mode in ("live", "staged"):
            assert accept_metadata(mode, good) == 16
            drift = live_fetcher(live_manifest(), {**live_files, "changelog.json": different_notes})
            try:
                accept_metadata(mode, drift)
            except AcceptanceError:
                pass
            else:
                raise AssertionError(mode + " admitted same-version different note bytes")
            import inspect
            original = verify_dev_channel_live if mode == "live" else verify_dev_pages
            body = inspect.getsource(original)
            needle = "            if served_changelog != expected_changelog:"
            assert body.count(needle) == 1
            scope = dict(globals())
            exec(compile(body.replace(needle, "            if False:"),
                         "<omitted-dev-served-changelog-comparison>", "exec"), scope)
            assert accept_metadata(mode, drift, override=scope[original.__name__]) == 16
            assert accept_metadata(mode, good) == 16

            for failure in ("length", "content", "404"):
                events: list[tuple[int, str]] = []
                def propagating_metadata(url: str, maximum: int) -> bytes:
                    parsed = urllib.parse.urlsplit(url)
                    attempt = int(urllib.parse.parse_qs(parsed.query)["accept"][0].removeprefix(source_sha + "-"))
                    name = parsed.path.rsplit("/", 1)[-1]
                    events.append((attempt, name))
                    if attempt == 1 and name == "changelog.json":
                        if failure == "404":
                            raise AcceptanceError("metadata is not propagated")
                        return expected_changelog[:-1] if failure == "length" else different_notes
                    return good(url, maximum)
                assert accept_metadata(mode, propagating_metadata) == 16
                assert [name for attempt, name in events if attempt == 2] == [
                    "manifest.json", *part_names, "changelog.json"
                ]

            events = []
            def alternating_metadata(url: str, maximum: int) -> bytes:
                parsed = urllib.parse.urlsplit(url)
                attempt = int(urllib.parse.parse_qs(parsed.query)["accept"][0].removeprefix(source_sha + "-"))
                name = parsed.path.rsplit("/", 1)[-1]
                events.append((attempt, name))
                if (attempt % 2 == 1 and name == part_names[0]) or (
                    attempt % 2 == 0 and name == "changelog.json"
                ):
                    raise AcceptanceError("no attempt has complete firmware and metadata")
                return good(url, maximum)
            try:
                accept_metadata(mode, alternating_metadata, attempts=4)
            except AcceptanceError:
                pass
            else:
                raise AssertionError(mode + " accumulated firmware and metadata across attempts")
            assert [attempt for attempt, name in events if name == "manifest.json"] == [1, 2, 3, 4]
            assert accept_metadata(mode, good) == 16

    # Real ESP app descriptors require matching manifest elf_sha256 in freshly staged Dev Pages,
    # while live verification of an older pre-rollout Dev channel still rejects malformed/mismatched values.
    with tempfile.TemporaryDirectory(prefix="dev-elf-test-") as tmp:
        staged = Path(tmp)
        elf_files: dict[str, bytes] = {}
        elf_builds = []
        for idx, (chip, target, suffix, boot_offset) in enumerate(TARGETS, start=1):
            parts_list = []
            for name, offset, minimum, _maximum in expected_build_parts(target, suffix, boot_offset):
                if name == f"tesla-key-esp32{suffix}.bin":
                    buf = bytearray(max(minimum, 512))
                    buf[0] = 0xE9
                    struct.pack_into("<I", buf, 32, 0xABCD5432)
                    elf_digest = bytes([idx * 16 + i for i in range(32)])
                    buf[176:208] = elf_digest
                    content = bytes(buf)
                    part_entry = {"path": name, "offset": offset, "size": len(content),
                                  "sha256": hashlib.sha256(content).hexdigest(),
                                  "elf_sha256": elf_digest.hex()}
                else:
                    content = b"x" * minimum
                    part_entry = {"path": name, "offset": offset, "size": len(content),
                                  "sha256": hashlib.sha256(content).hexdigest()}
                elf_files[name] = content
                (staged / name).write_bytes(content)
                parts_list.append(part_entry)
            elf_builds.append({"chipFamily": chip, "parts": parts_list})
        elf_manifest = {
            "name": "tesla-key-esp32", "layoutVersion": 2, "sourceSha": source_sha,
            "version": version, "new_install_prompt_erase": True, "builds": elf_builds,
        }
        elf_changelog = json.dumps({"version": version, "changelog": "Bounded ELF change."}).encode()
        (staged / "changelog.json").write_bytes(elf_changelog)
        valid_raw = json.dumps(elf_manifest).encode()
        (staged / "manifest.json").write_bytes(valid_raw)

        def fetch_elf(raw_doc: bytes):
            def _fetch(url: str, _maximum: int) -> bytes:
                name = Path(urllib.parse.urlsplit(url).path).name
                return raw_doc if name == "manifest.json" else (elf_changelog if name == "changelog.json" else elf_files[name])
            return _fetch

        assert verify_dev_pages("https://example.com/firmware", staged, version, source_sha, 1, 0, fetch_elf(valid_raw)) == 16
        assert verify_dev_channel_live("https://example.com/firmware", version, source_sha, 1, 0, fetch_elf(valid_raw), expected_changelog=elf_changelog) == 16

        # Missing elf_sha256 on real ESP app is refused for staged Dev Pages, tolerated for pre-rollout live Dev.
        missing_elf = json.loads(valid_raw)
        del missing_elf["builds"][0]["parts"][2]["elf_sha256"]
        missing_raw = json.dumps(missing_elf).encode()
        (staged / "manifest.json").write_bytes(missing_raw)
        try:
            verify_dev_pages("https://example.com/firmware", staged, version, source_sha, 1, 0, fetch_elf(missing_raw))
        except AcceptanceError as exc:
            assert "requires manifest elf_sha256" in str(exc), str(exc)
        else:
            raise AssertionError("staged dev Pages accepted real ESP app without elf_sha256")
        assert verify_dev_channel_live("https://example.com/firmware", version, source_sha, 1, 0, fetch_elf(missing_raw), expected_changelog=elf_changelog) == 16

        # Mismatched elf_sha256 is refused in both staged and live modes.
        bad_elf = json.loads(valid_raw)
        bad_elf["builds"][0]["parts"][2]["elf_sha256"] = "1" * 64
        bad_raw = json.dumps(bad_elf).encode()
        (staged / "manifest.json").write_bytes(bad_raw)
        for mode in ("staged", "live"):
            try:
                if mode == "staged":
                    verify_dev_pages("https://example.com/firmware", staged, version, source_sha, 1, 0, fetch_elf(bad_raw))
                else:
                    verify_dev_channel_live("https://example.com/firmware", version, source_sha, 1, 0, fetch_elf(bad_raw), expected_changelog=elf_changelog)
            except AcceptanceError as exc:
                assert "elf_sha256 does not match" in str(exc), str(exc)
            else:
                raise AssertionError(f"{mode} dev Pages accepted mismatched elf_sha256")

        # All-zero elf_sha256 and non-app elf_sha256 are rejected by manifest parser.
        for label, mutate in (
            ("all-zero", lambda d: d["builds"][0]["parts"][2].__setitem__("elf_sha256", "0" * 64)),
            ("non-app", lambda d: d["builds"][0]["parts"][0].__setitem__("elf_sha256", "1" * 64)),
        ):
            doc = json.loads(valid_raw)
            mutate(doc)
            try:
                parse_dev_manifest_parts(json.dumps(doc).encode(), version, source_sha)
            except AcceptanceError:
                pass
            else:
                raise AssertionError(f"dev manifest parser accepted {label} elf_sha256")

    print("check-dev-pages self-test: PASS")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pages-base-url")
    parser.add_argument("--staged-site", type=Path)
    parser.add_argument("--verify-live", action="store_true",
                        help="verify the served dev channel against its own manifest (no staged site)")
    parser.add_argument("--version")
    parser.add_argument("--source-sha")
    parser.add_argument("--expected-manifest-sha",
                        help="expected SHA-256 of the served dev manifest.json")
    parser.add_argument("--expected-changelog-file", type=Path,
                        help="trusted expected changelog snapshot; required with --verify-live")
    parser.add_argument("--attempts", type=int, default=6)
    parser.add_argument("--interval", type=float, default=10.0)
    parser.add_argument("--timeout", type=float, default=20.0)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()

    if args.self_test:
        self_test()
        return 0

    if args.expected_manifest_sha is not None and not SHA256_RE.fullmatch(args.expected_manifest_sha):
        parser.error(f"--expected-manifest-sha must be 64 lowercase hex characters: {args.expected_manifest_sha!r}")

    if args.verify_live:
        if None in (args.pages_base_url, args.version, args.source_sha, args.expected_changelog_file) or args.staged_site is not None:
            parser.error("--verify-live needs --pages-base-url, --version, --source-sha and --expected-changelog-file, "
                         "and no --staged-site")
    elif None in (args.pages_base_url, args.staged_site, args.version, args.source_sha) or args.expected_changelog_file is not None:
        parser.error("--pages-base-url, --staged-site, --version and --source-sha are required")

    def network_fetch(url: str, maximum: int) -> bytes:
        last_error: AcceptanceError | None = None
        for attempt in range(1, 4):
            try:
                return fetch_https(url, maximum, args.timeout)
            except AcceptanceError as exc:
                last_error = exc
                if attempt < 3:
                    time.sleep(min(2.0 * attempt, 5.0))
        raise AcceptanceError(f"remote object fetch failed after three attempts: {last_error}")

    try:
        if args.verify_live:
            expected_changelog = read_expected_changelog(args.expected_changelog_file, args.version)
            count = verify_dev_channel_live(
                args.pages_base_url,
                args.version,
                args.source_sha,
                expected_changelog=expected_changelog, attempts=args.attempts,
                interval=args.interval,
                fetcher=network_fetch,
                expected_manifest_sha=args.expected_manifest_sha,
            )
        else:
            count = verify_dev_pages(
                args.pages_base_url,
                args.staged_site,
                args.version,
                args.source_sha,
                attempts=args.attempts,
                interval=args.interval,
                fetcher=network_fetch,
            )
    except (OSError, UnicodeError, AcceptanceError) as exc:
        print(f"dev Pages acceptance failed: {exc}", file=sys.stderr)
        return 1
    print(f"dev Pages acceptance: PASS ({count}/16 byte-bound parts plus changelog metadata)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
