#!/usr/bin/env bash
#
# e2e_evcc.sh — End-to-end test of the evcc → tesla-key-esp32 → vehicle path.
#
# Runs the *exact* HTTP calls evcc's `tesla-ble` template makes, from INSIDE the
# evcc pod, so it exercises the real network path (pod → k3s node → LAN → ESP32 →
# BLE → car). Check for timeouts and distinguish a successful sample from a
# documented evcc error while the cache is being filled.
#
# Usage (each line also needs ESP32_URL=http://<board-ip>, see Required below):
#   scripts/e2e_evcc.sh                 # read-only: status, /api/proxy/1/version, vehicle_data
#                                       #   (charge_state burst, climate_state + drive_state
#                                       #   cache-only), body_controller (safe)
#   RUN_COMMANDS=1 scripts/e2e_evcc.sh  # + wake_up, set_charging_amps, set_charge_limit (save/restore),
#                                       #   door_lock/door_unlock (negative role test — requires an
#                                       #   explicit refusal; ambiguous authentication failures fail)
#   ALLOW_CHARGE_TOGGLE=1 RUN_COMMANDS=1 scripts/e2e_evcc.sh   # + charge_start/charge_stop (physical!)
#   RUN_ALL_COMMANDS=1 RUN_COMMANDS=1 scripts/e2e_evcc.sh      # + every remaining firmware command
#                                       #   (charge_port, flash_lights, honk_horn, climate, sentry,
#                                       #   scheduled_charging) — PHYSICALLY actuates the car, NOT part
#                                       #   of the evcc path; for a full post-flash command smoke test.
#
# Required (every mode, env var):
#   ESP32_URL=http://<board-ip>      (the approved board. Every board requests the same mDNS name,
#                                     so tesla-key-esp32.local can reach another board)
#
# Overrides (env vars; fall back to the built-in defaults shown below if unset):
#   VIN=<auto>                       (unset → discovered from GET $ESP32_URL/status .vin, so the
#                                     real vehicle identifier never has to live in this repo)
#   EVCC_NS=default                  ITER=15  (vehicle_data burst size)
#   TIMEOUT=15                       (per-request seconds; evcc itself uses a short client timeout)
#
set -uo pipefail

EVCC_NS="${EVCC_NS:-default}"
ITER="${ITER:-15}"
TIMEOUT="${TIMEOUT:-15}"
ESP32_URL="${ESP32_URL:-}"
VIN="${VIN:-}"   # empty → auto-discovered from the device's own /status below
RUN_COMMANDS="${RUN_COMMANDS:-0}"
ALLOW_CHARGE_TOGGLE="${ALLOW_CHARGE_TOGGLE:-0}"
RUN_ALL_COMMANDS="${RUN_ALL_COMMANDS:-0}"

pass=0; fail=0
ok()   { echo "  PASS  $*"; pass=$((pass+1)); }
bad()  { echo "  FAIL  $*"; fail=$((fail+1)); }
hdr()  { echo; echo "── $* ──────────────────────────────────────────────" | cut -c1-78; }

# kex CMD [ARG...] — stubbed or pod-executed shell snippet
kex() {
  local script="$1"
  shift
  kubectl exec -n "$EVCC_NS" "$POD" -- sh -c "$script" _ "$@"
}

# This function is also used inside the pod's POSIX shell (Alpine/BusyBox ash, dash, bash).
# BusyBox date without CONFIG_FEATURE_DATE_NANO drops %3N and emits 10-digit epoch seconds,
# while BSD date emits literal "3N". Probe sub-second date formats first, then Linux's
# monotonic /proc/uptime (10 ms resolution, zero forks), and finally scale epoch seconds to ms.
pod_now_ms() {
  _nm_t=$(date +%s%3N 2>/dev/null || true)
  case "$_nm_t" in
    ''|0*|*[!0-9]*) ;;
    *)
      if [ "${#_nm_t}" -ge 12 ]; then
        printf '%s\n' "$_nm_t"
        return 0
      fi
      ;;
  esac
  _nm_t=$(date +%s%N 2>/dev/null || true)
  case "$_nm_t" in
    ''|0*|*[!0-9]*) ;;
    *)
      if [ "${#_nm_t}" -ge 18 ]; then
        printf '%s\n' "${_nm_t%??????}"
        return 0
      fi
      ;;
  esac
  _nm_u=${E2E_PROC_UPTIME:-/proc/uptime}
  if [ -r "$_nm_u" ] && read -r _nm_t _ < "$_nm_u"; then
    case "$_nm_t" in
      *.*) _nm_s=${_nm_t%%.*}; _nm_f=${_nm_t#*.} ;;
      *)   _nm_s=$_nm_t; _nm_f=0 ;;
    esac
    case "$_nm_s" in
      ''|*[!0-9]*) ;;
      *)
        case "$_nm_f" in
          ''|*[!0-9]*) ;;
          *)
            _nm_f="${_nm_f}000"
            _nm_f=${_nm_f%"${_nm_f#???}"}
            _nm_ms="${_nm_s}${_nm_f}"
            while [ "${#_nm_ms}" -gt 1 ] && [ "${_nm_ms#0}" != "$_nm_ms" ]; do
              _nm_ms=${_nm_ms#0}
            done
            printf '%s\n' "$_nm_ms"
            return 0
            ;;
        esac
        ;;
    esac
  fi
  _nm_t=$(date +%s 2>/dev/null || true)
  case "$_nm_t" in
    ''|*[!0-9]*) printf '0\n' ;;
    *)
      while [ "${#_nm_t}" -gt 1 ] && [ "${_nm_t#0}" != "$_nm_t" ]; do
        _nm_t=${_nm_t#0}
      done
      if [ "$_nm_t" = "0" ]; then
        printf '0\n'
      else
        printf '%s000\n' "$_nm_t"
      fi
      ;;
  esac
}

