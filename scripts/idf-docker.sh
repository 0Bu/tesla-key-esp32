#!/usr/bin/env bash
# Run any command in the SAME ESP-IDF Docker image the CI uses — so local
# build/debug never drifts from CI. The tag and immutable manifest-list digest are read at runtime
# from esp-idf-toolchain.txt. When Renovate updates that contract, both paths move together.
#
# There is no local ESP-IDF install on this machine (removed on purpose) — this
# wrapper is the only build path. Flashing still happens on the HOST with
# `esptool` (Docker Desktop on macOS has no USB passthrough).
#
# Usage:
#   scripts/idf-docker.sh idf.py set-target esp32s3 build
#   scripts/idf-docker.sh idf.py menuconfig            # interactive (-it auto)
#   scripts/idf-docker.sh sh -c 'if [ -f sdkconfig ]; then idf.py build; \
#                                else idf.py set-target esp32s3 build; fi'
#
# Acceleration options:
#   IDF_FAST_BUILD=1 scripts/idf-docker.sh idf.py build
#   scripts/idf-docker.sh daemon start
#   scripts/idf-docker.sh daemon stop
#   scripts/idf-docker.sh daemon status
#   scripts/idf-docker.sh --self-test        # offline check of the daemon-reuse contract
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
image="$("$repo_root/scripts/idf-version.sh" --image)"
echo "idf-docker: using ${image} (from esp-idf-toolchain.txt)" >&2

# Interactive TTY only when actually attached, so `menuconfig` works from a
# terminal but piped/automated runs (e.g. `... | tail`) don't break.
tty_flags=()
if [ -t 0 ] && [ -t 1 ]; then tty_flags=(-it); fi

