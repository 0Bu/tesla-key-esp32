#!/usr/bin/env python3
"""Execute the shipped IDF wrapper against a passive Docker CLI, without any daemon access."""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]


def main():
    with tempfile.TemporaryDirectory(prefix='tesla-idf-wrapper-') as temporary:
        workspace = pathlib.Path(temporary).resolve()
        template = workspace / 'git-template'
        template.mkdir()
        archive, primary = workspace / 'archive', workspace / 'primary'
        linked = primary / 'linked-checkout'
        runtime = ('scripts/idf-docker.sh', 'scripts/idf-version.sh',
                   'scripts/check-idf-container-mounts.py', 'esp-idf-toolchain.txt')
        for root in (archive, primary):
            for name in runtime:
                destination = root / name
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(ROOT / name, destination)
        git = ['git', '-c', 'core.hooksPath=/dev/null', '-c', 'commit.gpgsign=false', '-c', 'user.name=Fixture',
               '-c', 'user.email=fixture@example.invalid']
        subprocess.run([*git, 'init', '-q', '--template=' + str(template), str(primary)], check=True, capture_output=True)
        subprocess.run([*git, '-C', str(primary), 'commit', '-q', '--allow-empty', '-m', 'fixture'],
                       check=True, capture_output=True)
        subprocess.run([*git, '-C', str(primary), 'worktree', 'add', '-q', '--detach', str(linked), 'HEAD'],
                       check=True, capture_output=True)
        for name in runtime:
            destination = linked / name
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, destination)
        binary = workspace / 'fake-bin'
        binary.mkdir()
        docker = binary / 'docker'
        docker.write_text('''#!/usr/bin/env python3
import json,os,pathlib,sys
args=sys.argv[1:]
with pathlib.Path(os.environ['FIXTURE_DOCKER_LOG']).open('a') as log:
 log.write(json.dumps(args)+'\\n')
state_path=os.environ.get('FIXTURE_VOLUME_STATE')
state=pathlib.Path(state_path) if state_path else None
if args[:2]==['volume','inspect']:sys.exit(0 if state and state.exists() else 1)
if args[:2]==['volume','create']:
 if state and not state.exists():state.write_text('unprepared')
 sys.exit(0)
if args and args[0]=='inspect':
 print('false');sys.exit(0)
if args and args[0]=='run' and '--entrypoint' in args:
 code=int(os.environ.get('FIXTURE_HELPER_EXIT','0'))
 if state:state.write_text('unprepared' if code else 'writable')
 sys.exit(code)
if state and args and args[0]=='run' and any(a.endswith(':/build_cache') for a in args):
 sys.exit(0 if state.is_file() and state.read_text()=='writable' else 13)
if args and args[0] in ('run','exec','rm'):sys.exit(0)
sys.exit(87)
''')
        docker.chmod(0o700)
        image = 'ghcr.io/0bu/idf:' + (ROOT / 'esp-idf-toolchain.txt').read_text().strip()
        common = primary / '.git'
        layouts = (('archive', archive, None),
                   ('primary', primary, str(common) + ':/project/.git:ro'),
                   ('linked', linked, str(common) + ':' + str(common) + ':ro'))
        for layout, root, metadata_mount in layouts:
            for mode, helper_exit in (('ordinary', 0), ('fast', 0), ('daemon', 0), ('fast', 37), ('daemon', 37)):
                log = workspace / 'calls.jsonl'
                log.unlink(missing_ok=True)
                env = os.environ.copy()
                for key in list(env):
                    if key.startswith(('IDF_', 'CCACHE_', 'NINJA_')):
                        env.pop(key)
                env.update(PATH=str(binary)+os.pathsep+env['PATH'], FIXTURE_DOCKER_LOG=str(log),
                           FIXTURE_HELPER_EXIT=str(helper_exit))
                if mode == 'fast':env['IDF_FAST_BUILD'] = '1'
                args = ['daemon', 'start'] if mode == 'daemon' else ['true']
                result = subprocess.run(['bash', str(root / 'scripts/idf-docker.sh'), *args],
                                        cwd=root, env=env, text=True, capture_output=True, timeout=15)
                calls = [json.loads(line) for line in log.read_text().splitlines()]
                runs = [args for args in calls if args[0] == 'run']
                expected = helper_exit if helper_exit else 0
                assert result.returncode == expected, (layout, mode, helper_exit, result.returncode, result.stderr)
                assert runs, (layout, mode, 'no command exercised')
                for args in runs:
                    assert args.count('--init') == 1, args
                    assert args[args.index('--cpus')+1] == '1.5', args
                    assert args[args.index('--memory')+1] == '1800m', args
                    assert image in args, args
                    if '--entrypoint' not in args:
                        mounts = [args[i+1] for i, value in enumerate(args[:-1]) if value == '-v']
                        assert str(root) + ':/project' in mounts, mounts
                        if metadata_mount:
                            assert metadata_mount in mounts, (layout, mounts)
                        else:
                            assert not any(value.endswith(':/project/.git:ro') for value in mounts), mounts
                        assert str(primary) + ':' + str(primary) not in mounts, mounts
                helpers = [args for args in runs if '--entrypoint' in args]
                assert len(helpers) == int(mode != 'ordinary'), (layout, mode, helpers)
                if helpers:
                    assert helpers[0][helpers[0].index('--entrypoint')+1] == '/bin/chmod'
                if helper_exit:
                    assert runs == helpers, ('helper failure must stop before build/daemon', runs)
                    assert not any(args[0] == 'exec' for args in calls)
                else:
                    assert len(runs) == (1 if mode == 'ordinary' else 2), runs
                print('PASS actual IDF wrapper:', layout, mode, 'helper exit', helper_exit)

        (archive / '.ccache').rmdir()
        env = dict(os.environ, PATH=str(binary) + os.pathsep + os.environ['PATH'],
                   IDF_FAST_BUILD='1', IDF_DOCKER_DAEMON='0', FIXTURE_DOCKER_LOG=str(log))
        for action in (['daemon'], ['daemon', 'status'], ['daemon', 'stop']):
            log.unlink(missing_ok=True)
            subprocess.run(['bash', str(archive / 'scripts/idf-docker.sh'), *action],
                           env=env, check=True, capture_output=True, timeout=15)
            calls = [json.loads(line) for line in log.read_text().splitlines()]
            assert [call[0] for call in calls] == ['rm' if action[-1] == 'stop' else 'inspect'], calls
            assert not (archive / '.ccache').exists()

        for action in (['true'], ['daemon', 'start']):
            state = workspace / 'volume-state'
            state.unlink(missing_ok=True)
            for helper_exit in (37, 0):
                result = subprocess.run(['bash', str(archive / 'scripts/idf-docker.sh'), *action],
                    env=dict(env, FIXTURE_HELPER_EXIT=str(helper_exit), FIXTURE_VOLUME_STATE=str(state)),
                    capture_output=True, timeout=15)
                assert result.returncode == helper_exit, (action, helper_exit, result.stderr)
                assert state.read_text() == ('unprepared' if helper_exit else 'writable')
        print('PASS actual IDF wrapper: status/stop skip setup and failed volume preparation is retried')

        # A Linux-style PATH without shasum must still isolate checkout volume names.
        # Only passive Docker is available here; the wrapper cannot reach a daemon.
        minimal = workspace / 'linux-bin'; minimal.mkdir()
        for name in ('bash', 'dirname', 'tr', 'cut', 'id', 'mkdir'):
            (minimal / name).symlink_to(shutil.which(name))
        (minimal / 'python3').symlink_to(sys.executable)
        (minimal / 'docker').symlink_to(docker)
        for algorithm in ('sha256sum', 'sha1sum'):
            hasher = minimal / algorithm
            hasher.write_text(f'#!{sys.executable}\nimport hashlib,sys\nprint(hashlib.{algorithm.removesuffix("sum")}(sys.stdin.buffer.read()).hexdigest()+"  -")\n')
            hasher.chmod(0o700)
            volumes = []
            for root in (archive, workspace / ('second-' + algorithm)):
                if root != archive:
                    for name in runtime:
                        destination = root / name; destination.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(ROOT / name, destination)
                log = workspace / 'fallback.jsonl'; log.unlink(missing_ok=True)
                env = dict(os.environ, PATH=str(minimal), FIXTURE_DOCKER_LOG=str(log), IDF_FAST_BUILD='1', IDF_DOCKER_DAEMON='0')
                result = subprocess.run([str(minimal / 'bash'), str(root / 'scripts/idf-docker.sh'), 'true'],
                    cwd=root, env=env, text=True, capture_output=True, timeout=15)
                assert result.returncode == 0, result.stderr
                calls = [json.loads(line) for line in log.read_text().splitlines()]
                helper = next(args for args in calls if '--entrypoint' in args)
                volume = helper[helper.index('-v') + 1].removesuffix(':/b')
                assert volume.startswith('idf-build-') and 'default' not in volume, volume
                volumes.append(volume)
            assert len(set(volumes)) == 2, volumes
            hasher.unlink()
        log.unlink(missing_ok=True)
        result = subprocess.run([str(minimal / 'bash'), str(archive / 'scripts/idf-docker.sh'), 'true'],
            cwd=archive, env=dict(env, FIXTURE_DOCKER_LOG=str(log)), text=True, capture_output=True, timeout=15)
        assert result.returncode != 0 and 'required for isolated build volumes' in result.stderr, result.stderr
        assert not log.exists(), 'missing hash tool must refuse before Docker'
        print('PASS actual IDF wrapper: Linux hash fallbacks isolate paths; missing digest refuses')

        # Execute the generated daemon shell with a snapshot from a previous invocation.
        old_env = workspace / 'esp_env.sh'
        old_env.write_text('export IDF_PY_BUILD_JOBS=99 CCACHE_DISABLE=1 CCACHE_MAXSIZE=9G\n')
        for overrides in ({}, {'IDF_PY_BUILD_JOBS': '3', 'CCACHE_DISABLE': '0'}):
            log.unlink(missing_ok=True)
            env = {k: v for k, v in os.environ.items() if not k.startswith(('IDF_', 'CCACHE_'))}
            env.update(overrides, PATH=str(binary) + os.pathsep + env['PATH'],
                       FIXTURE_DOCKER_LOG=str(log), IDF_DOCKER_DAEMON='1')
            subprocess.run(['bash', str(archive / 'scripts/idf-docker.sh'), 'env'],
                           env=env, check=True, capture_output=True, timeout=15)
            calls = [json.loads(line) for line in log.read_text().splitlines()]
            args = next(call for call in calls if call[0] == 'exec')
            shell = args[args.index('bash'):]
            shell[2] = shell[2].replace('/tmp/esp_env.sh', str(old_env))
            observed = subprocess.check_output(shell, text=True, env=env).splitlines()
            for key in ('IDF_PY_BUILD_JOBS', 'CCACHE_DISABLE'):
                assert [v for v in observed if v.startswith(key + '=')] == (
                    [key + '=' + overrides[key]] if key in overrides else [])
            assert 'CCACHE_MAXSIZE=2G' in observed

        # Exercise the actual fast-build sync command generated by scripts/idf-docker.sh.
        log.unlink(missing_ok=True)
        env = os.environ.copy()
        for key in list(env):
            if key.startswith(('IDF_', 'CCACHE_', 'NINJA_')):
                env.pop(key)
        env.update(PATH=str(binary) + os.pathsep + env['PATH'], FIXTURE_DOCKER_LOG=str(log),
                   IDF_FAST_BUILD='1', IDF_DOCKER_DAEMON='0')
        result = subprocess.run(['bash', str(archive / 'scripts/idf-docker.sh'), 'idf.py', 'build'],
                                cwd=archive, env=env, text=True, capture_output=True, timeout=15)
        assert result.returncode == 0, result.stderr
        calls = [json.loads(line) for line in log.read_text().splitlines()]
        run_args = [args for args in calls if args[0] == 'run' and '--entrypoint' not in args][-1]
        cmd_idx = run_args.index('bash')
        assert run_args[cmd_idx + 1] == '-c', run_args
        inner = run_args[cmd_idx + 2]
        assert '2>/dev/null || true' not in inner, inner
        sync_expr = inner.split('&& (', 1)[1].rsplit(')', 1)[0]

        sandbox = workspace / 'fast-sync'
        cache_dir = sandbox / 'build_cache'
        dest_dir = sandbox / 'project_build'
        local_sync = sync_expr.replace('/build_cache', str(cache_dir)).replace('/project/build', str(dest_dir))
        (cache_dir / 'bootloader').mkdir(parents=True)
        (cache_dir / 'partition_table').mkdir(parents=True)
        (dest_dir / 'bootloader').mkdir(parents=True)
        (dest_dir / 'partition_table').mkdir(parents=True)

        # 1. Stale bootloader in destination + missing new bootloader must fail loudly and remove stale file.
        (dest_dir / 'bootloader' / 'bootloader.bin').write_bytes(b'STALE_BOOTLOADER')
        (cache_dir / 'app.bin').write_bytes(b'NEW_APP')
        (cache_dir / 'app.elf').write_bytes(b'NEW_ELF')
        (cache_dir / 'project_description.json').write_text('{}')
        (cache_dir / 'partition_table' / 'partition-table.bin').write_bytes(b'NEW_PART')
        missing = subprocess.run(['bash', '-c', local_sync, '--', 'build'], text=True, capture_output=True, timeout=15)
        assert missing.returncode != 0 and 'missing expected build artifacts' in missing.stderr, (missing.returncode, missing.stderr)
        assert not (dest_dir / 'bootloader' / 'bootloader.bin').exists(), 'stale bootloader must be cleared'

        # 2. Complete build artifacts copy cleanly and pass.
        (cache_dir / 'bootloader' / 'bootloader.bin').write_bytes(b'NEW_BOOT')
        ok = subprocess.run(['bash', '-c', local_sync, '--', 'build'], text=True, capture_output=True, timeout=15)
        assert ok.returncode == 0, ok.stderr
        assert (dest_dir / 'bootloader' / 'bootloader.bin').read_bytes() == b'NEW_BOOT'
        assert (dest_dir / 'app.bin').read_bytes() == b'NEW_APP'
        assert (dest_dir / 'app.elf').read_bytes() == b'NEW_ELF'

        # 2b. ota_data_initial.bin without an app ELF must not pass build/app verification.
        (cache_dir / 'app.elf').unlink()
        (cache_dir / 'app.bin').unlink()
        (cache_dir / 'ota_data_initial.bin').write_bytes(b'OTA')
        missing_elf = subprocess.run(['bash', '-c', local_sync, '--', 'build'], text=True, capture_output=True, timeout=15)
        assert missing_elf.returncode != 0 and 'missing expected build artifacts' in missing_elf.stderr, (missing_elf.returncode, missing_elf.stderr)

        # 2c. ota_data_initial.bin WITH app ELF but missing matching app .bin must fail BOTH build and app!
        (cache_dir / 'tesla-key-esp32.elf').write_bytes(b'REAL_ELF')
        (cache_dir / 'project_description.json').write_text('{"app_bin":"tesla-key-esp32.bin","app_elf":"tesla-key-esp32.elf"}')
        for target_arg, expected_msg in (('build', 'missing expected build artifacts'), ('app', 'missing expected app artifacts')):
            missing_app_bin = subprocess.run(['bash', '-c', local_sync, '--', target_arg], text=True, capture_output=True, timeout=15)
            assert missing_app_bin.returncode != 0 and expected_msg in missing_app_bin.stderr, (target_arg, missing_app_bin.returncode, missing_app_bin.stderr)
        # Adding an unrelated pair when project_description names tesla-key-esp32.bin must still fail.
        (cache_dir / 'other.bin').write_bytes(b'OTHER')
        (cache_dir / 'other.elf').write_bytes(b'OTHER')
        wrong_pair = subprocess.run(['bash', '-c', local_sync, '--', 'app'], text=True, capture_output=True, timeout=15)
        assert wrong_pair.returncode != 0 and 'missing expected app artifacts' in wrong_pair.stderr, (wrong_pair.returncode, wrong_pair.stderr)
        (cache_dir / 'other.bin').unlink()
        (cache_dir / 'other.elf').unlink()
        # Adding the matching tesla-key-esp32.bin makes both build and app pass.
        (cache_dir / 'tesla-key-esp32.bin').write_bytes(b'REAL_APP')
        for target_arg in ('build', 'app'):
            ok_real = subprocess.run(['bash', '-c', local_sync, '--', target_arg], text=True, capture_output=True, timeout=15)
            assert ok_real.returncode == 0, (target_arg, ok_real.stderr)
        (cache_dir / 'tesla-key-esp32.bin').unlink()
        (cache_dir / 'tesla-key-esp32.elf').unlink()
        (cache_dir / 'project_description.json').write_text('{}')
        (cache_dir / 'app.bin').write_bytes(b'NEW_APP')
        (cache_dir / 'app.elf').write_bytes(b'NEW_ELF')

        # 3. Copy failure (unreadable source) fails loudly rather than silently succeeding.
        (cache_dir / 'bootloader' / 'bootloader.bin').chmod(0o000)
        try:
            copy_fail = subprocess.run(['bash', '-c', local_sync, '--', 'build'], text=True, capture_output=True, timeout=15)
            assert copy_fail.returncode != 0, 'unreadable artifact copy must fail loudly'
        finally:
            (cache_dir / 'bootloader' / 'bootloader.bin').chmod(0o644)

        # 4. Non-build subcommand (e.g. fullclean) clears stale synced outputs and succeeds.
        for path in list(cache_dir.rglob('*')):
            if path.is_file():
                path.unlink()
        clean = subprocess.run(['bash', '-c', local_sync, '--', 'fullclean'], text=True, capture_output=True, timeout=15)
        assert clean.returncode == 0, clean.stderr
        assert not (dest_dir / 'app.bin').exists() and not (dest_dir / 'bootloader' / 'bootloader.bin').exists()
        print('PASS actual IDF wrapper: fast-build sync clears stale artifacts and fails closed on missing/failed copies')
    return 0

if __name__ == '__main__':
    raise SystemExit(main())
