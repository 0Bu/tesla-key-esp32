#!/usr/bin/env python3
"""Execute the actual bench acceptance recipes with inert HTTP and E2E command doubles."""

from pathlib import Path
import re
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
TARGET = "192.0.2.145"


def recipe(source: str, section: str) -> str:
    match = re.search(r"### " + section + r"\..*?```bash\n(.*?)```", source, re.S)
    assert match, f"missing {section} recipe"
    return match[1]


def run(block: str, have_target: bool, fail_diag: bool = False) -> tuple[int, list[str]]:
    with tempfile.TemporaryDirectory() as directory:
        calls = Path(directory) / "calls"
        # No nounset here: each published recipe must refuse an absent target itself.
        prefix = "set -eo pipefail\n"
        prefix += "unset DEVICE_IP\n"
        prefix += f"FAIL_DIAG={int(fail_diag)}\n"
        prefix += "export BENCH_UNCONFIGURED=1\n"
        prefix += "TARGET_HOST=198.51.100.9\n"
        prefix += "export RUN_COMMANDS=1 ALLOW_CHARGE_TOGGLE=1 RUN_ALL_COMMANDS=1\n"
        if have_target:
            prefix += f"DEVICE_IP={TARGET}\n"
        prefix += f"calls={shlex.quote(str(calls))}\n"
        prefix += r'''
curl() {
  for argument in "$@"; do
    case "$argument" in http://*) printf '%s\n' "$argument" >> "$calls" ;; esac
  done
  case "$*" in *"/diag?redact=1"*) [ "$FAIL_DIAG" = 0 ] || return 22 ;; esac
  printf '{}\n'
}
jq() { while IFS= read -r line; do :; done; printf '{}\n'; }
grep() { return 1; }
bash() {
  printf '%s %s %s %s %s\n' "${ESP32_URL-unset}" "${RUN_COMMANDS-unset}" \
    "${ALLOW_CHARGE_TOGGLE-unset}" "${RUN_ALL_COMMANDS-unset}" "$*" >> "$calls"
}
PATH=/nonexistent
'''
        completed = subprocess.run(
            ["bash", "-c", prefix + block], check=False, capture_output=True,
            text=True, timeout=10,
        )
        return completed.returncode, calls.read_text().splitlines() if calls.exists() else []


def check(health: str, e2e: str, snapshot: str) -> None:
    diagnostics = [f"http://{TARGET}/api/proxy/1/version", f"http://{TARGET}/diag?redact=1"]
    for block, expected in (
        (health, diagnostics),
        (e2e, [f"http://{TARGET} 0 0 0 scripts/e2e_evcc.sh"]),
        (snapshot, [f"http://{TARGET}/status"]),
    ):
        status, calls = run(block, True)
        assert status == 0 and calls == expected, (status, calls, expected)
        status, calls = run(block, False)
        assert status != 0 and not calls, ("missing target must stop before any request", status, calls)

    status, calls = run(health, True, fail_diag=True)
    assert status != 0 and calls[-1:] == [f"http://{TARGET}/diag?redact=1"], (
        "diagnostic transport failure must not be accepted as a healthy bench", status, calls)


