#!/usr/bin/env bash
# Aggregate, runner-neutral Tesla PR policy entrypoint (thin wrapper over pr_gates.py).
set -u

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Fail closed if the companion library or unified Python engine is missing/incomplete.
# shellcheck source=/dev/null
if [ ! -f "$here/pr_gates.py" ] || [ ! -f "$here/merge_payload.py" ] || ! . "$here/pr-gate-lib.sh" 2>/dev/null; then
  echo "BLOCKED: runner-neutral PR gate library could not be loaded." >&2
  exit 2
fi
for fn in gate_feature_docs_relevant gate_vehicle_command_relevant gate_checkbox_status gate_is_renovate_maintenance_pr; do
  if [ "${GATE_PR_LIB_API:-}" != 3 ] || ! declare -F "$fn" >/dev/null 2>&1; then
    echo "BLOCKED: runner-neutral PR gate library is incomplete ($fn)." >&2
    exit 2
  fi
done
exec python3 "$here/pr_gates.py" check-gate "$@"
