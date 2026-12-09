#!/usr/bin/env python3
"""Extract the shipped background enqueue seam; host adapters perform no BLE I/O."""
import pathlib
import re
import runpy
import sys

root = pathlib.Path(__file__).resolve().parents[1]
body_in = runpy.run_path(str(root / 'test/test_runtime_boundary_contract.py'))['function_body_in']
source = (root / 'main/vehicle_telemetry.cpp').read_text()
parts = []
for name, pattern in (
    ('build_drive_state_poll', r'^int build_drive_state_poll\('),
    ('enqueue_background_poll_', r'^uint32_t VehicleController::enqueue_background_poll_\('),
    ('enqueue_telemetry_round_', r'^\[\[gnu::noinline\]\] void VehicleController::enqueue_telemetry_round_\('),
):
    start = re.search(pattern, source, re.M)
    if not start:
        raise AssertionError('missing production background seam: ' + name)
    body = body_in(source, name)
    prefix = source[start.start():source.index(body, start.start())]
    parts.append(prefix.replace('VehicleController::', 'BackgroundPollFixture::') + body)
# Run the actual charge scheduler and the post-runner observation against a passive bounded queue.
schedule_start = source.index('        const bool poll_cadence =')
schedule_end = source.index('        // Background telemetry refresh:', schedule_start)
observe_start = source.index('                if (wake_poll.queued_retry_id) {')
observe_end = source.index('            } catch', observe_start)
retire_start = source.index('        if (previous_retry_id && !wake_poll.queued_retry_id) {')
retire_end = source.index('        // ── Active-window gate', retire_start)
parts += [
    "void run_charge_schedule(BackgroundPollFixture* self, tk::WakePollState& wake_poll, "
    "tk::ChargePausePollState& charge_pause, tk::WakeSample sample, uint32_t now_s) {\n"
    "const bool paired = true, window = false; uint32_t now_ticks = 0, last_poll_ticks = 0;\n"
    + source[schedule_start:schedule_end] + "}\n",
    "void retire_charge_retry(BackgroundPollFixture* self, tk::WakePollState& wake_poll, uint32_t previous_retry_id) {\n"
    + source[retire_start:retire_end] + "}\n",
    "void observe_charge_runner(BackgroundPollFixture* self, tk::WakePollState& wake_poll) {\n"
    + source[observe_start:observe_end] + "}\n",
]
pathlib.Path(sys.argv[1]).write_text('\n\n'.join(parts) + '\n')
