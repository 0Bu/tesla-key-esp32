#!/usr/bin/env python3
"""Safely provision tesla-key-esp32 through its transactional HTTP APIs.

This tool deliberately does *not* generate or flash an NVS partition image.  A
generated image covers the complete 0x6000-byte NVS partition and would erase
the vehicle private key, pairing sessions and every configuration key that was
not present in the generator CSV.

First-time setup (join the ``tesla-key-esp32-setup`` access point first)::

    python3 provision.py --url http://192.168.4.1 --ssid MyNetwork --vin 5YJ...

Changing WiFi on an already reachable device uses ``POST /set_wifi`` and its
one-shot rollback transaction::

    python3 provision.py --url http://tesla-key-esp32.local --ssid MyNetwork

The WiFi password is prompted without echo.  Automation can use
``--password-stdin`` or a mode-0600 ``--password-file``.  An open network must
be selected explicitly with ``--open-network``.
"""

from __future__ import annotations

import argparse
import getpass
import http.client
import json
import math
import os
import pathlib
import re
import stat
import sys
import urllib.error
import urllib.parse
import urllib.request
import zlib


DEFAULT_TIMEOUT = 15.0
MAX_RESPONSE_BYTES = 262144
MAX_REDIRECTS = 2
VIN_RE = re.compile(r"^[A-HJ-NPR-Z0-9]{17}$")
SETUP_PORTAL_MARKERS = (
    "<title>tesla-key-esp32 · setup</title>",
    'action="/save"',
    'name="ssid"',
    'name="pass"',
)


class ProvisionError(RuntimeError):
    """A safe, user-actionable provisioning failure."""


def normalize_base_url(value: str) -> str:
    value = value.strip().rstrip("/")
    try:
        parsed = urllib.parse.urlsplit(value)
    except ValueError as error:
        raise ProvisionError(f"invalid --url: {error}") from error
    if parsed.scheme != "http" or not parsed.netloc or parsed.path not in ("", "/"):
        raise ProvisionError("--url must be an HTTP origin, for example http://192.168.4.1")
    if parsed.query or parsed.fragment or parsed.username is not None or parsed.password is not None:
        raise ProvisionError("--url must not contain credentials, a query string or fragment")
    normalized = urllib.parse.urlunsplit((parsed.scheme, parsed.netloc, "", "", ""))
    url_origin(normalized)
    return normalized


def validate_vin(value: str) -> str:
    value = value.strip(" \t\r\n")
    if not value.isascii():
        raise ProvisionError("VIN must contain only ASCII letters and digits")
    vin = value.upper()
    if vin and not VIN_RE.fullmatch(vin):
        raise ProvisionError("VIN must be 17 uppercase letters/digits excluding I, O and Q")
    return vin


def validate_wifi(ssid: str, password: str, *, allow_open: bool = False) -> None:
    if "\0" in ssid or "\0" in password:
        raise ProvisionError("SSID and password must not contain NUL bytes")
    try:
        ssid_len = len(ssid.encode("utf-8"))
        password_len = len(password.encode("utf-8"))
    except UnicodeEncodeError as error:
        raise ProvisionError("SSID and password must be valid UTF-8") from error
    if not 1 <= ssid_len <= 32:
        raise ProvisionError("SSID must be 1-32 UTF-8 bytes")
    if not password:
        if allow_open:
            return
        raise ProvisionError("empty WiFi password is refused; pass --open-network explicitly for an open network")
    raw_psk = password_len == 64 and len(password) == 64 and re.fullmatch(r"[0-9A-Fa-f]{64}", password)
    if not (8 <= password_len <= 63 or raw_psk):
        raise ProvisionError(
            "WiFi password must be 8-63 UTF-8 bytes or exactly 64 ASCII hex characters "
            "(raw PSK); use --open-network for an empty password"
        )