mount_flags=(-v "$repo_root":/project)
git_common_abs=""
if [ -e "$repo_root/.git" ] || [ -L "$repo_root/.git" ]; then
  git_common="$(git -C "$repo_root" rev-parse --git-common-dir 2>/dev/null)" || {
    echo "idf-docker: cannot inspect the checkout's Git metadata" >&2; exit 1;
  }
  [ -n "$git_common" ] || { echo "idf-docker: empty Git common directory" >&2; exit 1; }
  git_common_abs="$(cd "$repo_root" && cd "$git_common" && pwd -P)" || {
    echo "idf-docker: cannot resolve the Git common directory" >&2; exit 1;
  }
  case "$git_common_abs" in
    "$repo_root"/*) mount_flags+=(-v "$git_common_abs":"/project/${git_common_abs#"$repo_root"/}":ro) ;;
    *) mount_flags+=(-v "$git_common_abs":"$git_common_abs":ro) ;;
  esac
fi
# A source archive without a .git marker has no external metadata mount. Authoritative provenance
# still requires a real Git checkout in check-build-artifact-inventory.py.

if command -v shasum >/dev/null 2>&1; then
  repo_hash="$(printf '%s' "$repo_root" | shasum | cut -c1-8)"
elif command -v sha256sum >/dev/null 2>&1; then
  repo_hash="$(printf '%s' "$repo_root" | sha256sum | cut -c1-8)"
elif command -v sha1sum >/dev/null 2>&1; then
  repo_hash="$(printf '%s' "$repo_root" | sha1sum | cut -c1-8)"
else
  echo "idf-docker: shasum, sha256sum or sha1sum is required for isolated build volumes" >&2
  exit 1
fi
daemon_name="idf-daemon-${repo_hash}"
build_vol_name="idf-build-${repo_hash}"
mount_contract=(python3 "$repo_root/scripts/check-idf-container-mounts.py"
  --repo-root "$repo_root" --git-common "$git_common_abs" --build-volume "$build_vol_name")
mount_label="$("${mount_contract[@]}" --label)"

# The daemon name depends only on the checkout path, so a daemon created before esp-idf-toolchain.txt
# moved would keep serving builds from the PREVIOUS toolchain while this wrapper prints the new pin.
# A running daemon is therefore reusable only if it was created from exactly the current image
# reference (tag AND immutable digest) with the reviewed resource ceiling; anything else is recreated.
IDF_DAEMON_NANO_CPUS=1500000000       # --cpus 1.5
IDF_DAEMON_MEMORY_BYTES=1887436800    # --memory 1800m

daemon_matches_contract() {
  local daemon_image nano_cpus memory init_enabled daemon_mount_label daemon_mounts
  daemon_image="$(docker inspect -f '{{.Config.Image}}' "$daemon_name" 2>/dev/null)" || return 1
  nano_cpus="$(docker inspect -f '{{.HostConfig.NanoCpus}}' "$daemon_name" 2>/dev/null)" || return 1
  memory="$(docker inspect -f '{{.HostConfig.Memory}}' "$daemon_name" 2>/dev/null)" || return 1
  init_enabled="$(docker inspect -f '{{.HostConfig.Init}}' "$daemon_name" 2>/dev/null)" || return 1
  daemon_mount_label="$(docker inspect -f '{{index .Config.Labels "org.tesla-key.idf-mount-contract"}}' "$daemon_name" 2>/dev/null)" || return 1
  daemon_mounts="$(docker inspect -f '{{json .Mounts}}' "$daemon_name" 2>/dev/null)" || return 1
  [ "$daemon_image" = "$image" ] \
    && [ "$nano_cpus" = "$IDF_DAEMON_NANO_CPUS" ] \
    && [ "$memory" = "$IDF_DAEMON_MEMORY_BYTES" ] \
    && [ "$init_enabled" = true ] \
    && [ "$daemon_mount_label" = "$mount_label" ] \
    && printf '%s\n' "$daemon_mounts" | "${mount_contract[@]}" --inspect
}

idf_docker_self_test() {
  local fake_image="espressif/idf:v0.0@sha256:0000000000000000000000000000000000000000000000000000000000000000"
  local stale_image="espressif/idf:v0.0@sha256:1111111111111111111111111111111111111111111111111111111111111111"
  local fake_state
  image="$fake_image"
  daemon_name="idf-daemon-selftest"
  # Shadow the docker CLI with a deterministic inspect; nothing here can reach a real daemon.
  docker() {
    [ "$1" = inspect ] && [ "$2" = -f ] && [ "$4" = "$daemon_name" ] || return 1
    case "$fake_state:$3" in
      absent:*) return 1 ;;
      *:'{{.Config.Image}}') printf '%s\n' "${fake_image_value}" ;;
      *:'{{.HostConfig.NanoCpus}}') printf '%s\n' "${fake_cpus_value}" ;;
      *:'{{.HostConfig.Memory}}') printf '%s\n' "${fake_memory_value}" ;;
      *:'{{.HostConfig.Init}}') printf '%s\n' "$fake_init_value" ;;
      *:'{{index .Config.Labels "org.tesla-key.idf-mount-contract"}}') printf '%s\n' "$fake_mount_label" ;;
      *:'{{json .Mounts}}') printf '%s\n' "$fake_mounts" ;;
      *) return 1 ;;
    esac
  }
  local fake_image_value fake_cpus_value fake_memory_value fake_init_value=true
  local fake_mount_label="$mount_label" fake_mounts
  fake_mounts="$("${mount_contract[@]}" --expected)"
  expect() {
    local want="$1" label="$2" rc=0
    daemon_matches_contract || rc=$?
    if { [ "$want" = match ] && [ "$rc" -ne 0 ]; } || { [ "$want" = reject ] && [ "$rc" -eq 0 ]; }; then
      echo "idf-docker self-test FAIL: $label" >&2
      exit 1
    fi
  }
  fake_state=present
  fake_image_value="$fake_image"; fake_cpus_value="$IDF_DAEMON_NANO_CPUS"; fake_memory_value="$IDF_DAEMON_MEMORY_BYTES"
  expect match "a daemon created from the current pin with the reviewed limits must be reused"
  fake_image_value="$stale_image"
  expect reject "a daemon created from the previous toolchain digest must not be reused"
  fake_image_value="${fake_image%%@*}"
  expect reject "a tag-only daemon without the immutable digest must not be reused"
  fake_image_value="$fake_image"; fake_cpus_value=4000000000
  expect reject "a daemon with a raised CPU ceiling must not be reused"
  fake_cpus_value="$IDF_DAEMON_NANO_CPUS"; fake_memory_value=0
  expect reject "a daemon without the memory ceiling must not be reused"
  fake_memory_value="$IDF_DAEMON_MEMORY_BYTES"; fake_state=absent
  expect reject "a missing daemon must not count as matching"
  fake_state=present; fake_init_value=false
  expect reject "a daemon without an init reaper must not be reused"
  fake_init_value='<nil>'
  expect reject "a daemon with unknown init policy must not be reused"
  fake_init_value=true
  fake_state=present; fake_mount_label=""
  expect reject "a daemon without the mount contract label must not be reused"
  fake_mount_label=stale
  expect reject "a daemon with a stale mount contract label must not be reused"
  fake_mount_label="$mount_label"; fake_mounts='[]'
  expect reject "a correct label cannot authorize missing actual mounts"
  fake_mounts="$("${mount_contract[@]}" --expected | python3 -c 'import json,sys; m=json.load(sys.stdin); m.append({"Type":"bind","Source":"/primary","Destination":"/primary","RW":True}); print(json.dumps(m))')"
  expect reject "a correct label cannot authorize the old broad primary mount"
  fake_mounts="$("${mount_contract[@]}" --expected)"
  expect match "actual exact mounts and the current label must be reusable"
  "${mount_contract[@]}" --self-test
  python3 "$repo_root/test/test_idf_wrapper_runtime.py"
  echo "idf-docker self-test: PASS"
}

if [ "${1:-}" = "--self-test" ]; then
  idf_docker_self_test
  exit 0
fi

mkdir -p "$repo_root/.ccache"
mount_flags+=(-v "$repo_root/.ccache":/project/.ccache)

build_env=()
if [ -n "${IDF_PY_BUILD_JOBS:-}" ]; then
  build_env+=("IDF_PY_BUILD_JOBS=$IDF_PY_BUILD_JOBS")
fi
if [ -n "${CCACHE_DISABLE:-}" ]; then
  build_env+=("CCACHE_DISABLE=$CCACHE_DISABLE")
fi
extra_env=()
for setting in ${build_env[@]+"${build_env[@]}"}; do
  extra_env+=(-e "$setting")
done

# Authoritative gate builds (CI, reproducibility, firmware size) forbid caller-provided CCACHE_* variables
is_authoritative_gate=0
for arg in "$@"; do
  if [[ "$arg" == *"ci-build"* ]] || [[ "$arg" == *"check-reproducible"* ]] || [[ "$arg" == *"check-firmware-size"* ]] || [[ "$arg" == "scripts/build-config-repair.py" ]] || [[ "$arg" == "./scripts/build-config-repair.py" ]]; then
    is_authoritative_gate=1
    break
  fi
done

ccache_env=()
if [ "$is_authoritative_gate" -eq 0 ] && [ "${CCACHE_DISABLE:-0}" != "1" ]; then
  ccache_env=(
    -e IDF_CCACHE_ENABLE=1
    -e CCACHE_DIR=/project/.ccache
    -e CCACHE_BASEDIR=/project
    -e CCACHE_SLOPPINESS=time_macros
    -e CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-2G}"
  )
fi

# Fast-Build: mount a dedicated Docker volume at /build_cache to avoid macOS VirtioFS I/O latency.
vol_flags=()
if [ "${IDF_FAST_BUILD:-0}" = "1" ] || [ "${1:-}" = "daemon" ]; then
  if ! docker volume inspect "$build_vol_name" >/dev/null 2>&1; then
    docker volume create "$build_vol_name" >/dev/null
    # Use the pinned toolchain image and normal resource ceiling even for volume setup.
    # Refuse setup failure before a daemon or build can start.
    docker run --rm --init --cpus 1.5 --memory 1800m --user 0:0 --entrypoint /bin/chmod \
      -v "$build_vol_name":/b "$image" 777 /b >/dev/null
  fi
  vol_flags=(-v "$build_vol_name":/build_cache)
fi

# Daemon management commands:
#   scripts/idf-docker.sh daemon start
#   scripts/idf-docker.sh daemon stop
#   scripts/idf-docker.sh daemon status
if [ "${1:-}" = "daemon" ]; then
  subcmd="${2:-status}"
  case "$subcmd" in
    start)
      if docker inspect -f '{{.State.Running}}' "$daemon_name" 2>/dev/null | grep -q true; then
        if daemon_matches_contract; then
          echo "idf-docker: daemon is already running ($daemon_name)"
          exit 0
        fi
        echo "idf-docker: running daemon ($daemon_name) does not match the current toolchain pin or resource limits — recreating it" >&2
      fi
      docker rm -f "$daemon_name" >/dev/null 2>&1 || true
      echo "idf-docker: starting background daemon ($daemon_name)..."
      docker run -d --init --name "$daemon_name" \
        --cpus 1.5 --memory 1800m \
        --label "org.tesla-key.idf-mount-contract=$mount_label" \
        ${vol_flags[@]+"${vol_flags[@]}"} \
        "${mount_flags[@]}" -w /project \
        -u "$(id -u):$(id -g)" -e HOME=/tmp \
        -e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory -e GIT_CONFIG_VALUE_0='*' \
        -e IDF_CCACHE_ENABLE=1 \
        -e CCACHE_DIR=/project/.ccache \
        -e CCACHE_BASEDIR=/project \
        -e CCACHE_SLOPPINESS=time_macros \
        -e CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-2G}" \
        -e NINJA_STATUS="${NINJA_STATUS:-[%f/%t (%r running)] }" \
        ${extra_env[@]+"${extra_env[@]}"} \
        "$image" bash -c '. /opt/esp/idf/export.sh >/dev/null 2>&1 && export -p > /tmp/esp_env.sh.tmp && mv /tmp/esp_env.sh.tmp /tmp/esp_env.sh && sleep infinity' >/dev/null
      echo "idf-docker: daemon started. Future commands will use 'docker exec' with zero startup latency."
      exit 0
      ;;
    stop)
      if docker rm -f "$daemon_name" >/dev/null 2>&1; then
        echo "idf-docker: daemon stopped ($daemon_name)."
      else
        echo "idf-docker: daemon was not running."
      fi
      exit 0
      ;;
    status)
      st="$(docker inspect -f '{{.State.Status}}' "$daemon_name" 2>/dev/null || echo 'not running')"
      if [ "$st" = running ] && ! daemon_matches_contract; then
        st="running, STALE (differs from the current toolchain pin or resource limits; the next command recreates it)"
      fi
      echo "idf-docker: daemon ($daemon_name) status: $st"
      exit 0
      ;;
    *)
      echo "Usage: $0 daemon {start|stop|status}" >&2
      exit 1
      ;;
  esac
fi

# Determine if we should wrap with Fast-Build artifact sync
run_cmd=("$@")
if [ "${IDF_FAST_BUILD:-0}" = "1" ] && [ "${1:-}" = "idf.py" ]; then
  # Inject -B /build_cache if not explicitly provided
  has_b=0
  for arg in "$@"; do
    if [ "$arg" = "-B" ] || [[ "$arg" == -B* ]] || [[ "$arg" == --build-dir* ]]; then has_b=1; break; fi
  done
  if [ "$has_b" -eq 0 ]; then
    shift
    sync_script='set -euo pipefail; shopt -s nullglob; mkdir -p /project/build/bootloader /project/build/partition_table; for f in /project/build/*.bin /project/build/*flash* /project/build/*.elf /project/build/*.map /project/build/project_description.json /project/build/bootloader/*.bin /project/build/partition_table/*.bin; do if [ -f "$f" ] || [ -L "$f" ]; then rm -f "$f"; fi; done; for f in /build_cache/*.bin /build_cache/*flash* /build_cache/*.elf /build_cache/*.map /build_cache/project_description.json; do if [ -f "$f" ]; then cp -f "$f" /project/build/; fi; done; for f in /build_cache/bootloader/*.bin; do if [ -f "$f" ]; then cp -f "$f" /project/build/bootloader/; fi; done; for f in /build_cache/partition_table/*.bin; do if [ -f "$f" ]; then cp -f "$f" /project/build/partition_table/; fi; done; check_app() { [ -f /project/build/project_description.json ] || return 1; local elf found=0; for elf in /project/build/*.elf; do if [ -f "$elf" ] && [ -f "${elf%.elf}.bin" ]; then found=1; break; fi; done; [ "$found" -eq 1 ] || return 1; python3 -c '\''import json,os,sys; d=json.load(open(sys.argv[1])); [sys.exit(1) for k in ("app_bin","app_elf") if isinstance(d.get(k),str) and d[k] and not os.path.isfile(os.path.join(sys.argv[2], d[k]))]'\'' /project/build/project_description.json /project/build; }; for a in "$@"; do case "$a" in build|all) [ -f /project/build/bootloader/bootloader.bin ] && [ -f /project/build/partition_table/partition-table.bin ] && check_app || { echo "idf-docker: fast-build sync missing expected build artifacts" >&2; exit 1; } ;; app) check_app || { echo "idf-docker: fast-build sync missing expected app artifacts" >&2; exit 1; } ;; bootloader) [ -f /project/build/bootloader/bootloader.bin ] || { echo "idf-docker: fast-build sync missing bootloader.bin" >&2; exit 1; } ;; partition-table) [ -f /project/build/partition_table/partition-table.bin ] || { echo "idf-docker: fast-build sync missing partition-table.bin" >&2; exit 1; } ;; esac; done'
    run_cmd=(bash -c "idf.py -B /build_cache \"\$@\" && ($sync_script)" -- "$@")
  fi
fi

# Check if daemon is active or requested (authoritative gate builds always use an ephemeral container)
is_daemon_running="$(docker inspect -f '{{.State.Running}}' "$daemon_name" 2>/dev/null || echo false)"
if [ "$is_authoritative_gate" -eq 0 ] && [ "$is_daemon_running" = "true" ] && ! daemon_matches_contract; then
  # Never run a build on a daemon from another toolchain pin. Drop it; with IDF_DOCKER_DAEMON=1 the
  # block below starts a fresh one, otherwise this command runs in an ordinary ephemeral container.
  echo "idf-docker: daemon ($daemon_name) does not match the current toolchain pin or resource limits — recreating it" >&2
  docker rm -f "$daemon_name" >/dev/null 2>&1 || true
  is_daemon_running=false
fi
if [ "$is_authoritative_gate" -eq 0 ] && ([ "${IDF_DOCKER_DAEMON:-0}" = "1" ] || [ "$is_daemon_running" = "true" ]); then
  if [ "$is_daemon_running" != "true" ]; then
    echo "idf-docker: auto-starting daemon ($daemon_name)..." >&2
    "$0" daemon start >&2
  fi
  # Source the cached IDF toolchain first. Apply only this invocation's build options
  # afterwards, including removal of overrides inherited from an older daemon.
  exec docker exec ${tty_flags[@]+"${tty_flags[@]}"} "$daemon_name" \
    bash -c 'if [ -f /tmp/esp_env.sh ]; then . /tmp/esp_env.sh; else . /opt/esp/idf/export.sh >/dev/null 2>&1; fi; exec "$@"' -- \
    env -u IDF_PY_BUILD_JOBS -u CCACHE_DISABLE ${build_env[@]+"${build_env[@]}"} \
    "CCACHE_MAXSIZE=${CCACHE_MAXSIZE:-2G}" "NINJA_STATUS=${NINJA_STATUS:-[%f/%t (%r running)] }" "${run_cmd[@]}"
fi

# Hard limits keep a local ESP-IDF build from starving co-resident services. They are explicit
# here rather than inherited from a Docker daemon/shim default, so standard Docker and the k3s
# shim enforce the same ceiling. The complete S3 build is proven below both limits.
#
# -u maps to the host user so build/ artifacts aren't root-owned; HOME=/tmp gives that non-root
# user a writable home; GIT_CONFIG safe.directory='*' avoids git "dubious ownership" on the
# mounted repo and on /opt/esp/idf.
# A real PID-1 reaper is required: killed query descendants must disappear, not remain zombies.
exec docker run --rm --init --cpus 1.5 --memory 1800m ${tty_flags[@]+"${tty_flags[@]}"} \
  ${vol_flags[@]+"${vol_flags[@]}"} \
  "${mount_flags[@]}" -w /project \
  -u "$(id -u):$(id -g)" -e HOME=/tmp \
  -e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory -e GIT_CONFIG_VALUE_0='*' \
  -e NINJA_STATUS="${NINJA_STATUS:-[%f/%t (%r running)] }" \
  ${ccache_env[@]+"${ccache_env[@]}"} \
  ${extra_env[@]+"${extra_env[@]}"} \
  "$image" "${run_cmd[@]}"