cmd() {
  local name="$1" suf="$2" body="${3:-}" mode="${4:-}"
  local out d rest code r
  # Use a single nc request so that 5xx/4xx errors are not double-sent (wget -qO- discards
  # non-200 responses and caused unintentional duplicate command execution on failures).
  out="$(kex "$(declare -f pod_now_ms)"$'\n''s=$(pod_now_ms)
base="$1"; vin="$2"; suf="$3"; body="$4"; to="$5"; body_len="$6"
host=$(printf "%s" "$base" | sed -e "s,^http://,," -e "s,/.*$,," -e "s,:.*$,,")
port=$(printf "%s" "$base" | sed -n "s,^http://[^:]*:\([0-9]*\).*,\1,p")
[ -z "$port" ] && port=80
raw=$(printf "POST /api/1/vehicles/%s/command/%s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\nContent-Length: %s\r\nConnection: close\r\n\r\n%s" \
  "$vin" "$suf" "$host" "$body_len" "$body" | nc -w "$to" "$host" "$port" 2>/dev/null)
code=$(printf "%s\n" "$raw" | head -n1 | cut -d" " -f2)
b=$(printf "%s" "$raw" | sed -e "1,/^\r\{0,1\}\$/d")
e=$(pod_now_ms); d=$((e-s)); [ "$d" -lt 0 ] && d=0
printf "%s|%s|%s\n" "$d" "$code" "$b"' \
    "$ESC_BASE" "$ESC_VIN" "$suf" "$body" "$TIMEOUT" "${#body}")"
  d="${out%%|*}"; rest="${out#*|}"; code="${rest%%|*}"; r="${rest#*|}"
  echo "  ${name}: ${d}ms (HTTP ${code:-none})  ->  $r"
  local decision status msg
  decision="$(python3 -c '
import json, sys

name = sys.argv[1]
mode = sys.argv[2]
code = sys.argv[3]
raw = sys.argv[4]

if not raw or not code:
    if mode == "reject":
        print(f"FAIL|{name}: no signed reply (transport timeout) — cannot confirm role boundary")
    else:
        print(f"FAIL|{name} failed/timed out (no response)")
    sys.exit(0)

def unique_object(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise ValueError("duplicate response key")
        obj[key] = value
    return obj

def reject_constant(value):
    raise ValueError("non-JSON numeric constant")

try:
    data = json.loads(raw, object_pairs_hook=unique_object, parse_constant=reject_constant)
except Exception:
    if mode == "reject":
        print(f"FAIL|{name}: invalid rejection format (malformed JSON): {raw}")
    elif mode == "soft":
        print(f"FAIL|{name}: malformed JSON response (HTTP {code}): {raw}")
    else:
        print(f"FAIL|{name} failed (malformed JSON, HTTP {code}): {raw}")
    sys.exit(0)

res_obj = None
if isinstance(data, dict):
    if "response" in data:
        if isinstance(data["response"], dict) and not any(key in data for key in ["result", "reason"]):
            res_obj = data["response"]
    else:
        res_obj = data

if not res_obj or "result" not in res_obj or not isinstance(res_obj["result"], bool):
    if mode == "reject":
        print(f"FAIL|{name}: invalid rejection format (missing boolean result): {raw}")
    elif mode == "soft":
        print(f"FAIL|{name}: invalid rejection format (HTTP {code} without result:false): {raw}")
    else:
        print(f"FAIL|{name} failed/timed out (HTTP {code}): {raw}")
    sys.exit(0)

result = res_obj["result"]

if result is True:
    if mode == "reject":
        print(f"FAIL|{name} was ACCEPTED — key has more than Charging-Manager privileges (role-boundary regression!)")
    elif code != "200":
        print(f"FAIL|{name} returned HTTP {code} with result:true: {raw}")
    else:
        print(f"PASS|{name} executed")
    sys.exit(0)

# result is False:
reason = res_obj.get("reason")
if not isinstance(reason, str) or not reason.strip():
    print(f"FAIL|{name}: invalid failure reason (expected a nonempty string): {raw}")
    sys.exit(0)
reason_l = reason.strip().lower()

# The firmware also emits this text before sending the command, for missing,
# empty or invalid SessionInfo HMACs. It cannot prove a vehicle role refusal.
if "authentication failed" in reason_l:
    print(f"FAIL|{name}: unverified authentication outcome — cannot confirm vehicle refusal: {raw}")
    sys.exit(0)

role_refusals = {
    "not authorized",
    "unauthorized",
    "denied",
    "vcsec command rejected: unauthorized",
    "vehicle fault: vehicle permission denied",
}
if mode == "reject":
    if code != "502":
        print(f"FAIL|{name}: HTTP {code} (expected 502 from vehicle rejection) — cannot confirm role boundary")
        sys.exit(0)
    if any(sub in reason_l for sub in ["not reachable", "unreachable", "timed out", "timeout", "vehicle asleep"]):
        print(f"FAIL|{name}: car unreachable (not actually refused) — cannot confirm role boundary; re-run with the car awake")
    elif reason_l in role_refusals:
        print(f"PASS|{name} correctly refused by the car (Charging-Manager role boundary holds)")
    else:
        print(f"FAIL|{name}: rejection reason not authenticated vehicle refusal: {raw}")
    sys.exit(0)

if mode == "soft":
    if code != "502":
        print(f"FAIL|{name} failed locally (HTTP {code}): {raw}")
        sys.exit(0)
    local_or_transport = [
        "not reachable",
        "unreachable",
        "timed out",
        "timeout",
        "vehicle asleep",
        "service not ready",
        "runtime unavailable",
        "runtime key is not verified",
        "out of memory",
        "invalid uri",
        "vin mismatch",
        "unknown command",
        "request body",
        "command queue full",
        "command enqueue failed",
        "command completion unavailable",
        "command deadline exhausted",
        "connection lost",
        "payload build failed",
    ]
    vehicle_responses = {
        "key not on whitelist - pairing required",
        "command rejected by vehicle",
        "vcsec command failed with error status",
        "vcsec command rejected",
        "vcsec command rejected: unknown",
        "vcsec command rejected: closures open",
        "vcsec command rejected: already on",
        "vcsec command rejected: disabled for user command",
        "vcsec command rejected: vehicle not in park",
        "vcsec command rejected: unauthorized",
        "vcsec command rejected: not allowed over transport",
        "vehicle fault: key not on whitelist",
        "vehicle fault: vehicle permission denied",
        "vehicle fault: invalid vehicle command",
        "vehicle fault: vehicle remote access disabled",
        "vehicle fault: vehicle service access disabled",
        "infotainment action failed",
        "already_closed",
        "already_open",
        "already_set",
        "complete",
        "could_not_reach_service",
        "not authorized",
        "unauthorized",
        "denied",
        "not_charging",
        "charging",
        "is_charging",
        "charging_port_closed",
    }
    action_reason = reason_l
    for prefix in ["infotainment action failed: ", "action failed: "]:
        if reason_l.startswith(prefix):
            action_reason = reason_l[len(prefix):]
            break
    if any(sub in reason_l for sub in local_or_transport):
        print(f"FAIL|{name}: proxy or reachability error: {raw}")
    elif action_reason in vehicle_responses:
        print(f"NOTE|{name} returned false (HTTP {code}) — car-side rejection (depends on live state), not a proxy fault")
    else:
        print(f"FAIL|{name}: unverified failure outcome (HTTP {code}): {raw}")
    sys.exit(0)

# strict mode with result=False
print(f"FAIL|{name} failed/timed out (HTTP {code}): {raw}")
' "$name" "$mode" "${code:-}" "$r")"

  status="${decision%%|*}"
  msg="${decision#*|}"
  case "$status" in
    PASS) ok "$msg" ;;
    FAIL) bad "$msg" ;;
    NOTE) echo "  NOTE  $msg" ;;
    *) bad "$name: internal error evaluating response ($decision)" ;;
  esac
}

# This function is also used inside the pod's POSIX shell. Keep the exact body,
# including any trailing newline, because evcc compares the entire error token.
evcc_data_error() {
  case "$1:$2:$3" in
    503:charge_state:ErrAsleep|503:climate_state:ErrAsleep|503:drive_state:ErrAsleep|503:charge_state:ErrMustRetry)
      return 0 ;;
    *) return 1 ;;
  esac
}

evcc_charge_baseline() {
  python3 -c '
import json, sys

def unique_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("duplicate response key")
    return obj

try:
    snapshot = json.load(sys.stdin, object_pairs_hook=unique_object)
    charge, age = snapshot["vehicle"], snapshot["charge_age_s"]
    amps, limit = charge["amps"], charge["charge_limit"]
    if (snapshot["link"] != "awake" or type(age) is not int or not 0 <= age <= 30
            or type(amps) is not int or not 0 <= amps <= 48
            or type(limit) is not int or not 50 <= limit <= 100):
        sys.exit(1)
except (ValueError, TypeError, KeyError):
    sys.exit(1)
print(amps, limit)
'
}

evcc_status_ble_connected() {
  python3 -c '
import json, sys

def reject_constant(_):
    raise ValueError("non-finite JSON constant")

def unique_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("duplicate response key")
    return obj

try:
    snapshot = json.load(sys.stdin, object_pairs_hook=unique_object, parse_constant=reject_constant)
    if not isinstance(snapshot, dict):
        sys.exit(1)
    ble = snapshot.get("ble")
    if not isinstance(ble, dict) or ble.get("connected") is not True:
        sys.exit(1)
except (ValueError, TypeError):
    sys.exit(1)
'
}

# evcc's own setter requests (evcc-io/evcc 79b4a8b, templates/definition/vehicle/tesla-ble.yaml).
# chargeEnable and wakeup have no `body:` line, so evcc's HTTP plugin posts the setter value as a
# JSON scalar; maxcurrent posts an object. The live run and the self-test call these same helpers.
evcc_wake_up()      { cmd "wake_up" "wake_up" 'true'; }
evcc_charge_start() { cmd "charge_start" "charge_start" 'true' soft; }
evcc_charge_stop()  { cmd "charge_stop" "charge_stop" 'false' soft; }
evcc_max_current()  { cmd "set_charging_amps($1)" "set_charging_amps" "{\"charging_amps\": $1}"; }