def read_password(args: argparse.Namespace) -> str:
    if args.password is not None:
        raise ProvisionError(
            "--password is refused because command-line secrets leak through shell history and "
            "process listings; use the prompt, --password-stdin or --password-file"
        )
    if args.open_network:
        return ""
    if args.password_stdin:
        value = sys.stdin.readline()
        if value == "":
            raise ProvisionError("--password-stdin received no data")
        stripped = value.rstrip("\r\n")
        if not stripped:
            raise ProvisionError("empty WiFi password is refused; pass --open-network explicitly for an open network")
        return stripped
    if args.password_file:
        path = pathlib.Path(args.password_file)
        if not hasattr(os, "O_NOFOLLOW"):
            raise ProvisionError("platform has no fail-closed O_NOFOLLOW support")
        flags = os.O_RDONLY | os.O_NOFOLLOW | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_CLOEXEC", 0)
        try:
            fd = os.open(path, flags)
        except OSError as error:
            raise ProvisionError(f"cannot read password file {path}: {error}") from error
        try:
            st = os.fstat(fd)
            if not stat.S_ISREG(st.st_mode):
                raise ProvisionError(f"password file {path} must be a regular non-symlink file")
            mode = stat.S_IMODE(st.st_mode)
            if mode & 0o077:
                raise ProvisionError(f"password file {path} must not be group/world accessible (use chmod 600)")
            if st.st_size > 4096:
                raise ProvisionError(f"password file {path} exceeds 4096 bytes")
            raw = os.read(fd, 4097)
            if len(raw) > 4096:
                raise ProvisionError(f"password file {path} exceeds 4096 bytes")
            stripped = raw.decode("utf-8").rstrip("\r\n")
            if not stripped:
                raise ProvisionError("empty WiFi password is refused; pass --open-network explicitly for an open network")
            return stripped
        except (OSError, UnicodeDecodeError) as error:
            raise ProvisionError(f"cannot read password file {path}: {error}") from error
        finally:
            os.close(fd)
    if not sys.stdin.isatty():
        raise ProvisionError(
            "no interactive terminal for the password prompt; use --password-stdin, "
            "--password-file or --open-network"
        )
    value = getpass.getpass("WiFi password (not echoed): ")
    if not value:
        raise ProvisionError("empty WiFi password is refused; pass --open-network explicitly for an open network")
    return value


def decode_response_body(raw: bytes, encoding: str, path: str) -> str:
    norm = encoding.strip().lower()
    if norm in ("", "identity"):
        if len(raw) > MAX_RESPONSE_BYTES:
            raise ProvisionError(f"{path} response exceeds {MAX_RESPONSE_BYTES} bytes")
        return raw.decode("utf-8", "replace")
    if norm == "gzip":
        try:
            decompressor = zlib.decompressobj(16 + zlib.MAX_WBITS)
            decoded = decompressor.decompress(raw, MAX_RESPONSE_BYTES + 1)
            if len(decoded) > MAX_RESPONSE_BYTES or decompressor.unconsumed_tail:
                raise ProvisionError(f"{path} decompressed response exceeds {MAX_RESPONSE_BYTES} bytes")
            tail = decompressor.flush()
            if len(decoded) + len(tail) > MAX_RESPONSE_BYTES:
                raise ProvisionError(f"{path} decompressed response exceeds {MAX_RESPONSE_BYTES} bytes")
            if not decompressor.eof:
                raise ProvisionError(f"{path} returned a truncated gzip response")
            return (decoded + tail).decode("utf-8", "replace")
        except zlib.error as error:
            raise ProvisionError(f"{path} returned invalid gzip content: {error}") from error
    raise ProvisionError(f"{path} returned unsupported Content-Encoding: {encoding}")


def url_origin(url: str) -> tuple[str, str, int]:
    try:
        parsed = urllib.parse.urlsplit(url)
    except ValueError as error:
        raise ProvisionError(f"invalid URL: {url}") from error
    scheme = parsed.scheme.lower()
    if (
        scheme != "http"
        or not parsed.hostname
        or parsed.username is not None
        or parsed.password is not None
    ):
        raise ProvisionError(f"unsupported or unsafe HTTP origin: {url}")
    try:
        port = parsed.port if parsed.port is not None else 80
    except ValueError as error:
        raise ProvisionError(f"invalid port in URL: {url}") from error
    if not 1 <= port <= 65535:
        raise ProvisionError(f"invalid port in URL: {url}")
    return scheme, parsed.hostname.lower(), port


