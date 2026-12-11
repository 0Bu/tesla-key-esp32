#!/usr/bin/env python3
import io
import json
import os
import pathlib
import re
import stat
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
import provision  # noqa: E402


def firmware_management_reply(ok, command, vin="", reason="test reply"):
    """Derive management keys from the actual producer, with no command-only no-op argument."""
    root = pathlib.Path(__file__).resolve().parents[1]
    source = (root / "main/http_common.cpp").read_text(encoding="utf-8")
    match = re.search(r"cJSON\* make_response\([^{}]+\)\s*\{(.*?)^}", source, re.S | re.M)
    if not match:
        raise AssertionError("cannot locate production management reply producer")
    body = match.group(1)
    wrappers = re.findall(r'cJSON\* response = json\.object\(json\.root\(\), "([^"\n]+)"\);', body)
    flags = re.findall(r'json\.boolean\(response, "([^"\n]+)", result\);', body)
    strings = re.findall(r'json\.string\(response, "([^"\n]+)", (command|vin|reason)\);', body)
    if len(wrappers) != 1 or len(flags) != 1 or len(strings) != 3:
        raise AssertionError("management reply producer changed; review the fixture contract")
    expected = (f' tk::JsonBuilder json; cJSON* response = json.object(json.root(), "{wrappers[0]}"); '
                f'json.boolean(response, "{flags[0]}", result); ' +
                ' '.join(f'json.string(response, "{key}", {value});' for key, value in strings) +
                ' if (result && no_op) json.string(response, "noop", no_op); return json.release(); ')
    if re.sub(r"\s+", "", expected) != re.sub(r"\s+", "", body):
        raise AssertionError("management reply producer is no longer the reviewed straight-line shape")
    values = {"command": command, "vin": vin, "reason": reason}
    payload = {flags[0]: ok, **{key: values[value] for key, value in strings}}
    return {wrappers[0]: payload}


