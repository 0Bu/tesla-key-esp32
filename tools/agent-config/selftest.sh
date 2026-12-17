#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
exec bash "$root/scripts/with-host-python.sh" python3 "$root/tools/agent-config/check.py" --self-test