class _SameOriginRedirectHandler(urllib.request.HTTPRedirectHandler):
    """Allow bounded same-origin GET redirects (setup portal /status -> /); refuse all others."""

    def __init__(self, expected_origin: tuple[str, str, int], *, allow_redirect: bool) -> None:
        super().__init__()
        self._expected_origin = expected_origin
        self._allow_redirect = allow_redirect
        self._redirects = 0

    @staticmethod
    def _refuse(fp, reason: str) -> None:
        if fp is not None:
            try:
                fp.close()
            except OSError:
                pass
        raise ProvisionError(reason)

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not self._allow_redirect:
            self._refuse(
                fp,
                f"refusing HTTP {code} redirect on {req.get_method()} request "
                "(will not forward provisioning data to another target)",
            )
        try:
            target_origin = url_origin(newurl)
        except ProvisionError as error:
            self._refuse(fp, str(error))
        if target_origin != self._expected_origin:
            self._refuse(
                fp,
                f"refusing cross-origin HTTP {code} redirect from {req.full_url} to {newurl} "
                "(pass the intended device origin directly with --url)",
            )
        new_req = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new_req is None:
            return None
        try:
            new_origin = url_origin(new_req.full_url)
        except ProvisionError as error:
            self._refuse(fp, str(error))
        if new_req.get_method() != "GET" or new_origin != self._expected_origin:
            self._refuse(
                fp,
                f"refusing unsafe HTTP {code} redirect from {req.full_url} to {new_req.full_url}",
            )
        return new_req

    def http_error_302(self, req, fp, code, msg, headers):
        if not self._allow_redirect:
            self._refuse(
                fp,
                f"refusing HTTP {code} redirect on {req.get_method()} request "
                "(will not forward provisioning data to another target)",
            )
        # Match stdlib HTTPRedirectHandler precedence ("location" before "uri").
        location = headers["location"] if "location" in headers else headers.get("uri")
        if not location or any(ord(ch) < 32 or ord(ch) == 127 for ch in location):
            self._refuse(fp, f"HTTP {code} redirect missing or invalid Location header")
        try:
            resolved = urllib.parse.urljoin(req.full_url, location)
            target_origin = url_origin(resolved)
        except (ProvisionError, ValueError) as error:
            self._refuse(fp, f"HTTP {code} redirect target is invalid: {error}")
        if target_origin != self._expected_origin:
            self._refuse(
                fp,
                f"refusing cross-origin HTTP {code} redirect from {req.full_url} to {resolved} "
                "(pass the intended device origin directly with --url)",
            )
        self._redirects += 1
        if self._redirects > MAX_REDIRECTS:
            self._refuse(fp, f"too many HTTP redirects (>{MAX_REDIRECTS}) while contacting {req.full_url}")
        return super().http_error_302(req, fp, code, msg, headers)

    http_error_301 = http_error_303 = http_error_307 = http_error_308 = http_error_302


def request(
    base_url: str,
    path: str,
    *,
    payload: dict[str, str] | None = None,
    form: bool = False,
    timeout: float = DEFAULT_TIMEOUT,
) -> tuple[str, str]:
    expected_origin = url_origin(base_url)
    data = None
    headers = {"Accept": "application/json, text/html;q=0.9"}
    method = "GET"
    if payload is not None:
        method = "POST"
        if form:
            data = urllib.parse.urlencode(payload).encode("utf-8")
            headers["Content-Type"] = "application/x-www-form-urlencoded"
        else:
            data = json.dumps(payload, separators=(",", ":")).encode("utf-8")
            headers["Content-Type"] = "application/json"
    req = urllib.request.Request(base_url + path, data=data, headers=headers, method=method)
    opener = urllib.request.build_opener(
        urllib.request.ProxyHandler({}),
        _SameOriginRedirectHandler(expected_origin, allow_redirect=(payload is None)),
    )
    try:
        with opener.open(req, timeout=timeout) as response:
            final_url = response.geturl() if hasattr(response, "geturl") else None
            if isinstance(final_url, str) and final_url and url_origin(final_url) != expected_origin:
                raise ProvisionError(
                    f"response origin {final_url} does not match requested origin {base_url}"
                )
            raw = response.read(MAX_RESPONSE_BYTES + 1)
            if len(raw) > MAX_RESPONSE_BYTES:
                raise ProvisionError(f"{path} response exceeds {MAX_RESPONSE_BYTES} bytes")
            encoding = response.headers.get("Content-Encoding", "")
            return decode_response_body(raw, encoding, path), response.headers.get_content_type()
    except urllib.error.HTTPError as error:
        # Error pages can echo submitted credentials. Never include them in diagnostics.
        error.close()
        raise ProvisionError(f"{path} returned HTTP {error.code}") from error
    except (urllib.error.URLError, http.client.HTTPException, TimeoutError, OSError) as error:
        raise ProvisionError(f"cannot reach {base_url}{path}: {error}") from error


