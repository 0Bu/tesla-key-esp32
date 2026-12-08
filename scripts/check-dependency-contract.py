#!/usr/bin/env python3
"""Validate the exact pinned ESP-IDF/tesla-ble/Espressif-component dependency and patch contract."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
from collections.abc import Callable


TARGETS = ("esp32", "esp32s3", "esp32c3", "esp32c6")
TOOLCHAIN = (
    "v6.1.1@sha256:"
    "2b4f966c37eaedc19542b0637a5f850b2eff9478d8e858192aa0073d92c2dc91\n"
)
IDF_VERSION = "6.1.1"
TESLA_GIT = "https://github.com/yoziru/tesla-ble.git"
TESLA_VERSION = "v6.4.0"
TESLA_RESOLVED_COMMIT = "67ec5c7ff8cf14664d76810d9f8e3fb4b499387a"
TESLA_COMPONENT_HASH = "31703ec6157614d0af85b799f5be7b40cc9cbeaa4e0194735add90f48da2c6a8"
LOCK_MANIFEST_HASH = "0e8d78f655968d12e68fb85d537db7097895c05267c1fa93148a1c7e7b2eb9e5"
# The host harness proves the PSA crypto port (patch 0006) against the Mbed TLS commit the firmware
# links (the host builds its builtin software drivers; the firmware sends AES-GCM through the ESP PSA
# driver). Its literal must equal this pin, and inside the pinned image (--idf-path) so must ESP-IDF's
# mbedtls submodule, so an IDF bump cannot leave that proof running on stale crypto.
MBEDTLS_COMMIT = "ce3f3485a121c100f58f36d700cb35b060f6e866"
HARNESS_SCRIPT = "scripts/test-tesla-ble-harness.sh"
IDF_MBEDTLS_SUBMODULE = "components/mbedtls/mbedtls"

# These digests deliberately cover comments, ordering and every transitive resolution. A reviewed
# dependency update changes this validator together with the lockfiles; a normal build may not
# silently rewrite an otherwise semantically plausible lock.
FILE_DIGESTS = {
    "scripts/nanopb-source.json": "9796c1535651f23ad95022b28781903ab38316b436b8a16188085db48a836123",
    "scripts/tesla-ble-patch-state.json": "a3122f023a5d43136248341617a8721b3009c76948cdf607ebf2194b863d89ae",
    "esp-idf-toolchain.txt": "af38d16f1d3fb2acb3e3e7dc02bc158a4b2ca69c26ed0c926aff3389dc8546c9",
    "main/idf_component.yml": "fbc1dea4cc05e43e7092587d764d37029d51ab1e615c1c010d17b699794648e8",
    "dependencies.lock.esp32": "5ff8fd42e6992e710cc2f8ea0441910ff00b0aab577bd7e795f3ecf08ebc12b1",
    "dependencies.lock.esp32s3": "acb6e58ceb4d16b14d99cfa8c875563df9b06aa8b3bf5af2d50a9e326af741b9",
    "dependencies.lock.esp32c3": "8efaa13da3638f561b6286805ab2a4f53d55bdfc8929c340fb7ee11bbe568532",
    "dependencies.lock.esp32c6": "9c3a5cdb97e008597d64858f55762a77cedb59fc9b8aaab613afdca1d59c50be",
}
PATCH_INVENTORY = (
    (
        "0004-drop-unused-parental-controls-actions.patch",
        "6984321d34bdafe900244d0fe18052cc015a5b42ba0cf4e12e8ed9fb08791743",
    ),
    (
        "0005-align-session-counter-replay-with-signer-go.patch",
        "60fe7ee4533d89c160a7a757692bec51aba8b82f312d5352d9c720d2057f36b0",
    ),
    (
        "0006-port-crypto-bindings-to-psa.patch",
        "7347b694ec9b8232aa6546748f5013ce80a4252317436b64054051114194c148",
    ),
    (
        "0007-fail-closed-on-request-entropy-errors.patch",
        "eb4c6dc7f653eb73f98a8609e3a350c6d9beeea63766a4dfcf8fce9cc9256c92",
    ),
    (
        "0008-bind-existing-session-info-key.patch",
        "213ac5d288e3e07b27a2a35bb8aee1989732128daf639c797f45714c1354473b",
    ),
)
# Espressif components resolved from their GitHub release sources: (name, repository, path in the
# repository, manifest ref, resolved commit, component hash, IDF requirement, targets).
ESPRESSIF_COMPONENTS = (
    ("espressif/mdns", "https://github.com/espressif/esp-protocols.git", "components/mdns",
     "mdns-v1.13.1", "d61a590e07e0df4c66e7ac43feeceb0f1e0866f9",
     "424ec62b386bdfc522466053dab9b06ff389539bfa3da7632f32ef033874ef80", ">=5.0", TARGETS),
    ("espressif/w5500", "https://github.com/espressif/esp-eth-drivers.git", "w5500",
     "1f19456ec90b60424583a4138c075a78e1ab2297", "1f19456ec90b60424583a4138c075a78e1ab2297",
     "ef3e00d7f747f8a7b1792a3d3987122bb47dc33f948417b914e494986cb16322", ">=6.0", ("esp32s3",)),
)
# Espressif components that carry a Git submodule resolve from the component registry instead: a
# Git resolution hashes the submodule's `.git` gitlink, whose `gitdir:` path depends on where the
# Component Manager cache sits, so its lock hash verifies only on the machine that wrote it. The
# registry archive is fixed bytes. (name, resolved version, component hash, IDF requirement,
# targets); the manifest pins each as "==<version>".
REGISTRY_URL = "https://components.espressif.com/"
ESPRESSIF_REGISTRY_COMPONENTS = (
    ("espressif/cjson", "1.7.19~2",
     "e788323270d90738662d66fffa910bfe1fba019bba087f01557e70c40485b469", ">=5.0", TARGETS),
    ("espressif/mqtt", "1.1.0",
     "fb18bc3b65aa8c94693a9811ffc322cca8a65d92d5ec84983d3e385080e3969c", ">=5.3", TARGETS),
)
MANIFEST_LOGICAL_LINES = (
    "dependencies:",
    '  idf: ">=6.1,<7.0"',
    "  espressif/mdns:",
    '    git: "https://github.com/espressif/esp-protocols.git"',
    '    path: "components/mdns"',
    '    version: "mdns-v1.13.1"',
    "  espressif/cjson:",
    '    version: "==1.7.19~2"',
    "  espressif/mqtt:",
    '    version: "==1.1.0"',
    "  espressif/w5500:",
    '    git: "https://github.com/espressif/esp-eth-drivers.git"',
    '    path: "w5500"',
    '    version: "1f19456ec90b60424583a4138c075a78e1ab2297"',
    "    rules:",
    '      - if: "target == esp32s3"',
    "  yoziru/tesla-ble:",
    f'    git: "{TESLA_GIT}"',
    f'    version: "{TESLA_VERSION}"',
)
LOCK_TESLA_BLOCK = (
    "  yoziru/tesla-ble:\n"
    f"    component_hash: {TESLA_COMPONENT_HASH}\n"
    "    dependencies:\n"
    "    - name: idf\n"
    "      version: '>=5.0.1'\n"
    "    source:\n"
    f"      git: {TESLA_GIT}\n"
    "      path: .\n"
    "      type: git\n"
    "    targets:\n"
    "    - esp32\n"
    "    - esp32s3\n"
    "    - esp32c3\n"
    "    - esp32c6\n"
    "    - esp32c5\n"
    f"    version: {TESLA_RESOLVED_COMMIT}\n"
)




def espressif_lock_block(name: str, git: str, path: str, commit: str, component_hash: str,
                         idf_requirement: str) -> str:
    return (
        f"  {name}:\n"
        f"    component_hash: {component_hash}\n"
        "    dependencies:\n"
        "    - name: idf\n"
        f"      version: '{idf_requirement}'\n"
        "    source:\n"
        f"      git: {git}\n"
        f"      path: {path}\n"
        "      type: git\n"
        f"    version: {commit}\n"
    )


def registry_lock_block(name: str, version: str, component_hash: str, idf_requirement: str) -> str:
    return (
        f"  {name}:\n"
        f"    component_hash: {component_hash}\n"
        "    dependencies:\n"
        "    - name: idf\n"
        "      require: private\n"
        f"      version: '{idf_requirement}'\n"
        "    source:\n"
        f"      registry_url: {REGISTRY_URL}\n"
        "      type: service\n"
        f"    version: {version}\n"
    )


def direct_dependencies(target: str) -> str:
    names = sorted(
        [name for name, *_, targets in ESPRESSIF_COMPONENTS if target in targets]
        + [name for name, *_, targets in ESPRESSIF_REGISTRY_COMPONENTS if target in targets]
        + ["idf", "yoziru/tesla-ble"]
    )
    return "direct_dependencies:\n" + "".join(f"- {name}\n" for name in names)


class DependencyError(RuntimeError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise DependencyError(message)


def read_regular(path: Path) -> bytes:
    require(not path.is_symlink() and path.is_file(), f"missing/unsafe dependency input: {path}")
    try:
        mode = path.stat().st_mode
    except OSError as exc:
        raise DependencyError(f"cannot stat dependency input {path}: {exc}") from exc
    require(stat.S_ISREG(mode), f"dependency input is not a regular file: {path}")
    try:
        return path.read_bytes()
    except OSError as exc:
        raise DependencyError(f"cannot read dependency input {path}: {exc}") from exc


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def decode(data: bytes, label: str) -> str:
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise DependencyError(f"{label} is not UTF-8 text") from exc


def logical_yaml_lines(text: str) -> tuple[str, ...]:
    return tuple(
        line.rstrip()
        for line in text.splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    )


def git_output(repository: Path, *args: str) -> str:
    try:
        completed = subprocess.run(
            ["git", "-c", f"safe.directory={repository}", "-C", str(repository), *args],
            check=True, capture_output=True, text=True, timeout=60,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise DependencyError(f"cannot read ESP-IDF Git metadata in {repository}: {exc}") from exc
    return completed.stdout


def check_idf_mbedtls(gitlink: str, submodule_head: str, expected: str = MBEDTLS_COMMIT) -> None:
    require(gitlink == f"160000 commit {expected}\t{IDF_MBEDTLS_SUBMODULE}\n",
            f"ESP-IDF {IDF_MBEDTLS_SUBMODULE} gitlink is not the harness Mbed TLS commit {expected}; "
            f"update MBEDTLS_REF in {HARNESS_SCRIPT} and rerun the V1 vectors")
    require(submodule_head == f"{expected}\n",
            f"ESP-IDF {IDF_MBEDTLS_SUBMODULE} checkout is not the harness Mbed TLS commit {expected}")


def validate_idf_mbedtls(idf_path: Path) -> None:
    require(idf_path.is_dir() and (idf_path / "tools/idf.py").is_file(),
            f"--idf-path is not an ESP-IDF checkout: {idf_path}")
    check_idf_mbedtls(
        git_output(idf_path, "ls-tree", "HEAD", "--", IDF_MBEDTLS_SUBMODULE),
        git_output(idf_path / IDF_MBEDTLS_SUBMODULE, "rev-parse", "HEAD"),
    )


def validate(root: Path) -> None:
    require(root.is_dir() and not root.is_symlink(), f"dependency root is missing/unsafe: {root}")

    toolchain_data = read_regular(root / "esp-idf-toolchain.txt")
    require(decode(toolchain_data, "esp-idf-toolchain.txt") == TOOLCHAIN,
            "esp-idf-toolchain.txt must pin exact ESP-IDF v6.1.1 and image digest")

    manifest_data = read_regular(root / "main/idf_component.yml")
    manifest_text = decode(manifest_data, "main/idf_component.yml")
    require(logical_yaml_lines(manifest_text) == MANIFEST_LOGICAL_LINES,
            f"main/idf_component.yml exact IDF/Espressif-component/tesla-ble {TESLA_VERSION} Git contract drifted")

    actual_locks = tuple(sorted(path.name for path in root.glob("dependencies.lock.*")))
    expected_locks = tuple(f"dependencies.lock.{target}" for target in TARGETS)
    require(actual_locks == tuple(sorted(expected_locks)),
            f"target lockfile inventory drifted: expected {sorted(expected_locks)}, got {list(actual_locks)}")

    for target in TARGETS:
        relative = f"dependencies.lock.{target}"
        lock_data = read_regular(root / relative)
        lock_text = decode(lock_data, relative)
        require(lock_text.count(LOCK_TESLA_BLOCK) == 1,
                f"{relative}: tesla-ble resolved commit/component hash/Git/targets drifted")
        require(
            lock_text.count(f"  idf:\n    source:\n      type: idf\n    version: {IDF_VERSION}\n") == 1,
            f"{relative}: resolved ESP-IDF version must be exactly {IDF_VERSION}")
        for name, git, path, _ref, commit, component_hash, idf_requirement, targets in (
                ESPRESSIF_COMPONENTS):
            block = espressif_lock_block(name, git, path, commit, component_hash, idf_requirement)
            if target in targets:
                require(lock_text.count(block) == 1,
                        f"{relative}: {name} resolved commit/component hash/Git source drifted")
            else:
                require(f"  {name}:\n" not in lock_text,
                        f"{relative}: {name} must resolve only for {', '.join(targets)}")
        for name, version, component_hash, idf_requirement, targets in (
                ESPRESSIF_REGISTRY_COMPONENTS):
            block = registry_lock_block(name, version, component_hash, idf_requirement)
            if target in targets:
                require(lock_text.count(block) == 1,
                        f"{relative}: {name} resolved version/component hash/registry source drifted")
            else:
                require(f"  {name}:\n" not in lock_text,
                        f"{relative}: {name} must resolve only for {', '.join(targets)}")
        require(lock_text.count(f"target: {target}\n") == 1,
                f"{relative}: lock target must be exactly {target}")
        require(lock_text.count(f"manifest_hash: {LOCK_MANIFEST_HASH}\n") == 1,
                f"{relative}: manifest hash drifted")
        require(lock_text.count(direct_dependencies(target)) == 1,
                f"{relative}: direct dependency inventory/order drifted")

    patch_dir = root / "patches/tesla-ble"
    require(patch_dir.is_dir() and not patch_dir.is_symlink(),
            f"tesla-ble patch directory is missing/unsafe: {patch_dir}")
    entries = tuple(sorted(path.name for path in patch_dir.iterdir()))
    expected_patch_names = tuple(name for name, _ in PATCH_INVENTORY)
    require(entries == expected_patch_names,
            f"tesla-ble ordered patch filename inventory drifted: {entries}")
    for name, expected_digest in PATCH_INVENTORY:
        actual_digest = sha256(read_regular(patch_dir / name))
        require(actual_digest == expected_digest,
                f"tesla-ble patch digest drifted: {name}")

    for relative, expected_digest in FILE_DIGESTS.items():
        actual_digest = sha256(read_regular(root / relative))
        require(actual_digest == expected_digest,
                f"reviewed dependency file byte digest drifted: {relative}")

    cmake_text = decode(read_regular(root / "CMakeLists.txt"), "CMakeLists.txt")
    log_policy = (
        'idf_component_get_property(TESLA_BLE_COMPONENT_LIB yoziru__tesla-ble COMPONENT_LIB)',
        'target_compile_definitions(${TESLA_BLE_COMPONENT_LIB} PRIVATE TESLA_BLE_LOG_LEVEL=2)',
    )
    require(all(cmake_text.count(line) == 1 for line in log_policy),
            "BLE library log policy must privately select INFO on the pinned component")
    harness_text = decode(read_regular(root / HARNESS_SCRIPT), HARNESS_SCRIPT)
    require('CXX="$CXX" python3 "$ROOT_DIR/test/test_dependency_guards.py" --component "$TB_DIR"' in harness_text and
            'python3 "$ROOT_DIR/test/test_dependency_guards.py" --component "$TB_DIR" --sanitize' in harness_text,
            "native dependency failure/logging guards must execute in the real-library harness")
    require(harness_text.count('TB_LOG_FLAGS="-DTESLA_BLE_LOG_LEVEL=2"') == 1 and
            harness_text.count('"$TB_LOG_FLAGS"') == 2 and
            '--cache-salt "$CC $CXX mbedtls-$MBEDTLS_REF loglevel-2"' in harness_text and
            'TB_PROOF="$(admit_or_fail tesla-ble --root "$ROOT_DIR"' in harness_text and
            'NANOPB_PROOF="$(admit_or_fail nanopb --root "$ROOT_DIR"' in harness_text and
            harness_text.count('python3 "$ROOT_DIR/scripts/dependency_source.py" harness-preflight') == 1,
            "BLE library harness log policy/object-cache key drifted")
    require(harness_text.count("MBEDTLS_REF=") == 1 and
            harness_text.count(f'\nMBEDTLS_REF="{MBEDTLS_COMMIT}"\n') == 1,
            f"{HARNESS_SCRIPT}: harness Mbed TLS commit must be exactly {MBEDTLS_COMMIT}")


def probe_harness_invocations(source: str) -> None:
    """Execute the whole shipped shell with passive tools and disposable fake dependencies."""
    with tempfile.TemporaryDirectory(prefix="dependency-harness-flow-") as directory:
        work = Path(directory)
        (work / "scripts").mkdir()
        (work / "scripts/test-tesla-ble-harness.sh").write_text(source)
        applier = work / "scripts/apply-tesla-ble-patches.sh"
        applier.write_text("#!/bin/sh\nexit 0\n")
        applier.chmod(0o700)
        component = work / "cache/tesla-patched"
        (component / "src").mkdir(parents=True)
        (component / "generated/src").mkdir(parents=True)
        (component / "idf_component.yml").write_text(f'version: "{TESLA_VERSION[1:]}"\n')
        (component / "src/fake.cpp").write_text("int fake;\n")
        (work / "main").mkdir()
        (work / "main/idf_component.yml").write_text(
            f'dependencies:\n  yoziru/tesla-ble:\n    version: "{TESLA_VERSION}"\n')
        nanopb = work / "cache/nanopb-pristine"
        nanopb.mkdir(parents=True)
        for name in ("pb_common.c", "pb_decode.c", "pb_encode.c"):
            (nanopb / name).write_text("int fake;\n")
        cache = work / "cache"
        (cache / ("mbedtls-" + MBEDTLS_COMMIT)).mkdir(parents=True)
        tools = work / "bin"
        tools.mkdir()
        # Generators and compiler/archive tools are passive here. Trace the new whole-method
        # generator and native guards through the actual shell, including failure propagation.
        stub = '''import json,os,sys
from pathlib import Path
args=sys.argv[1:]
if Path(sys.argv[0]).name=="python3":
    if args and args[0].endswith("/test/generate_ble_deferred_adapter.py"):
        with Path(os.environ["FLOW_TRACE"]).open("a") as out: out.write(json.dumps(args)+"\\n")
        if os.environ["FLOW_FAIL_GUARD"]=="generate": raise SystemExit(37)
    elif args and args[0].endswith("/test/test_dependency_guards.py"):
        with Path(os.environ["FLOW_TRACE"]).open("a") as out: out.write(json.dumps(args)+"\\n")
        kind="sanitize" if "--sanitize" in args else "normal"
        if os.environ["FLOW_FAIL_GUARD"]==kind: raise SystemExit(37)
    elif args and args[0].endswith("/scripts/dependency_source.py"):
        role=args[1]
        if role=="harness-preflight": print("{}")
        elif role in ("nanopb","tesla-ble"):
            source=args[args.index("--workspace")+1] if "--workspace" in args else args[args.index("--source")+1]
            objects=Path(args[args.index("--object-root")+1])/role
            objects.mkdir(parents=True,exist_ok=True)
            print(json.dumps({"source":source,"objectDirectory":str(objects)}))
        else: raise SystemExit(2)
    elif args and args[0]=="-c":
        if len(args)==3 and "json.loads" in args[1]:
            key="objectDirectory" if "objectDirectory" in args[1] else "source"
            print(json.loads(args[2])[key])
        else: print("0"*64)
    elif args and args[0]=="-": sys.stdin.read()
    else: raise SystemExit(2)
else: raise SystemExit(2)
'''
        # These tools have no Python behavior to exercise. Keep their exact inert effects in
        # shell so every full-source flow/mutation does not start an interpreter per fake object.
        shell_stubs = {
            "git": '''if [ "${1-}" = -C ]; then shift 2; fi
if [ "${1-}" = status ]; then exit 0; fi
previous= last=
for argument do previous=$last; last=$argument; done
[ "$previous" = rev-parse ] && [ "$last" = HEAD ] || exit 2
printf '%s\\n' "$FLOW_MBEDTLS_COMMIT"
''',
            "compiler": '''while [ "$#" -gt 0 ]; do
  if [ "$1" = -o ]; then
    shift
    [ "$#" -gt 0 ] || exit 2
    parent=.
    case "$1" in */*) parent=${1%/*}; [ -n "$parent" ] || parent=/ ;; esac
    mkdir -p "$parent" || exit 2
    printf '#!/bin/sh\\nexit 0\\n' > "$1" || exit 2
    chmod 700 "$1" || exit 2
    exit 0
  fi
  shift
done
exit 0
''',
            "uname": 'printf \'%s\\n\' "$FLOW_SYSTEM"\n',
            "ar": "exit 0\n",
        }
        for name, body in {**shell_stubs, "python3": stub}.items():
            tool = tools / name
            tool.write_text(("#!" + sys.executable if name == "python3" else "#!/bin/sh") + "\n" + body)
            tool.chmod(0o700)
        env = os.environ.copy()
        for name in list(env):
            if name in ("OTA_SIGNING_KEY", "OTA_SIGNING_KEY_FILE", "GH_TOKEN", "GITHUB_TOKEN",
                        "BASH_ENV", "ENV", "PYTHONPATH", "PYTHONHOME") or name.startswith("BASH_FUNC_"):
                env.pop(name, None)
        env.update(PATH=str(tools) + os.pathsep + env.get("PATH", os.defpath),
                   CC=str(tools / "compiler"), CXX=str(tools / "compiler"),
                   CACHE_DIR=str(cache), FLOW_MBEDTLS_COMMIT=MBEDTLS_COMMIT)
        for system, failure in (("Linux", ""), ("Darwin", ""),
                                ("Linux", "normal"), ("Linux", "sanitize"),
                                ("Darwin", "normal"), ("Linux", "generate"),
                                ("Darwin", "generate")):
            build = work / ("host-" + system)
            library = build / ("mbedtls-" + MBEDTLS_COMMIT) / "tf-psa-crypto/core/libtfpsacrypto.a"
            library.parent.mkdir(parents=True, exist_ok=True)
            library.write_text("passive archive\n")
            (build / ("mbedtls-" + MBEDTLS_COMMIT) / ".build-key").write_text("0" * 64 + "\n")
            trace = work / (system + "-" + (failure or "success") + ".jsonl")
            env.update(BUILD_DIR=str(build), FLOW_SYSTEM=system, FLOW_TRACE=str(trace),
                       FLOW_FAIL_GUARD=failure)
            try:
                run = subprocess.run(["/bin/bash", str(work / "scripts/test-tesla-ble-harness.sh"),
                                      "--require-all"], env=env, cwd=work,
                                     capture_output=True, text=True, timeout=10)
            except subprocess.TimeoutExpired as exc:
                raise DependencyError("native dependency harness invocation flow timed out") from exc
            calls = [json.loads(line) for line in trace.read_text().splitlines()] if trace.exists() else []
            normal = [str(work / "test/test_dependency_guards.py"), "--component", str(component)]
            generate = [str(work / "test/generate_ble_deferred_adapter.py"), str(work), str(build)]
            expected = [normal, normal + ["--sanitize"]] if system == "Linux" else [normal]
            if failure == "normal":
                expected = [normal]
            expected = [generate] + expected
            if failure == "generate":
                expected = [generate]
            expected_exit = 37 if failure else 0
            success_message = "PASS: tesla-ble integration harness verified successfully"
            require(run.returncode == expected_exit and calls == expected and
                    (success_message in run.stdout) == (not failure),
                    "native dependency harness invocation flow skipped or changed a guard: " + system)


def copy_fixture(root: Path, destination: Path) -> None:
    for relative in (*FILE_DIGESTS, HARNESS_SCRIPT, "CMakeLists.txt"):
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(root / relative, target)
    patch_dir = destination / "patches/tesla-ble"
    patch_dir.mkdir(parents=True, exist_ok=True)
    for name, _ in PATCH_INVENTORY:
        shutil.copy2(root / "patches/tesla-ble" / name, patch_dir / name)


def mutate_text(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    require(text.count(old) >= 1, f"self-test mutation source missing: {old}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")


def self_test(root: Path) -> None:
    validate(root)
    harness = (root / HARNESS_SCRIPT).read_text()
    probe_harness_invocations(harness)
    start = 'echo "[harness] Executing dependency failure/logging guards..."'
    assert harness.count(start) == 1
    for changed in (
        harness.replace(start, "if false; then\n" + start) + "\nfi\n",
        harness.replace(start, "exit 0\n" + start),
        harness.replace('if [ "$(uname -s)" = Linux ]; then', 'if false; then'),
        harness.replace('--component "$TB_DIR" --sanitize', '--sanitize'),
        harness.replace('--component "$TB_DIR"\n', '--component "$TB_DIR" || true\n'),
        harness.replace('--component "$TB_DIR" --sanitize\n', '--component "$TB_DIR" --sanitize || true\n'),
        harness.replace('python3 "$ROOT_DIR/test/generate_ble_deferred_adapter.py" "$ROOT_DIR" "$BUILD_DIR"',
                        '# omitted whole-method generation'),
        harness.replace('python3 "$ROOT_DIR/test/generate_ble_deferred_adapter.py" "$ROOT_DIR" "$BUILD_DIR"',
                        'python3 "$ROOT_DIR/test/generate_ble_deferred_adapter.py" "$ROOT_DIR" "$BUILD_DIR" || true'),
    ):
        try:
            probe_harness_invocations(changed)
        except DependencyError as exc:
            require("invocation flow" in str(exc), "unexpected harness flow control failure")
        else:
            raise AssertionError("skipped/changed native dependency guard invocation was accepted")

    def text(relative: str, old: str, new: str) -> Callable[[Path], None]:
        return lambda fixture: mutate_text(fixture / relative, old, new)

    mutations: tuple[tuple[str, Callable[[Path], None], str], ...] = (
        ("toolchain-version", text("esp-idf-toolchain.txt", "v6.1.1", "v6.0"),
         "exact ESP-IDF v6.1.1"),
        ("toolchain-image", text("esp-idf-toolchain.txt", "2b4f9", "3b4f9"),
         "exact ESP-IDF v6.1.1"),
        ("manifest-version", text("main/idf_component.yml", f'version: "{TESLA_VERSION}"',
                                  'version: "v6.3.0"'), f"{TESLA_VERSION} Git contract"),
        ("manifest-git", text("main/idf_component.yml", TESLA_GIT,
                              "https://example.invalid/tesla-ble.git"), f"{TESLA_VERSION} Git contract"),
        ("manifest-component-ref", text("main/idf_component.yml", '"mdns-v1.13.1"',
                                        '"mdns-v1.13.0"'), "Espressif-component"),
        ("manifest-w5500-rule", text("main/idf_component.yml", "target == esp32s3",
                                     "target != esp32s3"), "Espressif-component"),
        ("resolved-commit", text("dependencies.lock.esp32", TESLA_RESOLVED_COMMIT,
                                 "0" * 40), "resolved commit/component hash"),
        ("component-hash", text("dependencies.lock.esp32s3", TESLA_COMPONENT_HASH,
                                 "0" * 64), "resolved commit/component hash"),
        ("resolved-target", text("dependencies.lock.esp32c3", "    - esp32c6\n", ""),
         "resolved commit/component hash"),
        ("lock-target", text("dependencies.lock.esp32c6", "target: esp32c6",
                             "target: esp32c5"), "lock target must be exactly"),
        ("lock-idf", text("dependencies.lock.esp32s3", f"version: {IDF_VERSION}\n",
                          "version: 6.1.0\n"), "resolved ESP-IDF version"),
        ("component-commit", text("dependencies.lock.esp32c3",
                                  "d61a590e07e0df4c66e7ac43feeceb0f1e0866f9", "1" * 40),
         "espressif/mdns resolved commit"),
        ("component-source", text("dependencies.lock.esp32s3",
                                  "https://github.com/espressif/esp-eth-drivers.git",
                                  "https://example.invalid/esp-eth-drivers.git"),
         "espressif/w5500 resolved commit"),
        ("manifest-registry-version", text("main/idf_component.yml", '"==1.7.19~2"',
                                           '"^1.7.19"'), "Espressif-component"),
        ("registry-version", text("dependencies.lock.esp32", "version: 1.7.19~2\n",
                                  "version: 1.7.19~1\n"), "espressif/cjson resolved version"),
        ("registry-hash", text("dependencies.lock.esp32c6",
                               "fb18bc3b65aa8c94693a9811ffc322cca8a65d92d5ec84983d3e385080e3969c",
                               "0" * 64), "espressif/mqtt resolved version"),
        ("registry-to-git", text("dependencies.lock.esp32s3",
                                 f"      registry_url: {REGISTRY_URL}\n      type: service\n"
                                 "    version: 1.1.0\n",
                                 "      git: https://github.com/espressif/esp-mqtt.git\n"
                                 "      path: .\n      type: git\n"
                                 "    version: 1a1e5788a5cf57a0f44a3c6c061407f6c9be1026\n"),
         "espressif/mqtt resolved version"),
        ("w5500-other-target", text("dependencies.lock.esp32c6", "  idf:\n",
                                    "  espressif/w5500:\n    version: 1\n  idf:\n"),
         "espressif/w5500 must resolve only for esp32s3"),
        ("transitive-drift", text("dependencies.lock.esp32", "version: 3.0.0",
                                  "version: 2.0.0"), "file byte digest drifted"),
        ("patch-byte", text("patches/tesla-ble/0004-drop-unused-parental-controls-actions.patch",
                            "CarServer", "Carserver"), "patch digest drifted"),
        ("patch-state-manifest", text("scripts/tesla-ble-patch-state.json",
                                     '"schema": 1', '"schema": 2'), "reviewed dependency file byte digest drifted"),
        ("missing-lock", lambda fixture: (fixture / "dependencies.lock.esp32c6").unlink(),
         "lockfile inventory drifted"),
        ("extra-lock", lambda fixture: shutil.copy2(fixture / "dependencies.lock.esp32",
                                                    fixture / "dependencies.lock.esp32c5"),
         "lockfile inventory drifted"),
        ("renamed-patch", lambda fixture: (fixture / "patches/tesla-ble" / PATCH_INVENTORY[0][0]).rename(
            fixture / "patches/tesla-ble/0006-renamed.patch"), "patch filename inventory drifted"),
        ("missing-patch", lambda fixture: (fixture / "patches/tesla-ble" / PATCH_INVENTORY[1][0]).unlink(),
         "patch filename inventory drifted"),
        ("extra-patch", lambda fixture: shutil.copy2(
            fixture / "patches/tesla-ble" / PATCH_INVENTORY[0][0],
            fixture / "patches/tesla-ble/0006-extra.patch"), "patch filename inventory drifted"),
        ("library-log-level", text("CMakeLists.txt", "PRIVATE TESLA_BLE_LOG_LEVEL=2", "PRIVATE TESLA_BLE_LOG_LEVEL=3"),
         "BLE library log policy"),
        ("library-log-scope", text("CMakeLists.txt", "PRIVATE TESLA_BLE_LOG_LEVEL=2", "PUBLIC TESLA_BLE_LOG_LEVEL=2"),
         "BLE library log policy"),
        ("harness-log-level", text(HARNESS_SCRIPT, 'TB_LOG_FLAGS="-DTESLA_BLE_LOG_LEVEL=2"', 'TB_LOG_FLAGS="-DTESLA_BLE_LOG_LEVEL=3"'),
         "BLE library harness log policy"),
        ("harness-mbedtls", text(HARNESS_SCRIPT, MBEDTLS_COMMIT, "0" * 40),
         "harness Mbed TLS commit"),
        ("missing-dependency-native-guards", text(HARNESS_SCRIPT,
            'CXX="$CXX" python3 "$ROOT_DIR/test/test_dependency_guards.py" --component "$TB_DIR"',
            '# omitted native dependency guards'), "native dependency failure/logging guards"),
        ("missing-dependency-sanitizer-guards", text(HARNESS_SCRIPT,
            'python3 "$ROOT_DIR/test/test_dependency_guards.py" --component "$TB_DIR" --sanitize',
            'true # omitted native dependency sanitizer guards'), "native dependency failure/logging guards"),
        ("harness-mbedtls-override", text(HARNESS_SCRIPT, 'MBEDTLS_DIR="',
                                          'MBEDTLS_REF="main"\nMBEDTLS_DIR="'),
         "harness Mbed TLS commit"),
    )

    for name, mutate, expected in mutations:
        with tempfile.TemporaryDirectory(prefix=f"dependency-contract-{name}-") as directory:
            fixture = Path(directory)
            copy_fixture(root, fixture)
            mutate(fixture)
            try:
                validate(fixture)
            except DependencyError as exc:
                require(expected in str(exc),
                        f"self-test {name} failed for the wrong reason: {exc}")
            else:
                raise DependencyError(f"self-test accepted dependency mutation: {name}")

    good_gitlink = f"160000 commit {MBEDTLS_COMMIT}\t{IDF_MBEDTLS_SUBMODULE}\n"
    check_idf_mbedtls(good_gitlink, f"{MBEDTLS_COMMIT}\n")
    for name, gitlink, head in (
        ("idf-gitlink", good_gitlink.replace(MBEDTLS_COMMIT, "1" * 40), f"{MBEDTLS_COMMIT}\n"),
        ("idf-gitlink-missing", "", f"{MBEDTLS_COMMIT}\n"),
        ("idf-checkout", good_gitlink, f"{'2' * 40}\n"),
    ):
        try:
            check_idf_mbedtls(gitlink, head)
        except DependencyError as exc:
            require("harness Mbed TLS commit" in str(exc),
                    f"self-test {name} failed for the wrong reason: {exc}")
        else:
            raise DependencyError(f"self-test accepted ESP-IDF Mbed TLS drift: {name}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--idf-path", type=Path,
                        help="pinned ESP-IDF checkout whose mbedtls submodule must match the harness")
    args = parser.parse_args()
    root = args.root.absolute()
    try:
        validate(root)
        if args.idf_path is not None:
            validate_idf_mbedtls(args.idf_path.absolute())
        if args.self_test:
            self_test(root)
    except (DependencyError, OSError, UnicodeError) as exc:
        print(f"dependency-contract: {exc}", file=sys.stderr)
        return 1
    print(
        "dependency-contract: PASS "
        f"(ESP-IDF v6.1.1, {len(TARGETS)} locks, tesla-ble {TESLA_VERSION}, "
        f"{len(ESPRESSIF_COMPONENTS)} Espressif Git + "
        f"{len(ESPRESSIF_REGISTRY_COMPONENTS)} registry components, "
        f"{len(PATCH_INVENTORY)} patches"
        + (", image Mbed TLS = harness" if args.idf_path is not None else "")
        + (", mutation canaries" if args.self_test else "")
        + ")"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