class ProvisionTests(unittest.TestCase):
    def test_wifi_password_contract_and_utf8_byte_boundaries(self):
        with self.assertRaises(provision.ProvisionError):
            provision.validate_wifi("wifi", "x" * 7)
        provision.validate_wifi("wifi", "x" * 8)
        provision.validate_wifi("wifi", "x" * 63)
        provision.validate_wifi("wifi", "a1" * 32)  # exactly 64 ASCII hex = raw PSK
        with self.assertRaises(provision.ProvisionError):
            provision.validate_wifi("wifi", "g" * 64)

        provision.validate_wifi("wifi", "é" * 31 + "a")  # 63 UTF-8 bytes
        with self.assertRaises(provision.ProvisionError):
            provision.validate_wifi("wifi", "é" * 32)  # 64 bytes, but not an ASCII raw PSK
        provision.validate_wifi("é" * 16, "password")  # 32-byte SSID
        with self.assertRaises(provision.ProvisionError):
            provision.validate_wifi("é" * 16 + "a", "password")

    def test_invalid_credentials_never_reach_the_device(self):
        for mode in ("lan", "setup"):
            with mock.patch.object(provision, "request") as request, \
                    mock.patch("sys.stdin", io.StringIO("example\0pass\n")), \
                    mock.patch("sys.stderr", io.StringIO()) as errors:
                self.assertEqual(provision.main(["--url", "http://device.invalid", "--mode", mode,
                                                 "--ssid", "wifi", "--password-stdin"]), 2)
                request.assert_not_called()
                self.assertNotIn("example", errors.getvalue())
        with self.assertRaises(provision.ProvisionError):
            provision.validate_wifi("bad\0ssid", "", allow_open=True)
        with self.assertRaises(provision.ProvisionError):
            provision.validate_wifi("wifi", "invalid\udcff")
        with self.assertRaises(provision.ProvisionError):
            provision.validate_vin("ß" + "1" * 15)

    def test_rejected_replies_do_not_echo_submitted_data(self):
        for reply in [("Not Saved examplepass", "text/html"), ("<h2>Saved</h2>", "text/plain")]:
            with mock.patch.object(provision, "request", return_value=reply), \
                    self.assertRaises(provision.ProvisionError) as error:
                provision.provision_setup("http://device.invalid", "wifi", "examplepass", "", 15)
            self.assertNotIn("examplepass", str(error.exception))
        with mock.patch.object(provision.urllib.request, "build_opener") as opener:
            opener.return_value.open.side_effect = provision.urllib.error.HTTPError(
                "http://device.invalid/set_wifi", 400, "bad request", {}, io.BytesIO(b"examplepass"))
            with self.assertRaisesRegex(provision.ProvisionError, "HTTP 400") as error:
                provision.provision_wifi("http://device.invalid", "wifi", "examplepass", 15)
            self.assertNotIn("examplepass", str(error.exception))

    def test_legacy_serial_path_fails_before_any_write(self):
        with mock.patch.object(provision, "request") as request:
            self.assertEqual(provision.main(["--port", "/dev/ttyUSB0"]), 2)
            request.assert_not_called()

    def test_password_on_argv_is_refused(self):
        with mock.patch.object(provision, "request") as request:
            rc = provision.main(
                ["--url", "http://device", "--mode", "lan", "--ssid", "wifi", "--password", "secret123"]
            )
            self.assertEqual(rc, 2)
            request.assert_not_called()

    def test_password_file_must_be_private(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            path = pathlib.Path(temp_dir, "pass")
            path.write_text("secret123\n", encoding="utf-8")
            path.chmod(0o644)
            args = provision.build_parser().parse_args(
                ["--url", "http://device", "--ssid", "wifi", "--password-file", str(path)]
            )
            with self.assertRaises(provision.ProvisionError):
                provision.read_password(args)
            path.chmod(0o600)
            self.assertEqual(provision.read_password(args), "secret123")

    def test_setup_uses_atomic_form_api_and_never_logs_password(self):
        calls = []

        def fake_request(base, path, **kwargs):
            calls.append((base, path, kwargs))
            return "<h2>Saved &#9989;</h2>", "text/html"

        stdout = io.StringIO()
        with mock.patch.object(provision, "request", side_effect=fake_request), mock.patch(
            "sys.stdin", io.StringIO("secret123\n")
        ), mock.patch("sys.stdout", stdout):
            rc = provision.main(
                [
                    "--url",
                    "http://192.168.4.1",
                    "--mode",
                    "setup",
                    "--ssid",
                    "wifi",
                    "--password-stdin",
                    "--vin",
                    "5YJ3E1EA1JF000001",
                ]
            )
        self.assertEqual(rc, 0)
        self.assertEqual(calls[0][1], "/save")
        self.assertTrue(calls[0][2]["form"])
        self.assertEqual(calls[0][2]["payload"]["pass"], "secret123")
        self.assertNotIn("secret123", stdout.getvalue())

    def test_setup_preserves_firmware_warning_without_retry(self):
        for warning in ("configuration saved for the next boot; firmware remains unconfirmed",
                        "configuration saved for the next boot; firmware verification is uncertain"):
            body = "<h2>Saved</h2><p id=firmware-warning>" + warning + "</p>"
            stdout = io.StringIO()
            with mock.patch.object(provision, "request", return_value=(body, "text/html")) as request, \
                    mock.patch("sys.stdout", stdout):
                result = provision.main(["--url", "http://device.invalid", "--mode", "setup",
                                         "--ssid", "offline", "--open-network"])
            self.assertEqual(result, 0)
            self.assertEqual(request.call_count, 1)
            self.assertEqual(request.call_args.args[1], "/save")
            self.assertIn(warning, stdout.getvalue())

    def test_lan_wifi_uses_rollback_endpoint(self):
        calls = []

        def fake_request(base, path, **kwargs):
            calls.append((path, kwargs))
            return json.dumps(firmware_management_reply(True, "set_wifi")), "application/json"

        stdout = io.StringIO()
        with mock.patch.object(provision, "request", side_effect=fake_request), mock.patch("sys.stdout", stdout):
            rc = provision.main(
                ["--url", "http://device", "--mode", "lan", "--ssid", "wifi", "--open-network"]
            )
        self.assertEqual(rc, 0)
        self.assertIn("after restart", stdout.getvalue())
        self.assertNotIn("is rebooting", stdout.getvalue())
        self.assertEqual(calls, [("/set_wifi", {"payload": {"ssid": "wifi", "pass": ""}, "timeout": 15.0})])

    def test_lan_management_refusals_never_retry(self):
        for endpoint in ("set_wifi", "set_vin"):
            rejected = [
                firmware_management_reply(False, endpoint),
                {"result": True},
                {"response": {"result": True}},
                firmware_management_reply(True, "different_command"),
                {"result": True, "response": {"result": False}},
                {"response": {"result": 1}},
                {"response": {"result": "true"}},
                {"response": None},
                {"response": []},
                [],
            ]
            for body in rejected:
                with self.subTest(endpoint=endpoint, body=body), mock.patch.object(
                    provision, "request", return_value=(json.dumps(body), "application/json")
                ) as request:
                    with self.assertRaises(provision.ProvisionError):
                        if endpoint == "set_wifi":
                            provision.provision_wifi("http://device", "wifi", "", 15.0)
                        else:
                            provision.provision_vin("http://device", "TESTVIN0000000001", 15.0)
                    self.assertEqual(request.call_count, 1)

    def test_degraded_management_outcomes_preserve_uncertainty_without_retry(self):
        for endpoint in ("set_wifi", "set_vin"):
            for outcome in ("unknown", "applied_recovery_pending"):
                body = {"response": {"result": False, "outcome": outcome,
                                     "reply_degraded": True, "reason": "examplepass"}}
                with self.subTest(endpoint=endpoint, outcome=outcome), mock.patch.object(
                    provision, "request", return_value=(json.dumps(body), "application/json")
                ) as request:
                    with self.assertRaisesRegex(provision.ProvisionError, "outcome not confirmed.*inspect device status") as error:
                        if endpoint == "set_wifi":
                            provision.provision_wifi("http://device", "wifi", "", 15.0)
                        else:
                            provision.provision_vin("http://device", "TESTVIN0000000001", 15.0)
                    self.assertNotIn("refused", str(error.exception))
                    self.assertNotIn("examplepass", str(error.exception))
                    self.assertIn("recovery pending" if outcome == "applied_recovery_pending"
                                  else "operation outcome unknown", str(error.exception))
                    self.assertEqual(request.call_count, 1)

    def test_degraded_success_requires_explicit_outcome(self):
        reply = {"response": {"result": True, "reply_degraded": True, "outcome": "succeeded"}}
        provision.check_management_reply(json.dumps(reply), "application/json", "set_wifi", "WiFi")
        del reply["response"]["outcome"]
        with self.assertRaises(provision.ProvisionError):
            provision.check_management_reply(json.dumps(reply), "application/json", "set_wifi", "WiFi")

    def test_vin_change_needs_explicit_confirmation(self):
        with mock.patch.object(provision, "request") as request:
            rc = provision.main(
                ["--url", "http://device", "--mode", "lan", "--vin-only", "--vin", "5YJ3E1EA1JF000001"]
            )
            self.assertEqual(rc, 2)
            request.assert_not_called()

    def test_confirmed_vin_change_uses_only_set_vin(self):
        stdout = io.StringIO()
        with mock.patch.object(
            provision, "request", return_value=(json.dumps(firmware_management_reply(True, "set_vin")), "application/json")
        ) as request, mock.patch("sys.stdout", stdout):
            rc = provision.main(
                [
                    "--url",
                    "http://device",
                    "--mode",
                    "lan",
                    "--vin-only",
                    "--confirm-vin-change",
                    "--vin",
                    "5YJ3E1EA1JF000001",
                ]
            )
        self.assertEqual(rc, 0)
        self.assertEqual(request.call_args.args[1], "/set_vin")
        self.assertIn("a changed VIN clears pairing", stdout.getvalue())
        self.assertNotIn("NVS was not overwritten", stdout.getvalue())
        self.assertNotIn("is rebooting", stdout.getvalue())

    def test_http_exception_timeout_validation_symlink_and_setup_mode_guard(self):
        import http.client

        with mock.patch("urllib.request.OpenerDirector.open", side_effect=http.client.RemoteDisconnected("closed")):
            with self.assertRaises(provision.ProvisionError):
                provision.request("http://device", "/status")

        for bad_timeout in ("nan", "inf", "-inf", "0"):
            with self.subTest(timeout=bad_timeout), mock.patch.object(provision, "request") as request:
                rc = provision.main(
                    ["--url", "http://device", "--mode", "lan", "--ssid", "wifi", "--open-network",
                     f"--timeout={bad_timeout}"]
                )
                self.assertEqual(rc, 2)
                request.assert_not_called()

        with tempfile.TemporaryDirectory() as temp_dir:
            secret = pathlib.Path(temp_dir, "pass")
            secret.write_text("secret123\n", encoding="utf-8")
            secret.chmod(0o600)
            link = pathlib.Path(temp_dir, "link")
            link.symlink_to(secret)
            args = provision.build_parser().parse_args(
                ["--url", "http://device", "--ssid", "wifi", "--password-file", str(link)]
            )
            with self.assertRaises(provision.ProvisionError):
                provision.read_password(args)

        stderr = io.StringIO()
        with mock.patch.object(provision, "request", return_value=("<html>Setup</html>", "text/html")) as req, \
                mock.patch("sys.stderr", stderr):
            rc = provision.main(
                ["--url", "http://device", "--mode", "lan", "--ssid", "wifi", "--open-network",
                 "--vin", "5YJ3E1EA1JF000001"]
            )
        self.assertEqual(rc, 2)
        self.assertEqual(req.call_count, 1)
        self.assertIn("setup portal", stderr.getvalue())

    def test_empty_password_requires_explicit_open_network_flag(self):
        with self.assertRaises(provision.ProvisionError):
            provision.validate_wifi("wifi", "")
        provision.validate_wifi("wifi", "", allow_open=True)

        for mode in ("setup", "lan"):
            for blank in ("\n", "\r\n"):
                stderr = io.StringIO()
                with self.subTest(source="stdin", mode=mode, blank=blank), \
                        mock.patch.object(provision, "request") as req, \
                        mock.patch("sys.stdin", io.StringIO(blank)), \
                        mock.patch("sys.stderr", stderr):
                    rc = provision.main([
                        "--url", "http://192.168.4.1", "--mode", mode,
                        "--ssid", "wifi", "--password-stdin",
                    ])
                self.assertEqual(rc, 2)
                self.assertIn("--open-network", stderr.getvalue())
                req.assert_not_called()

        with tempfile.TemporaryDirectory() as temp_dir:
            for content in ("", "\n", "\r\n"):
                path = pathlib.Path(temp_dir, "empty-pass")
                path.write_text(content, encoding="utf-8")
                path.chmod(0o600)
                stderr = io.StringIO()
                with self.subTest(source="file", content=repr(content)), \
                        mock.patch.object(provision, "request") as req, \
                        mock.patch("sys.stderr", stderr):
                    rc = provision.main([
                        "--url", "http://192.168.4.1", "--mode", "setup",
                        "--ssid", "wifi", "--password-file", str(path),
                    ])
                self.assertEqual(rc, 2)
                self.assertIn("--open-network", stderr.getvalue())
                req.assert_not_called()

        class FakeTty(io.StringIO):
            def isatty(self) -> bool:
                return True

        stderr = io.StringIO()
        with mock.patch.object(provision, "request") as req, \
                mock.patch("sys.stdin", FakeTty()), \
                mock.patch("getpass.getpass", return_value=""), \
                mock.patch("sys.stderr", stderr):
            rc = provision.main([
                "--url", "http://192.168.4.1", "--mode", "setup", "--ssid", "wifi",
            ])
        self.assertEqual(rc, 2)
        self.assertIn("--open-network", stderr.getvalue())
        req.assert_not_called()

    def test_auto_mode_identifies_actual_setup_portal_and_refuses_foreign_endpoints(self):
        import gzip

        setup_html = (pathlib.Path(__file__).resolve().parents[1] / "main/www/setup.html").read_text(encoding="utf-8")

        class FakeHeaders:
            def __init__(self, content_type, encoding=""):
                self._ct = content_type
                self._enc = encoding

            def get_content_type(self):
                return self._ct

            def get(self, key, default=""):
                if key.lower() == "content-encoding":
                    return self._enc
                return default

        class FakeResponse:
            def __init__(self, payload, content_type, encoding=""):
                self._stream = io.BytesIO(payload)
                self.headers = FakeHeaders(content_type, encoding)

            def read(self, n=-1):
                return self._stream.read(n)

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

        # Actual gzip-encoded setup.html (exact firmware Content-Encoding) is recognized as setup mode.
        gz_setup = gzip.compress(setup_html.encode("utf-8"))
        with mock.patch("urllib.request.OpenerDirector.open", return_value=FakeResponse(gz_setup, "text/html", "gzip")):
            mode, status = provision.detect_mode("http://192.168.4.1", 15.0)
        self.assertEqual((mode, status), ("setup", None))

        # Plain setup.html is also accepted, and --mode lan --vin refuses it as a setup portal.
        stderr = io.StringIO()
        with mock.patch.object(provision, "request", return_value=(setup_html, "text/html")) as req, \
                mock.patch("sys.stderr", stderr):
            rc = provision.main(
                ["--url", "http://192.168.4.1", "--mode", "lan", "--ssid", "wifi", "--open-network",
                 "--vin", "5YJ3E1EA1JF000001"]
            )
        self.assertEqual(rc, 2)
        self.assertEqual(req.call_count, 1)
        self.assertIn("responded as a setup portal", stderr.getvalue())

        # Foreign LAN JSON containing only "version" (not a tesla-key-esp32 /status) must also be refused.
        foreign = [
            ("<html><body><h1>Maintenance</h1></body></html>", "text/html"),
            ("<html>Setup</html>", "text/html"),
            ("{}", "application/json"),
            ('{"status":"ok"}', "application/json"),
            ('{"version":"2.3.1"}', "application/json"),
            ('{"version":"1.6.15","vin":"5YJ3E1EA1JF000001"}', "application/json"),
            ('{"version":123}', "application/json"),
            ('{"version":""}', "application/json"),
            ("[]", "application/json"),
            ("OK", "text/plain"),
            (setup_html, "text/plain"),
        ]
        # Valid tesla-key-esp32 LAN /status JSON is recognized as lan mode.
        lan_status = json.dumps({
            "version": "1.6.15",
            "vin": "5YJ3E1EA1JF000001",
            "key_present": True,
            "paired": True,
        })
        with mock.patch.object(provision, "request", return_value=(lan_status, "application/json")):
            mode, status = provision.detect_mode("http://192.0.2.10", 15.0)
        self.assertEqual(mode, "lan")
        self.assertEqual(status["version"], "1.6.15")
        for body, content_type in foreign:
            calls = []

            def fake_request(base, path, **kwargs):
                calls.append((path, kwargs))
                return body, content_type

            stderr = io.StringIO()
            with self.subTest(content_type=content_type, body=body[:40]), \
                    mock.patch.object(provision, "request", side_effect=fake_request), \
                    mock.patch("sys.stdin", io.StringIO("supersecret123\n")), \
                    mock.patch("sys.stderr", stderr):
                rc = provision.main(
                    ["--url", "http://192.0.2.10", "--mode", "auto", "--ssid", "HomeNet", "--password-stdin"]
                )
            self.assertEqual(rc, 2)
            self.assertEqual([path for path, _ in calls], ["/status"])
            self.assertNotIn("supersecret123", stderr.getvalue())

        # Corrupted or oversized gzip responses fail closed.
        with mock.patch("urllib.request.OpenerDirector.open", return_value=FakeResponse(b"not-gzip", "text/html", "gzip")):
            with self.assertRaises(provision.ProvisionError):
                provision.detect_mode("http://192.168.4.1", 15.0)
        bomb = gzip.compress(b"A" * (provision.MAX_RESPONSE_BYTES + 1024))
        with mock.patch("urllib.request.OpenerDirector.open", return_value=FakeResponse(bomb, "text/html", "gzip")):
            with self.assertRaises(provision.ProvisionError):
                provision.detect_mode("http://192.168.4.1", 15.0)

    def test_redirect_origin_and_post_redirect_guards(self):
        import email.message
        import gzip
        import urllib.request
        import urllib.response

        setup_html = (pathlib.Path(__file__).resolve().parents[1] / "main/www/setup.html").read_text(encoding="utf-8")
        gz_setup = gzip.compress(setup_html.encode("utf-8"))
        lan_status = json.dumps({
            "version": "1.6.15",
            "vin": "5YJ3E1EA1JF000001",
            "key_present": True,
            "paired": True,
        }).encode("utf-8")

        def make_headers(items):
            msg = email.message.Message()
            for key, value in items.items():
                msg[key] = value
            return msg

        requests_seen = []
        responder = {"fn": None}

        def fake_http_open(handler_self, req):
            requests_seen.append((req.get_method(), req.full_url, req.data))
            code, hdrs, body = responder["fn"](req)
            headers = make_headers(hdrs)
            fp = io.BytesIO(body)
            resp = urllib.response.addinfourl(fp, headers, req.full_url, code)
            resp.msg = "OK" if code == 200 else "Redirect"
            if code != 200:
                return handler_self.parent.error("http", req, resp, code, resp.msg, headers)
            return resp

        with mock.patch.object(urllib.request.HTTPHandler, "http_open", fake_http_open):
            # 1. Legitimate same-origin setup portal redirect (/status -> /) succeeds and posts /save to same origin.
            def same_origin_setup(req):
                if req.get_method() == "GET" and req.full_url == "http://192.168.4.1/status":
                    return 302, {"Location": "http://192.168.4.1/"}, b""
                if req.get_method() == "GET" and req.full_url == "http://192.168.4.1/":
                    return 200, {"Content-Type": "text/html", "Content-Encoding": "gzip"}, gz_setup
                if req.get_method() == "POST" and req.full_url == "http://192.168.4.1/save":
                    return 200, {"Content-Type": "text/html"}, b"<h2>Saved &#9989;</h2>"
                raise AssertionError(f"unexpected request {req.get_method()} {req.full_url}")

            requests_seen.clear()
            responder["fn"] = same_origin_setup
            stdout = io.StringIO()
            with mock.patch("sys.stdin", io.StringIO("sameoriginpass\n")), mock.patch("sys.stdout", stdout):
                rc = provision.main([
                    "--url", "http://192.168.4.1",
                    "--mode", "auto", "--ssid", "HomeNet", "--password-stdin",
                ])
            self.assertEqual(rc, 0)
            self.assertEqual(
                [(m, u) for m, u, _ in requests_seen],
                [
                    ("GET", "http://192.168.4.1/status"),
                    ("GET", "http://192.168.4.1/"),
                    ("POST", "http://192.168.4.1/save"),
                ],
            )

            # 2. Cross-origin redirects (host, port, scheme, userinfo) across 301/302/303/307/308
            # must be refused before following or sending credentials.
            for code in (301, 302, 303, 307, 308):
                for target_url in (
                    "http://192.0.2.20/status",
                    "http://192.0.2.10:8080/status",
                    "https://192.0.2.10/status",
                    "http://user@192.0.2.10/",
                    "http://@192.0.2.10/",
                    "http://:@192.0.2.10/",
                    "//192.0.2.20/status",
                    "http://192.0.2.10:0/",
                    "http://192.0.2.10/\r\nX-Test: 1",
                    "http://[::1/",
                    "http://]invalid/",
                ):
                    def cross_origin(req, c=code, loc=target_url):
                        if req.full_url == "http://192.0.2.10/status":
                            return c, {"Location": loc}, b""
                        raise AssertionError(f"must never follow cross-origin redirect to {req.full_url}")

                    requests_seen.clear()
                    responder["fn"] = cross_origin
                    stderr = io.StringIO()
                    with self.subTest(code=code, target=target_url), \
                            mock.patch("sys.stdin", io.StringIO("topsecretwifi\n")), \
                            mock.patch("sys.stderr", stderr):
                        rc = provision.main([
                            "--url", "http://192.0.2.10",
                            "--mode", "auto", "--ssid", "HomeNet", "--password-stdin",
                        ])
                    self.assertEqual(rc, 2)
                    self.assertNotIn("topsecretwifi", stderr.getvalue())
                    self.assertEqual([(m, u) for m, u, _ in requests_seen], [("GET", "http://192.0.2.10/status")])

            # 3. Redirect loop on same-origin GET /status fails closed after MAX_REDIRECTS.
            def redirect_loop(req):
                return 302, {"Location": "/status"}, b""

            requests_seen.clear()
            responder["fn"] = redirect_loop
            with self.assertRaisesRegex(provision.ProvisionError, "too many HTTP redirects"):
                provision.detect_mode("http://192.168.4.1", 5.0)
            self.assertEqual(len(requests_seen), provision.MAX_REDIRECTS + 1)

            # 4. POST redirect (even same-origin) on /set_wifi and /save is refused.
            for code in (302, 307, 308):
                def post_redirect_lan(req, c=code):
                    if req.get_method() == "GET" and req.full_url == "http://192.0.2.10/status":
                        return 200, {"Content-Type": "application/json"}, lan_status
                    if req.get_method() == "POST" and req.full_url == "http://192.0.2.10/set_wifi":
                        return c, {"Location": "http://192.0.2.10/other"}, b""
                    raise AssertionError(f"must never follow POST redirect to {req.full_url}")

                requests_seen.clear()
                responder["fn"] = post_redirect_lan
                stderr = io.StringIO()
                with self.subTest(post_code=code), \
                        mock.patch("sys.stdin", io.StringIO("topsecretwifi\n")), \
                        mock.patch("sys.stderr", stderr):
                    rc = provision.main([
                        "--url", "http://192.0.2.10",
                        "--mode", "auto", "--ssid", "HomeNet", "--password-stdin",
                    ])
                self.assertEqual(rc, 2)
                self.assertIn(f"refusing HTTP {code} redirect on POST", stderr.getvalue())
                self.assertEqual(
                    [(m, u) for m, u, _ in requests_seen],
                    [("GET", "http://192.0.2.10/status"), ("POST", "http://192.0.2.10/set_wifi")],
                )

        # Reject empty userinfo, missing host, invalid port, and malformed IPv6 URLs.
        for bad_url in (
            "http://@192.168.4.1",
            "http://:@192.168.4.1",
            "http://:80",
            "http://192.168.4.1:0",
            "http://192.168.4.1:99999",
            "http://[::1",
            "http://]invalid",
        ):
            with self.subTest(bad_url=bad_url):
                with self.assertRaises(provision.ProvisionError):
                    provision.normalize_base_url(bad_url)
                with self.assertRaises(provision.ProvisionError):
                    provision.url_origin(bad_url)

        # CLI main() must turn malformed IPv6 --url into a clean exit 2 without an uncaught ValueError.
        stderr = io.StringIO()
        with mock.patch("sys.stderr", stderr):
            rc = provision.main(["--url", "http://[::1", "--ssid", "HomeNet", "--open-network"])
        self.assertEqual(rc, 2)
        self.assertIn("ERROR:", stderr.getvalue())

        # Empty Location header alongside URI must fail closed instead of disagreeing with stdlib.
        with mock.patch.object(urllib.request.HTTPHandler, "http_open", fake_http_open):
            def empty_loc_with_uri(req):
                return 302, {"Location": "", "URI": "http://192.0.2.10/"}, b""

            requests_seen.clear()
            responder["fn"] = empty_loc_with_uri
            with self.assertRaisesRegex(provision.ProvisionError, "missing or invalid Location"):
                provision.detect_mode("http://192.0.2.10", 5.0)
            self.assertEqual(len(requests_seen), 1)

        # Defense in depth: an opener returning a response whose final geturl() changed origin is also refused.
        class CrossOriginResponse:
            def __init__(self):
                self.headers = mock.Mock()
                self.headers.get = lambda k, d="": ""
                self.headers.get_content_type = lambda: "application/json"

            def geturl(self):
                return "http://192.0.2.99/status"

            def read(self, n=-1):
                return lan_status

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

        with mock.patch("urllib.request.OpenerDirector.open", return_value=CrossOriginResponse()):
            with self.assertRaisesRegex(provision.ProvisionError, "does not match requested origin"):
                provision.detect_mode("http://192.0.2.10", 5.0)


if __name__ == "__main__":
    unittest.main()