def is_setup_portal_html(body: str) -> bool:
    return all(marker in body for marker in SETUP_PORTAL_MARKERS)


def is_lan_device_status(status_body: object) -> bool:
    return (
        isinstance(status_body, dict)
        and isinstance(status_body.get("version"), str)
        and bool(status_body["version"].strip())
        and isinstance(status_body.get("vin"), str)
        and isinstance(status_body.get("key_present"), bool)
        and isinstance(status_body.get("paired"), bool)
    )


def detect_mode(base_url: str, timeout: float) -> tuple[str, dict[str, object] | None]:
    """Return (``lan`` or ``setup``, parsed status when available)."""
    body, content_type = request(base_url, "/status", timeout=timeout)
    if content_type == "application/json":
        try:
            status_body = json.loads(body)
        except (ValueError, RecursionError) as error:
            raise ProvisionError(f"{base_url}/status returned malformed JSON") from error
        if is_lan_device_status(status_body):
            return "lan", status_body
        raise ProvisionError(
            f"{base_url}/status returned unexpected JSON (not a tesla-key-esp32 device or setup portal)"
        )
    # In setup mode the captive handler redirects /status to the setup HTML form.
    if content_type == "text/html" and is_setup_portal_html(body):
        return "setup", None
    raise ProvisionError(
        f"{base_url}/status did not identify a tesla-key-esp32 device or setup portal "
        "(refusing to send WiFi credentials to an unrecognized endpoint)"
    )


def provision_setup(base_url: str, ssid: str, password: str, vin: str, timeout: float) -> str:
    body, content_type = request(
        base_url,
        "/save",
        payload={"ssid": ssid, "pass": password, "vin": vin},
        form=True,
        timeout=timeout,
    )
    if content_type != "text/html" or not re.search(r"<h2>Saved(?: &#9989;)?</h2>", body):
        raise ProvisionError("setup portal did not confirm the save")
    warning = re.search(r"<p id=firmware-warning>([^<]*)</p>", body)
    if not warning:
        return ""
    if warning.group(1) in (
        "configuration saved for the next boot; firmware remains unconfirmed",
        "configuration saved for the next boot; firmware verification is uncertain",
    ):
        return warning.group(1)
    return "Firmware verification needs attention. Inspect device status before another attempt."


def check_management_reply(body: str, content_type: str, command: str, label: str) -> None:
    if content_type != "application/json":
        raise ProvisionError(f"/{command} did not return JSON")
    try:
        result = json.loads(body)
    except (ValueError, RecursionError) as error:
        raise ProvisionError(f"/{command} returned malformed JSON") from error
    response = result.get("response") if isinstance(result, dict) else None
    if not isinstance(response, dict):
        raise ProvisionError(f"/{command} returned an invalid response")
    # Allocation-free fallback replies omit the command and carry an explicit outcome.
    if response.get("reply_degraded") is True:
        outcome = response.get("outcome")
        if outcome != "succeeded" or response.get("result") is not True:
            reason = ("identity saved; recovery pending" if outcome == "applied_recovery_pending"
                      else "operation outcome unknown")
            raise ProvisionError(
                f"{label} update outcome not confirmed; inspect device status before another attempt: {reason}"
            )
    elif response.get("command") != command or response.get("result") is not True:
        raise ProvisionError(f"device did not confirm {label} update")


def provision_wifi(base_url: str, ssid: str, password: str, timeout: float) -> None:
    body, content_type = request(
        base_url, "/set_wifi", payload={"ssid": ssid, "pass": password}, timeout=timeout,
    )
    check_management_reply(body, content_type, "set_wifi", "WiFi")