self_test() {
  local ESC_BASE="http://127.0.0.1" ESC_VIN="TESTVIN" TIMEOUT=5
  local mock_code="" mock_body=""
  st_dir="$(mktemp -d)" || exit 1
  if [ -z "$st_dir" ] || [ ! -d "$st_dir" ]; then
    echo "self_test FAILED: could not create a temporary directory" >&2
    exit 1
  fi
  trap 'rm -rf "$st_dir"' EXIT

  kex() {
    local script="$1"
    shift
    echo "10|$mock_code|$mock_body"
  }

  # expect_fail MODE NAME [BRANCH]: the case must count a failure; with BRANCH, the failure
  # message must also contain that text, so a case cannot pass through the wrong branch.
  expect_fail() {
    local test_mode="$1" test_name="$2" want="${3:-}"
    local prev_fail=$fail
    cmd "$test_name" "dummy" "{}" "$test_mode" >"$st_dir/out" 2>&1 || true
    if [ "$fail" -le "$prev_fail" ]; then
      echo "self_test FAILED: expected failure for $test_name ($test_mode), but fail count did not increase" >&2
      exit 1
    fi
    if [ -n "$want" ] && ! grep -qF -- "$want" "$st_dir/out"; then
      echo "self_test FAILED: $test_name ($test_mode) failed outside the expected branch \"$want\"" >&2
      exit 1
    fi
  }

  expect_pass() {
    local test_mode="$1" test_name="$2"
    local prev_fail=$fail
    local prev_pass=$pass
    cmd "$test_name" "dummy" "{}" "$test_mode" >"$st_dir/out" 2>&1 || true
    if [ "$fail" -ne "$prev_fail" ]; then
      echo "self_test FAILED: expected pass for $test_name ($test_mode), but fail count increased" >&2
      exit 1
    fi
    if [ "$test_mode" = soft ]; then
      if [ "$pass" -ne "$prev_pass" ] || ! grep -qF -- "NOTE  $test_name returned false" "$st_dir/out"; then
        echo "self_test FAILED: expected the car-side NOTE branch for $test_name ($test_mode)" >&2
        exit 1
      fi
    elif [ "$pass" -ne $((prev_pass + 1)) ]; then
      echo "self_test FAILED: expected a counted pass for $test_name ($test_mode)" >&2
      exit 1
    fi
  }

  # Each top-level result branch has a discriminating assertion, not merely a fail count.
  for test_mode in "" soft reject; do
    mock_code=""; mock_body=""
    if [ "$test_mode" = reject ]; then
      expect_fail "$test_mode" "empty reply ($test_mode)" "no signed reply (transport timeout)"
    else
      expect_fail "$test_mode" "empty reply ($test_mode)" "failed/timed out (no response)"
    fi
  done
  mock_code="200"; mock_body='{"result":true}'
  expect_fail reject "reject accepted command" "was ACCEPTED"
  for mock_code in 200 400 503; do
    mock_body='{"result":false,"reason":"denied"}'
    expect_fail reject "reject well-formed HTTP $mock_code refusal" "expected 502 from vehicle rejection"
    expect_fail soft "soft well-formed HTTP $mock_code refusal" "failed locally (HTTP $mock_code)"
  done
  mock_code="502"; mock_body='{"result":false,"reason":"denied"}'
  expect_fail "" "strict well-formed refusal" "failed/timed out (HTTP 502)"

  # Pin every local/transport substring separately. Overlapping timeout/timed-out spellings
  # remain distinct fixtures so removing one entry cannot fall through to an unknown reason.
  for reason in \
    "not reachable" unreachable "timed out" timeout "vehicle asleep" "service not ready" \
    "runtime unavailable" "runtime key is not verified" "out of memory" "invalid uri" \
    "vin mismatch" "unknown command" "request body" "command queue full" \
    "command enqueue failed" "command completion unavailable" "command deadline exhausted" \
    "connection lost" "payload build failed"; do
    mock_body="{\"result\":false,\"reason\":\"$reason\"}"
    expect_fail soft "transport reason $reason" "proxy or reachability error"
  done
  for reason in "not reachable" unreachable "timed out" timeout "vehicle asleep"; do
    mock_body="{\"result\":false,\"reason\":\"$reason\"}"
    expect_fail reject "unconfirmed role: $reason" "car unreachable"
  done

  # The recognized vehicle response branch must remain a NOTE, never a counted success.
  for reason in \
    "key not on whitelist - pairing required" "command rejected by vehicle" \
    "vcsec command failed with error status" "VCSEC command rejected" \
    "VCSEC command rejected: unknown" "VCSEC command rejected: closures open" \
    "VCSEC command rejected: already on" "VCSEC command rejected: disabled for user command" \
    "VCSEC command rejected: vehicle not in park" "VCSEC command rejected: unauthorized" \
    "VCSEC command rejected: not allowed over transport" \
    "vehicle fault: key not on whitelist" "vehicle fault: vehicle permission denied" \
    "vehicle fault: invalid vehicle command" "vehicle fault: vehicle remote access disabled" \
    "vehicle fault: vehicle service access disabled" \
    "infotainment action failed" \
    already_closed already_open already_set complete could_not_reach_service \
    "not authorized" unauthorized denied not_charging charging is_charging charging_port_closed; do
    for prefix in "" "infotainment action failed: " "action failed: "; do
      mock_body="{\"result\":false,\"reason\":\"$prefix$reason\"}"
      expect_pass soft "vehicle reason $prefix$reason"
    done
  done

  # Soft mode tests:
  # 1. HTTP 400, invalid JSON -> must fail
  mock_code="400"; mock_body='{"error":"invalid JSON"}'
  expect_fail "soft" "soft HTTP 400 invalid JSON"

  # 2. HTTP 503, out of memory -> must fail
  mock_code="503"; mock_body='{"error":"out of memory"}'
  expect_fail "soft" "soft HTTP 503 out of memory"

  # 3. HTTP 502, vehicle service not ready -> must fail as a proxy/reachability error
  mock_code="502"; mock_body='{"result":false,"reason":"vehicle service not ready"}'
  expect_fail "soft" "soft HTTP 502 vehicle service not ready" "proxy or reachability error"

  # 4. HTTP 502, locally generated vehicle asleep -> must fail as a proxy/reachability error
  mock_code="502"; mock_body='{"result":false,"reason":"vehicle asleep"}'
  expect_fail "soft" "soft HTTP 502 vehicle asleep" "proxy or reachability error"

  # 5. Soft mode with harmless vehicle-side rejection -> passes (softened)
  mock_code="502"; mock_body='{"result":false,"reason":"already_closed"}'
  expect_pass "soft" "soft HTTP 502 harmless vehicle rejection"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"complete"}}'
  expect_pass "soft" "soft HTTP 502 vehicle charging complete"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"command rejected by vehicle"}}'
  expect_pass "soft" "soft HTTP 502 command rejected by vehicle"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"action failed: charging_port_closed"}}'
  expect_pass "soft" "soft HTTP 502 action failed: charging_port_closed"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"key not on whitelist - pairing required"}}'
  expect_pass "soft" "soft HTTP 502 key not on whitelist"

  # Actual local producer reasons from vehicle_commands.cpp / http_api.cpp -> must fail!
  mock_code="502"; mock_body='{"response":{"result":false,"reason":"command queue full"}}'
  expect_fail "soft" "soft HTTP 502 command queue full" "proxy or reachability error"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"command enqueue failed"}}'
  expect_fail "soft" "soft HTTP 502 command enqueue failed" "proxy or reachability error"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"command completion unavailable"}}'
  expect_fail "soft" "soft HTTP 502 command completion unavailable" "proxy or reachability error"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"command deadline exhausted"}}'
  expect_fail "soft" "soft HTTP 502 command deadline exhausted" "proxy or reachability error"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"command deadline exhausted waiting for another request"}}'
  expect_fail "soft" "soft HTTP 502 command deadline exhausted waiting for request" "proxy or reachability error"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"runtime key is not verified; reboot or regenerate required"}}'
  expect_fail "soft" "soft HTTP 502 runtime key not verified" "proxy or reachability error"

  # Malformed JSON in soft, reject, and strict modes -> must fail!
  mock_code="502"; mock_body='{"response":{"result":false'
  expect_fail "soft" "soft HTTP 502 truncated JSON"

  mock_code="502"; mock_body='{"response":{"result":false'
  expect_fail "reject" "reject HTTP 502 truncated JSON"

  mock_code="200"; mock_body='{"response":{"result":true'
  expect_fail "" "strict HTTP 200 truncated JSON"

  # Unknown failure outcome in soft mode -> must fail!
  mock_code="502"; mock_body='{"result":false,"reason":"mystery failure"}'
  expect_fail "soft" "soft HTTP 502 unknown failure reason" "unverified failure outcome"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":null}}'
  expect_fail "soft" "soft HTTP 502 null reason"

  # Authentication errors are also emitted locally before a command payload.
  mock_code="502"; mock_body='{"result":false,"reason":"authentication failed"}'
  expect_fail "reject" "reject HTTP 502 ambiguous authentication failure"
  expect_fail "soft" "soft HTTP 502 ambiguous authentication failure"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"signed message authentication failed"}}'
  expect_fail "reject" "reject HTTP 502 signed message authentication failure"
  expect_fail "soft" "soft HTTP 502 signed message authentication failure"

  mock_code="502"; mock_body='{"response":{"result":false,"reason":"VCSEC authentication failed"}}'
  expect_fail "reject" "reject HTTP 502 VCSEC authentication failure"
  expect_fail "soft" "soft HTTP 502 VCSEC authentication failure"

  # Schema-invalid and mixed-scope reasons must never certify a vehicle response.
  for mock_body in \
    '{"response":{"result":false,"reason":{"authentication failed":true}}}' \
    '{"response":{"result":false,"reason":["denied"]}}' \
    '{"response":{"result":false,"reason":null},"reason":"denied"}' \
    '{"response":{"result":false,"reason":"denied"},"result":true}' \
    '{"response":null,"result":false,"reason":"denied"}' \
    '{"result":false,"reason":"denied","reason":"not authorized"}'; do
    expect_fail "reject" "reject invalid reason schema/scope"
    expect_fail "soft" "soft invalid reason schema/scope"
  done

  mock_body='{"result":false,"reason":"authorization denied response was not authenticated"}'
  expect_fail "reject" "reject unverified refusal substring"
  expect_fail "soft" "soft unverified refusal substring"

  mock_body='{"result":false,"reason":"local verification failed after charging request"}'
  expect_fail "soft" "soft local error containing charging"

  mock_body='{"response":{"result":false,"reason":"Infotainment action failed"}}'
  expect_pass "soft" "soft explicit CarServer error without optional reason"
  expect_fail "reject" "reject CarServer error without a role reason"

  for constant in NaN Infinity -Infinity; do
    mock_body="{\"result\":false,\"reason\":\"denied\",\"extra\":$constant}"
    expect_fail "reject" "reject non-JSON numeric constant"
    expect_fail "soft" "soft non-JSON numeric constant"
    mock_code="200"; mock_body="{\"result\":true,\"extra\":$constant}"
    expect_fail "" "strict non-JSON numeric constant"
    mock_code="502"
  done

  # Reject mode needs an explicit refusal rather than a substring match.

  mock_code="502"; mock_body='{"result":false,"reason":"not authorized"}'
  expect_pass "reject" "reject HTTP 502 not authorized"

  mock_code="502"; mock_body='{"result":false,"reason":"unauthorized"}'
  expect_pass "reject" "reject HTTP 502 unauthorized"

  mock_code="502"; mock_body='{"result":false,"reason":"denied"}'
  expect_pass "reject" "reject HTTP 502 denied"

  mock_code="502"; mock_body='{"result":false,"reason":"VCSEC command rejected: unauthorized"}'
  expect_pass "reject" "reject HTTP 502 VCSEC command rejected: unauthorized"

  mock_code="502"; mock_body='{"result":false,"reason":"vehicle fault: vehicle permission denied"}'
  expect_pass "reject" "reject HTTP 502 vehicle fault: vehicle permission denied"

  mock_code="502"; mock_body='{"result":false,"reason":"VCSEC command rejected"}'
  expect_fail "reject" "reject HTTP 502 unattributed VCSEC command rejected" "rejection reason not authenticated vehicle refusal"

  mock_code="502"; mock_body='{"result":false,"reason":"VCSEC command rejected: not allowed over transport"}'
  expect_fail "reject" "reject HTTP 502 VCSEC not allowed over transport" "rejection reason not authenticated vehicle refusal"

  mock_code="502"; mock_body='{"result":false,"reason":"command outcome unknown; command may have executed"}'
  expect_fail "reject" "reject HTTP 502 uncertain outcome" "rejection reason not authenticated vehicle refusal"

  # 7. Reject mode with local 400, 503, or reachability timeout -> must fail!
  mock_code="400"; mock_body='{"error":"bad request"}'
  expect_fail "reject" "reject HTTP 400"

  mock_code="503"; mock_body='{"error":"out of memory"}'
  expect_fail "reject" "reject HTTP 503"

  mock_code="502"; mock_body='{"result":false,"reason":"not reachable"}'
  expect_fail "reject" "reject HTTP 502 not reachable" "car unreachable"

  mock_code="502"; mock_body='{"result":false,"reason":"vehicle asleep"}'
  expect_fail "reject" "reject HTTP 502 vehicle asleep" "car unreachable"

  # 8. Success execution (HTTP 200 with result:true) in default mode -> passes
  mock_code="200"; mock_body='{"result":true}'
  expect_pass "" "normal HTTP 200 result:true"

  mock_code="200"; mock_body='{"response":{"result":true,"command":"wake_up","vin":"TESTVIN"}}'
  expect_pass "" "normal HTTP 200 nested response result:true"

  mock_body='{"response":{"result":false,"result":true}}'
  expect_fail "" "strict HTTP 200 duplicate result"

  # Non-200 status with result:true must fail in strict mode
  mock_code="502"; mock_body='{"result":true}'
  expect_fail "" "strict HTTP 502 result:true"

  mock_code="500"; mock_body='{"result":true}'
  expect_fail "" "strict HTTP 500 result:true"

  # evcc request replay: run cmd's real request snippet against a recording nc and assert the
  # bytes evcc's requests share with it: request line, Content-Length and body. (The script's own
  # Content-Type header is not part of that claim: evcc's template sends none, and the firmware
  # ignores it.) The fake nc answers with LF-only lines so the response split works with GNU and
  # BSD sed alike.
  mkdir -p "$st_dir/bin"
  printf '#!/bin/sh\ncat > "$E2E_REC"\nprintf "HTTP/1.1 200 OK\\n\\n{\\"response\\":{\\"result\\":true,\\"reason\\":\\"\\"}}"\n' \
    > "$st_dir/bin/nc"
  printf '#!/bin/sh\necho 1000\n' > "$st_dir/bin/date"
  chmod +x "$st_dir/bin/nc" "$st_dir/bin/date"
  kex() {
    local script="$1"
    shift
    PATH="$st_dir/bin:$PATH" E2E_REC="$st_dir/request" sh -c "$script" _ "$@"
  }

  # expect_request SUFFIX BODY HELPER [ARG]: the live helper must send exactly evcc's request.
  expect_request() {
    local suf="$1" body="$2" prev_pass=$pass
    shift 2
    rm -f "$st_dir/request"
    "$@" >"$st_dir/out" 2>&1 || true
    if [ "$pass" -ne $((prev_pass + 1)) ]; then
      echo "self_test FAILED: evcc $suf replay did not pass: $(cat "$st_dir/out")" >&2
      exit 1
    fi
    python3 - "$st_dir/request" "$suf" "$body" <<'PY' || exit 1
import sys

raw = open(sys.argv[1], "rb").read()
suf, body = sys.argv[2], sys.argv[3].encode()
head, sep, payload = raw.partition(b"\r\n\r\n")
lines = head.split(b"\r\n")
errors = []
if lines[0] != f"POST /api/1/vehicles/TESTVIN/command/{suf} HTTP/1.1".encode():
    errors.append(f"request line {lines[0]!r}")
if f"Content-Length: {len(body)}".encode() not in lines:
    errors.append(f"Content-Length does not match {len(body)} body bytes")
if not sep or payload != body:
    errors.append(f"body {payload!r} != {body!r}")
if errors:
    print(f"self_test FAILED: evcc {suf} request: " + "; ".join(errors), file=sys.stderr)
    sys.exit(1)
PY
  }

  expect_request "wake_up" 'true' evcc_wake_up
  expect_request "charge_start" 'true' evcc_charge_start
  expect_request "charge_stop" 'false' evcc_charge_stop
  expect_request "set_charging_amps" '{"charging_amps": 16}' evcc_max_current 16
  expect_request "single_quote" '{"note":"don'\''t"}' cmd "single_quote" "single_quote" '{"note":"don'\''t"}'

  # Sub-second pod timing self-tests under real /bin/sh (GNU, BusyBox %N, /proc/uptime, BSD fallback).
  local tdir="$st_dir/timing"
  mkdir -p "$tdir/bin"
  assert_pod_now_ms() {
    local label="$1" expected="$2" got
    got="$(PATH="$tdir/bin:/bin:/usr/bin" E2E_PROC_UPTIME="$tdir/uptime" \
      /bin/sh -c "$(declare -f pod_now_ms)"$'\n'"pod_now_ms")" || {
      echo "self_test FAILED: pod_now_ms errored for $label" >&2
      exit 1
    }
    if [ "$got" != "$expected" ]; then
      echo "self_test FAILED: pod_now_ms ($label) returned '$got', expected '$expected'" >&2
      exit 1
    fi
  }

  printf '%s\n' '#!/bin/sh' 'case "$1" in +%s%3N) echo 1700000000123 ;; *) echo 1700000000 ;; esac' \
    > "$tdir/bin/date"
  chmod +x "$tdir/bin/date"
  rm -f "$tdir/uptime"
  assert_pod_now_ms "GNU date +%s%3N" "1700000000123"

  printf '%s\n' '#!/bin/sh' 'case "$1" in +%s%N) echo 1700000000456789012 ;; *) echo 1700000000 ;; esac' \
    > "$tdir/bin/date"
  assert_pod_now_ms "BusyBox %N only" "1700000000456"

  printf '%s\n' '#!/bin/sh' 'case "$1" in +%s%N) echo 1700000000N ;; *) echo 1700000000 ;; esac' \
    > "$tdir/bin/date"
  for spec in \
    "123456.08 999.00|123456080" \
    "0.09 0.00|90" \
    "0.00 0.00|0" \
    "42.5 1.0|42500" \
    "42.1234 1.0|42123" \
    "42 1.0|42000" \
    "1.2.3 0.0|1700000000000"; do
    printf '%s\n' "${spec%%|*}" > "$tdir/uptime"
    assert_pod_now_ms "/proc/uptime=${spec%%|*}" "${spec#*|}"
  done

  printf '%s\n' '#!/bin/sh' 'case "$1" in +%s%3N) echo 17000000003N ;; +%s%N) echo 1700000000N ;; *) echo 1700000000 ;; esac' \
    > "$tdir/bin/date"
  rm -f "$tdir/uptime"
  assert_pod_now_ms "BSD/macOS fallback without /proc/uptime" "1700000000000"

  # End-to-end cmd() timing tests using real /bin/sh inside kex().
  run_cmd_timing() {
    local label="$1" expected_ms="$2" prev_pass=$pass prev_fail=$fail
    kex() {
      local script="$1"
      shift
      PATH="$tdir/bin:$PATH" E2E_PROC_UPTIME="$tdir/uptime" \
        E2E_UPTIME_AFTER="$tdir/uptime.after" E2E_MARKER="$tdir/marker" /bin/sh -c "$script" _ "$@"
    }
    cmd "timing($label)" "wake_up" 'true' > "$tdir/cmd.out" 2>&1 || true
    if [ "$pass" -ne $((prev_pass + 1)) ] || [ "$fail" -ne "$prev_fail" ] || \
       ! grep -qF -- " ${expected_ms}ms (" "$tdir/cmd.out"; then
      echo "self_test FAILED: cmd() timing ($label) expected pass + ${expected_ms}ms, got: $(cat "$tdir/cmd.out")" >&2
      exit 1
    fi
  }

  printf '%s\n' '#!/bin/sh' 'cat >/dev/null' \
    'if [ -f "$E2E_UPTIME_AFTER" ]; then cp "$E2E_UPTIME_AFTER" "$E2E_PROC_UPTIME"; fi' \
    ': > "$E2E_MARKER"' \
    'printf "HTTP/1.1 200 OK\n\n{\"response\":{\"result\":true,\"reason\":\"\"}}"' \
    > "$tdir/bin/nc"
  chmod +x "$tdir/bin/nc"

  printf '%s\n' '#!/bin/sh' 'case "$1" in +%s%N) echo 1700000000N ;; *) echo 1700000000 ;; esac' \
    > "$tdir/bin/date"
  printf '100.08 0.00\n' > "$tdir/uptime"
  printf '100.81 0.00\n' > "$tdir/uptime.after"
  rm -f "$tdir/marker"
  run_cmd_timing "BusyBox + /proc/uptime" "730"

  rm -f "$tdir/uptime" "$tdir/uptime.after" "$tdir/marker"
  printf '%s\n' '#!/bin/sh' 'if [ -f "$E2E_MARKER" ]; then echo 1700000008; else echo 1700000000; fi' \
    > "$tdir/bin/date"
  run_cmd_timing "BusyBox seconds fallback" "8000"

  rm -f "$tdir/uptime" "$tdir/uptime.after" "$tdir/marker"
  printf '%s\n' '#!/bin/sh' 'case "$1" in +%s%3N) if [ -f "$E2E_MARKER" ]; then echo 1700000009900; else echo 1700000010100; fi ;; *) echo 1700000010 ;; esac' \
    > "$tdir/bin/date"
  run_cmd_timing "negative clock-step clamp" "0"

  kex() {
    local script="$1"
    shift
    PATH="$st_dir/bin:$PATH" E2E_REC="$st_dir/request" sh -c "$script" _ "$@"
  }

  evcc_data_error 503 charge_state ErrAsleep || exit 1
  evcc_data_error 503 charge_state ErrMustRetry || exit 1
  evcc_data_error 503 climate_state ErrAsleep || exit 1
  evcc_data_error 503 drive_state ErrAsleep || exit 1
  if evcc_data_error 503 charge_state $'ErrAsleep\n' ||
     evcc_data_error 200 charge_state ErrAsleep ||
     evcc_data_error 503 climate_state ErrMustRetry ||
     evcc_data_error 503 charge_state '{"reason":"ErrAsleep"}'; then
    echo "self_test FAILED: malformed or unhandled evcc data error accepted" >&2
    exit 1
  fi
  local good_baseline='{"link":"awake","charge_age_s":30,"vehicle":{"amps":0,"charge_limit":80}}'
  [ "$(evcc_charge_baseline <<< "$good_baseline")" = "0 80" ] || exit 1
  for mock_body in 'ErrAsleep' 'ErrMustRetry' "${good_baseline/awake/idle}" "${good_baseline/30/31}" \
    '{"link":"awake","vehicle":{"amps":0,"charge_limit":80}}' \
    '{"link":"awake","charge_age_s":0,"vehicle":{"amps":null,"charge_limit":80}}' \
    '{"link":"awake","charge_age_s":0,"vehicle":{"amps":49,"charge_limit":80}}' \
    '{"link":"awake","charge_age_s":0,"vehicle":{"amps":0,"charge_limit":false}}'; do
    if evcc_charge_baseline <<< "$mock_body"; then
      echo "self_test FAILED: unsafe current/limit baseline accepted" >&2
      exit 1
    fi
  done
  for mock_body in \
    '{"mqtt":{"connected":false},"ble":{"connected":true,"scanning":false}}' \
    '{"mqtt":{"connected":true},"ble":{"connected":true}}'; do
    if ! evcc_status_ble_connected <<< "$mock_body"; then
      echo "self_test FAILED: valid ble.connected=true status rejected: $mock_body" >&2
      exit 1
    fi
  done
  for mock_body in \
    '{"mqtt":{"configured":true,"connected":true},"ble":{"connected":false,"scanning":true}}' \
    '{"mqtt":{"connected":true}}' \
    '{"ble":{"connected":false}}' \
    '{"ble":{"connected":1}}' \
    '{"ble":{"connected":"true"}}' \
    '{"ble":true}' \
    '{"ble":{"connected":false,"connected":true}}' \
    '{"ble":{"connected":true},"x":NaN}' \
    '[true]' \
    '' \
    '{"ble":{"connected":true'; do
    if evcc_status_ble_connected <<< "$mock_body"; then
      echo "self_test FAILED: non-BLE or malformed connected status accepted: $mock_body" >&2
      exit 1
    fi
  done

  # A live run must name its board and refuse before it contacts the cluster or a device. The child
  # gets an inert kubectl and no command scopes, so a regressed guard cannot reach a real cluster.
  printf '#!/bin/sh\n: > "$E2E_KUBECTL_CALLED"\nexit 1\n' > "$st_dir/bin/kubectl"
  chmod +x "$st_dir/bin/kubectl"
  local refused refused_rc=0
  refused="$(env -u ESP32_URL -u VIN -u RUN_COMMANDS -u ALLOW_CHARGE_TOGGLE -u RUN_ALL_COMMANDS \
    E2E_KUBECTL_CALLED="$st_dir/kubectl-called" PATH="$st_dir/bin:$PATH" \
    bash "${BASH_SOURCE[0]}" 2>&1)" || refused_rc=$?
  if [ "$refused_rc" -ne 2 ] || [[ "$refused" != *"approved board address"* ]] ||
     [ -e "$st_dir/kubectl-called" ]; then
    echo "self_test FAILED: a live run without ESP32_URL must refuse before kubectl (rc=$refused_rc)" >&2
    exit 1
  fi

  # Negative validation checks for ESP32_URL, VIN, TIMEOUT, ITER, EVCC_NS before kubectl.
  assert_live_rejected() {
    local desc="$1"
    shift
    local rc=0 out=""
    out="$(env -u ESP32_URL -u VIN -u EVCC_NS -u TIMEOUT -u ITER \
      -u RUN_COMMANDS -u ALLOW_CHARGE_TOGGLE -u RUN_ALL_COMMANDS \
      "$@" E2E_KUBECTL_CALLED="$st_dir/kubectl-called" PATH="$st_dir/bin:$PATH" \
      bash "${BASH_SOURCE[0]}" 2>&1)" || rc=$?
    if [ "$rc" -ne 2 ] || [ -e "$st_dir/kubectl-called" ]; then
      echo "self_test FAILED: invalid live input ($desc) was not rejected with exit 2 before kubectl (rc=$rc, out=$out)" >&2
      exit 1
    fi
  }
  assert_live_rejected "quoted ESP32_URL" ESP32_URL="http://127.0.0.1';id;#"
  assert_live_rejected "https ESP32_URL" ESP32_URL="https://127.0.0.1"
  assert_live_rejected "bad port ESP32_URL" ESP32_URL="http://127.0.0.1:99999"
  assert_live_rejected "bad VIN" ESP32_URL="http://127.0.0.1" VIN="BAD;VIN"
  assert_live_rejected "zero TIMEOUT" ESP32_URL="http://127.0.0.1" TIMEOUT="0"
  assert_live_rejected "bad TIMEOUT" ESP32_URL="http://127.0.0.1" TIMEOUT="5;id"
  assert_live_rejected "zero ITER" ESP32_URL="http://127.0.0.1" ITER="0"
  assert_live_rejected "non-numeric ITER" ESP32_URL="http://127.0.0.1" ITER="abc"
  assert_live_rejected "bad EVCC_NS" ESP32_URL="http://127.0.0.1" EVCC_NS="bad;ns"
  assert_live_rejected "leading-hyphen host ESP32_URL" ESP32_URL="http://-z"

  echo "e2e_evcc self-test: PASS"
  return 0
}