def check_recovery_scope(scrub: str) -> None:
    recovery_script = shlex.quote(str(ROOT / "scripts/usb-recovery.sh"))
    with tempfile.TemporaryDirectory() as td:
        app_path = Path(td) / "app.bin"
        boot_path = Path(td) / "boot.bin"
        table_path = Path(td) / "table.bin"
        app_path.write_bytes(b"\x00" * 16)
        boot_path.write_bytes(b"\x00" * 16)
        table_path.write_bytes(b"\x00" * 16)
        prefix = f"""
export BOOTLOADER={shlex.quote(str(boot_path))} PARTITION_TABLE={shlex.quote(str(table_path))} BOOT_OFFSET=0x0
TARGET=esp32s3 PORT=/dev/null APP={shlex.quote(str(app_path))}
esptool() {{ printf '%s\\n' "$*"; }}
"""
        manual = "--before no-reset --after no-reset"
        modes = [(0, "--after no-reset", "--before no-reset --after hard-reset"), (1, manual, manual)]
        for no_auto_reset, write, activate in modes:
            body = (
                prefix
                + scrub
                + f"\nUSB_RECOVERY_SOURCE_ONLY=1 . {recovery_script}\n"
                + f"NO_AUTO_RESET={no_auto_reset} flash_recovery\n"
            )
            result = subprocess.run(["bash", "-c", body], capture_output=True, text=True, timeout=10)
            port_args = "--chip esp32s3 -p /dev/null"
            expected = [f"{port_args} {write} write_flash 0x20000 {app_path}",
                        f"{port_args} {activate} erase_region 0xf000 0x2000"]
            assert result.returncode == 0 and result.stdout.splitlines() == expected, result
        # Negative control: mismatched BOOT_OFFSET (e.g. 0x9000 NVS!) must be refused.
        bad_offset = (
            f"TARGET=esp32s3 PORT=/dev/null APP={shlex.quote(str(app_path))} "
            f"BOOTLOADER={shlex.quote(str(boot_path))} PARTITION_TABLE={shlex.quote(str(table_path))} BOOT_OFFSET=0x9000\n"
            "esptool() { printf '%s\\n' \"$*\"; }\n"
            f"USB_RECOVERY_SOURCE_ONLY=1 . {recovery_script}\n"
            "flash_recovery\n"
        )
        bad_res = subprocess.run(["bash", "-c", bad_offset], capture_output=True, text=True, timeout=10)
        assert bad_res.returncode != 0 and not bad_res.stdout.strip(), bad_res


def check_ship_reset() -> None:
    ship_script = shlex.quote(str(ROOT / "scripts/ship-deliver.sh"))
    with tempfile.TemporaryDirectory() as td:
        app_path = Path(td) / "app.bin"
        app_path.write_bytes(b"\x00" * 16)
        prefix = f"""
PORT=/dev/null TARGET=esp32s3 FAMILY=ESP32-S3 VERSION=1.2.3 APP={shlex.quote(str(app_path))} BOOT_IMAGE=boot.bin
python3() {{ return 0; }}
esptool() {{
  case "$*" in
    image-info*) printf 'Detected image type: ESP32-S3\\nApp version: 1.2.3\\n' ;;
    *chip-id*) echo 'Chip type: ESP32-S3' ;;
    *write_flash*) echo "$*"; [ "$FAIL_WRITE" = 0 ] ;;
    *erase_region*) echo "$*" ;;
    *) return 1 ;;
  esac
}}
"""
        for manual in (0, 1):
            for fail in (0, 1):
                script = (
                    f"NO_AUTO_RESET={manual} FAIL_WRITE={fail}\n"
                    + prefix
                    + f"SHIP_DELIVER_SOURCE_ONLY=1 . {ship_script}\n"
                    + "usb_flash\n"
                )
                result = subprocess.run(["bash", "-c", script], capture_output=True, text=True, timeout=10)
                write = "--before no-reset --after no-reset" if manual else "--after no-reset"
                reset = "no-reset" if manual else "hard-reset"
                port = "--chip esp32s3 -p /dev/null"
                expected = [f"{port} {write} write_flash 0x20000 {app_path}"]
                if not fail:
                    expected.append(f"{port} --before no-reset --after {reset} erase_region 0xf000 0x2000")
                assert (result.returncode != 0) == bool(fail), result
                assert result.stdout.splitlines()[2:] == expected, result