def provision_vin(base_url: str, vin: str, timeout: float) -> None:
    body, content_type = request(base_url, "/set_vin", payload={"vin": vin}, timeout=timeout)
    check_management_reply(body, content_type, "set_vin", "VIN")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Safely provision tesla-key-esp32 through its transactional HTTP API",
        epilog=(
            "Raw serial NVS writes are intentionally unsupported: they replace the complete NVS "
            "partition and destroy the vehicle key/pairing. Use the nvs-backup workflow before "
            "any separate low-level recovery operation."
        ),
    )
    parser.add_argument("--url", help="device/setup origin, e.g. http://192.168.4.1")
    parser.add_argument("--mode", choices=("auto", "setup", "lan"), default="auto")
    parser.add_argument("--ssid", help="WiFi SSID (not needed with --vin-only)")
    password_sources = parser.add_mutually_exclusive_group()
    password_sources.add_argument("--password-file", help="read password from a mode-0600 file")
    password_sources.add_argument("--password-stdin", action="store_true", help="read one line from stdin")
    password_sources.add_argument("--open-network", action="store_true", help="explicitly configure no password")
    # Accept only to produce a specific safe migration error instead of argparse's generic one.
    parser.add_argument("--password", help=argparse.SUPPRESS)
    parser.add_argument("--vin", default="", help="optional vehicle VIN during first-time setup")
    parser.add_argument(
        "--vin-only",
        action="store_true",
        help="change only the VIN on a reachable device; requires --confirm-vin-change",
    )
    parser.add_argument(
        "--confirm-vin-change",
        action="store_true",
        help="acknowledge that a changed VIN intentionally clears the old pairing",
    )
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT)
    # Legacy option retained solely so old invocations fail with the data-loss explanation.
    parser.add_argument("--port", "-p", help=argparse.SUPPRESS)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        if args.port:
            raise ProvisionError(
                "serial NVS provisioning has been retired: it overwrote the complete 0x6000-byte "
                "partition and erased the vehicle private key and sessions. Join the setup AP and "
                "use --url http://192.168.4.1, or use the nvs-backup workflow before low-level recovery"
            )
        if not args.url:
            raise ProvisionError("--url is required")
        if not math.isfinite(args.timeout) or args.timeout <= 0:
            raise ProvisionError("--timeout must be a finite positive number")
        base_url = normalize_base_url(args.url)
        vin = validate_vin(args.vin)

        mode = args.mode
        status_body: dict[str, object] | None = None
        if mode == "auto":
            mode, status_body = detect_mode(base_url, args.timeout)

        if args.vin_only:
            if mode != "lan":
                raise ProvisionError("--vin-only requires --mode lan or an auto-detected reachable device")
            if not vin:
                raise ProvisionError("--vin-only requires --vin")
            if not args.confirm_vin_change:
                raise ProvisionError(
                    "a changed VIN clears pairing with the old vehicle; repeat with --confirm-vin-change"
                )
            provision_vin(base_url, vin, args.timeout)
            print("VIN configuration accepted; a changed VIN clears pairing and reboots.")
            return 0

        if not args.ssid:
            raise ProvisionError("--ssid is required unless --vin-only is used")
        password = read_password(args)
        validate_wifi(args.ssid, password, allow_open=args.open_network)

        if mode == "setup":
            warning = provision_setup(base_url, args.ssid, password, vin, args.timeout)
            print("Setup transaction accepted; the device is rebooting. Existing key/session NVS was preserved.")
            if warning:
                print(warning)
            return 0

        if vin:
            if status_body is None:
                detected_mode, status_body = detect_mode(base_url, args.timeout)
                if detected_mode != "lan":
                    raise ProvisionError(
                        "--mode lan was requested with --vin, but the device responded as a setup portal; "
                        "use --mode setup or --mode auto"
                    )
            current_vin = str((status_body or {}).get("vin", ""))
            if current_vin not in (vin, ""):
                raise ProvisionError(
                    "--vin differs from the reachable device. Refusing to combine a vehicle identity "
                    "change with WiFi: use --vin-only --confirm-vin-change, wait for reboot, then update WiFi"
                )
            if current_vin == "":
                raise ProvisionError(
                    "the reachable device has no VIN. Set it separately with --vin-only "
                    "--confirm-vin-change, wait for reboot, then update WiFi"
                )
        provision_wifi(base_url, args.ssid, password, args.timeout)
        print("WiFi configuration accepted; changed credentials take effect after restart.")
        return 0
    except ProvisionError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