validate_vin() {
  [[ "$1" =~ ^[A-Za-z0-9_-]{1,32}$ ]]
}

validate_live_inputs() {
  if [ -z "$ESP32_URL" ]; then
    echo "FATAL: set ESP32_URL to the approved board address; every board requests the same mDNS name" >&2
    exit 2
  fi
  ESP32_URL="${ESP32_URL%/}"
  if ! [[ "$ESP32_URL" =~ ^http://[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?(\.[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?)*(:[0-9]{1,5})?$ ]]; then
    echo "FATAL: ESP32_URL must match http://<host>[:<port>] without path, query, or shell metacharacters" >&2
    exit 2
  fi
  if [[ "$ESP32_URL" =~ :([0-9]+)$ ]]; then
    local port="${BASH_REMATCH[1]}"
    if [ "$port" -lt 1 ] || [ "$port" -gt 65535 ]; then
      echo "FATAL: ESP32_URL port out of range (1..65535): $port" >&2
      exit 2
    fi
  fi
  if ! [[ "$EVCC_NS" =~ ^[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?$ ]]; then
    echo "FATAL: EVCC_NS must be a valid Kubernetes namespace label: $EVCC_NS" >&2
    exit 2
  fi
  if ! [[ "$TIMEOUT" =~ ^[1-9][0-9]*$ ]] || [ "$TIMEOUT" -gt 300 ]; then
    echo "FATAL: TIMEOUT must be a positive integer <= 300 seconds: $TIMEOUT" >&2
    exit 2
  fi
  if ! [[ "$ITER" =~ ^[1-9][0-9]*$ ]]; then
    echo "FATAL: ITER must be a positive integer: $ITER" >&2
    exit 2
  fi
  if [ -n "$VIN" ] && ! validate_vin "$VIN"; then
    echo "FATAL: VIN contains unsupported characters: $VIN" >&2
    exit 2
  fi
}

if [ "${1:-}" = "--self-test" ]; then
  self_test
  exit 0
fi

validate_live_inputs

POD="$(kubectl get pod -n "$EVCC_NS" -l app=evcc -o jsonpath='{.items[0].metadata.name}' 2>/dev/null)"
[ -z "$POD" ] && { echo "FATAL: no evcc pod found in ns/$EVCC_NS"; exit 2; }


# Discover the VIN from the device itself unless the caller pinned one. The firmware is the
# single source of truth (GET /status → "vin"), so no real vehicle identifier has to be
# committed to this repo — the test learns it from whichever board ESP32_URL points at.
if [ -z "$VIN" ]; then
  STATUS_RAW="$(kex 'wget -qO- --timeout="$1" "$2/status" 2>/dev/null' "$TIMEOUT" "$ESP32_URL")"
  VIN="$(python3 -c '
import json, sys
try:
    data = json.load(sys.stdin)
except Exception:
    sys.exit(1)
if isinstance(data, dict) and isinstance(data.get("vin"), str):
    print(data["vin"])
' <<< "$STATUS_RAW" 2>/dev/null || true)"
  if [ -z "$VIN" ] || ! validate_vin "$VIN"; then
    echo "FATAL: could not read valid VIN from $ESP32_URL/status — set VIN=… or check the device is reachable from the pod" >&2
    exit 2
  fi
  echo "VIN      : discovered $VIN from $ESP32_URL/status"
fi

echo "evcc pod : $EVCC_NS/$POD"
echo "target   : $ESP32_URL  VIN=$VIN"
echo "mode     : reads$( [ "$RUN_COMMANDS" = 1 ] && echo ' + commands' )$( [ "$ALLOW_CHARGE_TOGGLE" = 1 ] && echo ' + charge-toggle' )$( [ "$RUN_ALL_COMMANDS" = 1 ] && echo ' + all-commands' )"

# get URL  → prints body; timed_get URL → prints "<ms> <body>"
ESC_BASE="$ESP32_URL"; ESC_VIN="$VIN"

# ── 1. /status + /api/proxy/1/version (device health + evcc proxy detect) ───
hdr "1. GET /status + /api/proxy/1/version (device + proxy health)"
STATUS="$(kex 'wget -qO- --timeout="$1" "$2/status" 2>/dev/null' "$TIMEOUT" "$ESC_BASE")"
if echo "$STATUS" | grep -q '"paired":true'; then ok "device paired"; else bad "device not paired: $STATUS"; fi
if evcc_status_ble_connected <<< "$STATUS"; then
  ok "BLE connected"
else
  echo "  WARN  BLE not connected (reads still served from cache)"
fi
FW="$(echo "$STATUS" | sed -n 's/.*"version":"\([^"]*\)".*/\1/p')"; echo "  firmware: ${FW:-unknown}"
# read-only telemetry surface (feeds the HA/MQTT bridge); present once the rotating bg poll has run
echo "$STATUS" | grep -q '"tele"' && ok "telemetry block present (tele)" \
  || echo "  WARN  no tele block yet (rotating background poll may not have completed a cycle)"

# /api/proxy/1/version — proxy API-surface endpoint. The firmware's own web UI + OTA read it;
# evcc itself does NOT call it (the evcc tesla-ble template only POSTs commands + GETs
# vehicle_data). Checked here for firmware completeness + version coherence with /status.
VER="$(kex 'wget -qO- --timeout="$1" "$2/api/proxy/1/version" 2>/dev/null' "$TIMEOUT" "$ESC_BASE")"
echo "  proxy: $VER"
if echo "$VER" | grep -q '"platform"' && echo "$VER" | grep -q '"version"'; then
  ok "proxy version endpoint ok (/api/proxy/1/version)"
else
  bad "proxy version endpoint missing/malformed: $VER"
fi
# coherence: the proxy reports "<status.version>-esp32"; a mismatch means /status and the OTA
# image disagree (stale build / half-applied OTA).
if [ -n "$FW" ]; then
  echo "$VER" | grep -Fq "\"${FW}-esp32\"" && ok "version coherent (${FW}-esp32)" \
    || echo "  WARN  version mismatch: /status=$FW  vs  /api/proxy/1/version=$VER"
fi

# ── 2. vehicle_data burst — the critical no-timeout check ───────────────────
hdr "2. GET vehicle_data?endpoints=charge_state  (${ITER}× — evcc's poll)"
RES="$(kex "$(declare -f evcc_data_error pod_now_ms)"$'\n''VIN="$1"; BASE="$2"; N="$3"; TO="$4"
host=$(echo "$BASE" | sed -e "s,^http://,," -e "s,/.*$,," -e "s,:.*$,,"); port=$(echo "$BASE" | sed -n "s,^http://[^:]*:\([0-9]*\).*,\1,p"); [ -z "$port" ] && port=80
f=0; stale=0; pending=0; mx=0; sum=0; sample=""
sep=$(printf "\r\n\r\n."); sep=${sep%.}
for i in $(seq 1 "$N"); do
  s=$(pod_now_ms)
  raw=$(printf "GET /api/1/vehicles/%s/vehicle_data?endpoints=charge_state HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n" "$VIN" "$host" | nc -w "$TO" "$host" "$port" 2>/dev/null; printf .)
  code=$(printf "%s" "$raw" | head -n1 | cut -d" " -f2)
  case "$raw" in *"$sep"*) b=${raw#*"$sep"}; b=${b%.} ;; *) b="" ;; esac
  e=$(pod_now_ms); d=$((e-s)); [ "$d" -lt 0 ] && d=0; sum=$((sum+d)); [ $d -gt $mx ] && mx=$d
  if evcc_data_error "$code" charge_state "$b"; then
    pending=$((pending+1))
  elif { [ "$code" != "200" ] && [ "$code" != "503" ]; } || ! echo "$b" | grep -q "\"charge_state\""; then
    f=$((f+1))
  elif [ "$code" = "503" ] || ! echo "$b" | grep -q "\"result\":true"; then
    stale=$((stale+1))
  else
    sample=$b
  fi
done
echo "FAILS=$f STALE=$stale PENDING=$pending MAX=$mx AVG=$((sum/N))"
echo "SAMPLE=$sample"' "$ESC_VIN" "$ESC_BASE" "$ITER" "$TIMEOUT")"
FAILS=$(echo "$RES" | sed -n 's/.*FAILS=\([0-9]*\).*/\1/p')
STALE=$(echo "$RES" | sed -n 's/.*STALE=\([0-9]*\).*/\1/p')
PENDING=$(echo "$RES" | sed -n 's/.*PENDING=\([0-9]*\).*/\1/p')
MAXMS=$(echo "$RES" | sed -n 's/.*MAX=\([0-9]*\).*/\1/p')
AVGMS=$(echo "$RES" | sed -n 's/.*AVG=\([0-9]*\).*/\1/p')
SAMPLE=$(echo "$RES" | sed -n 's/^SAMPLE=//p')
echo "  latency: avg=${AVGMS}ms max=${MAXMS}ms   transport failures: ${FAILS}/${ITER}   stale: ${STALE:-0}/${ITER}   evcc pending/asleep: ${PENDING:-0}/${ITER}"
[ "${FAILS:-1}" = 0 ] && ok "0 timeouts/transport failures over ${ITER} polls" || bad "${FAILS} timeout(s)/transport failure(s)"
if [ -n "$SAMPLE" ]; then
  for fld in charging_state battery_level charge_limit_soc charger_power charge_rate charge_amps battery_range charge_energy_added minutes_to_full_charge; do
    echo "$SAMPLE" | grep -q "\"$fld\"" && ok "field present: $fld" || bad "field MISSING: $fld"
  done
else
  echo "  NOTE  charge_state: no successful sample; data fields unverified"
fi

# ── 2b. climate_state + drive_state — cache-only domain selectors ───────────
hdr "2b. GET vehicle_data?endpoints=climate_state / drive_state  (cache-only, no wake)"
for dom in climate_state drive_state; do
  case "$dom" in
    climate_state) pat='"is_preconditioning":\(true\|false\)'; fld="is_preconditioning" ;;
    *)             pat='"odometer":[0-9]'; fld="odometer" ;;
  esac
  DRES="$(kex "$(declare -f evcc_data_error)"$'\n''VIN="$1"; BASE="$2"; TO="$3"; DOM="$4"
host=$(echo "$BASE" | sed -e "s,^http://,," -e "s,/.*$,," -e "s,:.*$,,"); port=$(echo "$BASE" | sed -n "s,^http://[^:]*:\([0-9]*\).*,\1,p"); [ -z "$port" ] && port=80
sep=$(printf "\r\n\r\n."); sep=${sep%.}
raw=$(printf "GET /api/1/vehicles/%s/vehicle_data?endpoints=%s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n" "$VIN" "$DOM" "$host" | nc -w "$TO" "$host" "$port" 2>/dev/null; printf .)
code=$(printf "%s" "$raw" | head -n1 | cut -d" " -f2)
case "$raw" in *"$sep"*) b=${raw#*"$sep"}; b=${b%.} ;; *) b="" ;; esac
if evcc_data_error "$code" "$DOM" "$b"; then echo "ASLEEP=1"; fi
echo "CODE=$code"
echo "BODY=$b"' "$ESC_VIN" "$ESC_BASE" "$TIMEOUT" "$dom")"
  DCODE=$(echo "$DRES" | sed -n 's/^CODE=//p' | head -n1)
  DBODY=$(echo "$DRES" | sed -n 's/^BODY=//p' | head -n1)
  echo "  $dom: HTTP ${DCODE:-none}  ->  $DBODY"
  if [ "$(printf '%s\n' "$DRES" | head -n1)" = "ASLEEP=1" ]; then
    ok "$dom: evcc sleep response"
    echo "  NOTE  $dom: no sample; data fields unverified"
  elif [ -z "$DCODE" ] || [ -z "$DBODY" ]; then
    bad "$dom: transport failure or empty body"
  elif [ "$DCODE" = "400" ]; then
    bad "$dom: HTTP 400 — firmware lacks the $dom selector"
  elif [ "$DCODE" != "200" ] && [ "$DCODE" != "503" ]; then
    bad "$dom: unexpected HTTP $DCODE"
  elif echo "$DBODY" | grep -q "\"$dom\"" && echo "$DBODY" | grep -q "$pat"; then
    ok "$dom: $fld present (HTTP $DCODE)"
    if [ "$DCODE" = "503" ] || ! echo "$DBODY" | grep -q '"result":true'; then
      case "$dom" in
        climate_state) eff="climate inactive" ;;
        *)             eff="odometer unavailable" ;;
      esac
      echo "  NOTE  $dom: cache unfilled/stale/unavailable (car idle or asleep); evcc logs an error ($eff)"
    fi
  else
    bad "$dom: body lacks the $dom object or the $fld field (HTTP $DCODE)"
  fi
done

# ── 3. body_controller_state — live BLE read ──────────────────────────
hdr "3. GET body_controller_state  (live BLE, no-wake)"
BC="$(kex "$(declare -f pod_now_ms)"$'\n''s=$(pod_now_ms); b=$(wget -qO- --timeout="$1" "$2/api/1/vehicles/$3/body_controller_state" 2>/dev/null); e=$(pod_now_ms); d=$((e-s)); [ "$d" -lt 0 ] && d=0; echo "${d}ms $b"' "$TIMEOUT" "$ESC_BASE" "$ESC_VIN")"
echo "  $BC"
echo "$BC" | grep -q '"result":true' && ok "body_controller_state ok" || echo "  WARN  body_controller not ready (car may be asleep) — non-fatal for evcc"

# ── 4. Commands evcc issues (gated) ─────────────────────────────────────────
# cmd NAME URI-SUFFIX [JSON-BODY] [MODE]
#   Issues a command and times the full BLE round-trip *inside the pod* (one exec,
#   so the timing is real — not three separate kubectl execs). MODE (4th arg):
#     ""       — strict: car-side `result:false` is a FAIL.
#     "soft"   — `result:false` is a NOTE, not a FAIL: charge_start/charge_stop (and the
#                extended sweep) can depend on live state. NOTE is a harness observation;
#                evcc still treats the non-2xx response as an error, not an accepted setter.
#     "reject" — inverted: the command MUST be refused. NOTE the firmware does not
#                always return 200: it returns HTTP 502 with result:false on command rejection
#                or reachability error (reason="vehicle not reachable"), and HTTP 503 on
#                unavailable charge state. Therefore, result:false alone does NOT prove a
#                successful refusal. PASS requires HTTP 502/result:false and an exact reason
#                from the small role-refusal allowlist; ambiguous authentication fails.
#                result:true is a security regression (FAIL);
#                a reachability/timeout reason is FAIL "can't confirm — re-run awake".
#                This is what stops a sleeping car from false-PASSing.


if [ "$RUN_COMMANDS" = 1 ]; then
  hdr "4. Commands (write path → signed BLE → car)"

  # Already-awake wake requests can succeed without opening the active window.
  # Use /status for the current/limit and age of one coherent ChargeState snapshot.
  before_wake_fail=$fail
  evcc_wake_up
  if [ "$fail" -eq "$before_wake_fail" ] &&
     BASELINE_JSON="$(kex 'wget -qO- --timeout="$1" "$2/status?redact=1" 2>/dev/null' "$TIMEOUT" "$ESC_BASE")" &&
     BASELINE="$(evcc_charge_baseline <<< "$BASELINE_JSON")"; then
    read -r CUR_AMPS CUR_LIM <<< "$BASELINE"
    echo "  baseline: charge_amps=$CUR_AMPS  charge_limit_soc=$CUR_LIM"
    evcc_max_current "$CUR_AMPS"

    # Change and restore the charge limit; a no-op can be rejected when Complete.
    if [ "$CUR_LIM" -ge 60 ]; then
      NEWLIM=$((CUR_LIM-10))
      cmd "set_charge_limit(${NEWLIM})" "set_charge_limit" "{\"percent\":${NEWLIM}}"
      cmd "set_charge_limit(${CUR_LIM}) [restore]" "set_charge_limit" "{\"percent\":${CUR_LIM}}"
    fi
  else
    bad "no verified post-wake current/limit baseline; skipping current and limit writes"
  fi

  # Role-boundary negative test: the key is enrolled Charging-Manager-only, so the car
  # MUST refuse lock/unlock (see docs — door_lock/unlock exist for API completeness only).
  # A success here would mean the key carries owner privileges → security regression.
  cmd "door_lock"   "door_lock"   "" reject
  cmd "door_unlock" "door_unlock" "" reject

  if [ "$ALLOW_CHARGE_TOGGLE" = 1 ]; then
    evcc_charge_start
    evcc_charge_stop
  else
    echo "  SKIP  charge_start/charge_stop (set ALLOW_CHARGE_TOGGLE=1 to test; physically toggles charging)"
  fi

  # Extended sweep: exercise every remaining firmware command so a post-flash smoke test
  # proves the BLE write path + tesla-ble builder works for the whole command surface (not
  # just the evcc subset). These PHYSICALLY actuate the car; all are "soft" because car-side
  # acceptance depends on live state — the point is that each dispatches and round-trips
  # without faulting the proxy. Paired commands are issued both ways to net out the state.
  if [ "$RUN_ALL_COMMANDS" = 1 ]; then
    hdr "4b. Extended command sweep (PHYSICAL — every remaining firmware command)"
    cmd "charge_port_door_open"        "charge_port_door_open"        ""                                   soft
    cmd "charge_port_door_close"       "charge_port_door_close"       ""                                   soft
    cmd "flash_lights"                 "flash_lights"                 ""                                   soft
    cmd "honk_horn"                    "honk_horn"                    ""                                   soft
    cmd "auto_conditioning_start"      "auto_conditioning_start"      ""                                   soft
    cmd "auto_conditioning_stop"       "auto_conditioning_stop"       ""                                   soft
    cmd "set_sentry_mode(on)"          "set_sentry_mode"              '{"on":true}'                        soft
    cmd "set_sentry_mode(off)"         "set_sentry_mode"              '{"on":false}'                       soft
    cmd "set_scheduled_charging(on@120)" "set_scheduled_charging"     '{"enable":true,"start_minutes":120}' soft
    cmd "set_scheduled_charging(off)"  "set_scheduled_charging"       '{"enable":false,"start_minutes":0}'  soft
  else
    echo "  SKIP  extended sweep (set RUN_ALL_COMMANDS=1 to exercise every firmware command — PHYSICAL)"
  fi
else
  hdr "4. Commands  (SKIPPED — set RUN_COMMANDS=1 to test the write path)"
fi

# ── 5. evcc's own recent view of this vehicle ───────────────────────────────
hdr "5. evcc logs — recent Tesla errors/timeouts (last 30m)"
# match on the VIN, the device host (from ESP32_URL, minus scheme/port/path), or "tesla"
ESP32_HOST="${ESP32_URL#*://}"; ESP32_HOST="${ESP32_HOST%%[:/]*}"
ESP32_HOST_RE="${ESP32_HOST//./\\.}"
ERRS="$(kubectl logs -n "$EVCC_NS" "$POD" --since=30m 2>/dev/null | grep -iE -- "$ESC_VIN|$ESP32_HOST_RE|tesla" | grep -iE -- "timeout|deadline|canceled|refused|i/o" | tail -10)"
if [ -z "$ERRS" ]; then ok "no Tesla timeout/error log lines in the last 30m"; else
  bad "evcc reported Tesla errors:"; echo "$ERRS" | sed 's/^/      /'
fi

# ── summary ─────────────────────────────────────────────────────────────────
hdr "RESULT"
echo "  PASS=$pass  FAIL=$fail"
[ "$fail" -eq 0 ] && { echo "  ✅ e2e checks passed for the selected scope. See NOTE lines for unavailable samples."; exit 0; } \
                  || { echo "  ❌ e2e found problems (see FAIL lines above)."; exit 1; }