def check_local_port(block: str) -> None:
    """Run the published port gate before chip probing with a passive USB double."""
    for have_port in (False, True):
        with tempfile.TemporaryDirectory() as directory:
            calls, selected = Path(directory) / "calls", Path(directory) / "selected"
            prefix = "set -e\nunset PORT\n"
            prefix += f"calls={shlex.quote(str(calls))}\n"
            prefix += r'''
ioreg() {
  printf 'ioreg\n' >> "$calls"
  printf '"USB Product Name" = "USB Single Serial"\n'
  printf '"IOCalloutDevice" = "/dev/cu.usbmodemUNRELATED"\n'
}
'''
            if have_port:
                prefix += "PORT=/dev/cu.EXPLICIT_TEST\n"
            completed = subprocess.run(
                ["bash", "-c", prefix + block + '\nprintf "%s" "${PORT-}" > '
                 + shlex.quote(str(selected))], capture_output=True, text=True, timeout=10,
            )
            assert not calls.exists(), "port gate must not select a USB bridge"
            if have_port:
                assert completed.returncode == 0 and selected.read_text() == "/dev/cu.EXPLICIT_TEST"
            else:
                assert completed.returncode != 0 and not selected.exists(), "absent PORT must stop"


def check_auto_bench_contract(deploy_source: str, bench_source: str) -> None:
    """Verify automatic USB bench detection, foreign-firmware guard, and direct-vs-auto boundaries."""
    deploy_norm = " ".join(deploy_source.split())
    bench_norm = " ".join(bench_source.split())

    deploy_required = (
        "passive OS USB-serial scan without opening or resetting any port",
        "**do not probe or reset any board**",
        "skip bench acceptance without asking",
        'project_name == "tesla-key-esp32"',
        "confirm the running project from the same port’s fresh boot log",
        "never `nvs@0x9000/0x6000`",
        "**never overwrite foreign firmware**",
        "never skip failures after confirmation",
        "Validate the partition table first",
        "If the user **explicitly required** a bench test",
        "covers the local bench-isolation assumption",
    )
    for token in deploy_required:
        assert token in deploy_norm, f"deploy/SKILL.md missing auto-bench contract: {token}"

    bench_required = (
        "Direct `$deploy-bench` (or explicitly required bench test in `$deploy`)",
        "Automatic `$deploy` post-merge mode",
        "**do not probe or reset any board**",
        "skip bench acceptance without asking",
        "strictly excluding `nvs@0x9000/0x6000`",
        "Derive every subsequent read from that validated table",
        "0xabcd5432",
        'project_name == "tesla-key-esp32"',
        "confirm the running project from the same port’s fresh boot log",
        "**never overwrite foreign firmware**",
        "assume local USB bench-isolation under `$deploy` unless inventory, session context, or observed boot/runtime logs indicate a production or VIN-configured board in BLE range",
        "Direct `$deploy-bench` supports targeted cross-flashing of an identified bench running `daikin-altherma-esp32`",
        "hard stop and must be reported rather than skipped",
    )
    for token in bench_required:
        assert token in bench_norm, f"deploy-bench/SKILL.md missing auto-bench contract: {token}"


def main() -> None:
    deploy_source = (ROOT / ".agents/skills/deploy/SKILL.md").read_text()
    source = (ROOT / ".agents/skills/deploy-bench/SKILL.md").read_text()
    check_auto_bench_contract(deploy_source, source)
    deploy_norm = " ".join(deploy_source.split())
    bench_norm = " ".join(source.split())
    auto_controls = (
        (deploy_norm.replace("passive OS USB-serial scan without opening or resetting any port", "active serial probe"), bench_norm),
        (deploy_norm.replace("**do not probe or reset any board**", "probe every candidate port"), bench_norm),
        (deploy_norm.replace("**never overwrite foreign firmware**", "flash any ESP32 board"), bench_norm),
        (deploy_norm.replace("skip bench acceptance without asking", "ask the user for the missing port"), bench_norm),
        (deploy_norm.replace("never skip failures after confirmation", "skip failed checks too"), bench_norm),
        (deploy_norm, bench_norm.replace("Derive every subsequent read from that validated table", "Use fixed offsets")),
        (deploy_norm, bench_norm.replace("0xabcd5432", "0x00000000")),
        (deploy_norm, bench_norm.replace("confirm the running project from the same port’s fresh boot log", "trust the candidate header")),
        (deploy_norm, bench_norm.replace("strictly excluding `nvs@0x9000/0x6000`", "reading all flash regions")),
        (deploy_norm, bench_norm.replace('project_name == "tesla-key-esp32"', 'project_name != ""')),
        (deploy_norm, bench_norm.replace("Direct `$deploy-bench` supports targeted cross-flashing of an identified bench running `daikin-altherma-esp32`", "Cross-flashing is forbidden")),
        (deploy_norm, bench_norm.replace("assume local USB bench-isolation under `$deploy` unless inventory, session context, or observed boot/runtime logs indicate a production or VIN-configured board in BLE range", "always ask for isolation")),
    )
    for idx, (deploy_mut, bench_mut) in enumerate(auto_controls):
        assert (deploy_mut, bench_mut) != (deploy_norm, bench_norm), f"auto-bench control {idx} did not apply"
        try:
            check_auto_bench_contract(deploy_mut, bench_mut)
        except AssertionError:
            continue
        raise AssertionError(f"unsafe auto-bench contract mutation {idx} accepted")

    health, e2e, snapshot = (recipe(source, section) for section in ("5b", "5c", "5d"))
    check(health, e2e, snapshot)
    controls = (
        (health.replace("$DEVICE_IP", "$TARGET_HOST"), e2e),
        (health.replace(") || exit 1", ") || true"), e2e),
        (health + 'if [ "${BENCH_UNCONFIGURED:-0}" = 1 ]; then\n' + snapshot + 'fi\n', e2e),
        (health, e2e.replace('ESP32_URL="http://$DEVICE_IP" ', "")),
        (re.sub(r'^: .*\n', '', health, count=1, flags=re.M), e2e),
        (health, re.sub(r'^: .*\n', '', e2e, count=1, flags=re.M)),
        (health, e2e.replace("RUN_COMMANDS=0 ", "")),
        (health, e2e.replace("ALLOW_CHARGE_TOGGLE=0 ", "")),
        (health, e2e.replace("RUN_ALL_COMMANDS=0 ", "")),
    )
    for health_control, e2e_control in controls:
        assert (health_control, e2e_control) != (health, e2e), "control did not apply"
        try:
            check(health_control, e2e_control, snapshot)
        except AssertionError:
            continue
        raise AssertionError("unsafe target-binding mutation accepted")

    delegate_section = source.split("## 4. Execute the flash procedure", 1)[1].split("\n## 5.", 1)[0]
    [scrub] = re.findall(r"```bash\n(.*?)```", delegate_section, re.S)
    check_recovery_scope(scrub)
    check_ship_reset()
    try:
        check_recovery_scope("")
    except AssertionError:
        pass
    else:
        raise AssertionError("delegated recovery accepted inherited support-image writes")

    flash_script = (ROOT / "scripts/flash-esp32.sh").read_text()
    port_gate_match = re.search(r"require_explicit_port\(\) \{\n(.*?)\n\}", flash_script, re.S)
    assert port_gate_match, "missing require_explicit_port in scripts/flash-esp32.sh"
    port_gate = port_gate_match.group(1)
    check_local_port(port_gate)
    port_controls = (
        re.sub(r'^\s*: .*\n?', '', port_gate, count=1, flags=re.M),
        'if [ -z "${PORT:-}" ]; then PORT=/dev/cu.AUTO_SELECTED; fi\n' + port_gate,
    )
    for control in port_controls:
        assert control != port_gate, "port control did not apply"
        try:
            check_local_port(control)
        except AssertionError:
            continue
        raise AssertionError("unsafe local port selection accepted")
    print(f"deploy-target: PASS (target/port binding, read-only modes, app-only writes, auto-bench detection, "
          f"{len(controls) + len(port_controls) + len(auto_controls) + 1} negative controls; no live calls)")


if __name__ == "__main__":
    main()
