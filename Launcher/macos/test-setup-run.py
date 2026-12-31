#!/usr/bin/env python3
"""Synthetic lifecycle checks: python3 Launcher/macos/test-setup-run.py (macOS or Linux)."""
import io
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tarfile
import tempfile
import time
import unittest


HERE = Path(__file__).resolve().parent
BASH = shutil.which('bash')
STUB = r'''#!/bin/bash
set -eu
cd "$(dirname "$0")"
printf '%s\0' "$@" > "$CASE/argv"
printf '%s\n' "$$" > "$CASE/pid"
workspace="$HOME/Library/Application Support/WiiCompiled/BuildWorkspace"
mkdir -p "$workspace"
echo active > "$workspace/active"
trap 'echo cancelled > "$CASE/cancelled"' HUP INT TERM
if [[ ${ORPHAN:-0} == 1 ]]; then
    bash -c 'touch "$CASE/child"; while [[ ! -f "$CASE/release" ]]; do sleep .05; done' &
fi
touch "$CASE/ready"
while [[ ! -f "$CASE/release" ]]; do sleep .05; done
[[ -f tool-marker && -f "$workspace/active" ]]
exit "${RESULT:-0}"
'''


class ThreadProbe(unittest.TestCase):
    def test_setup_shows_both_compiler_errors_without_build_commands(self):
        probe = HERE.parents[1] / 'runtime/cmake/MacOSThreads.cmake'
        with tempfile.TemporaryDirectory(prefix='macos threads ') as tmp:
            root = Path(tmp)
            (root / 'CMakeLists.txt').write_text(r'''
cmake_minimum_required(VERSION 3.25)
project(ThreadProbe LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DPRIVATE_BUILD_FLAG -I\"${CMAKE_CURRENT_SOURCE_DIR}\"")
include("${PROBE}")
''')
            (root / 'thread').write_text('''
#if __cplusplus < 202002L
#error wrong_standard
#elif defined(_LIBCPP_ENABLE_EXPERIMENTAL)
#error experimental_probe_failed
#else
#error standard_probe_failed
#endif
''')
            (root / 'stop_token').touch()
            result = subprocess.run(
                ['cmake', '-G', 'Ninja', '-S', tmp, '-B', str(root / 'build'), f'-DPROBE={probe.as_posix()}'],
                env=dict(os.environ, CXX=os.environ.get('CXX', 'clang++')), capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('standard_probe_failed', result.stderr)
            self.assertIn('experimental_probe_failed', result.stderr)
            self.assertNotIn('PRIVATE_BUILD_FLAG', result.stderr)


@unittest.skipUnless(BASH and Path('/usr/bin/perl').exists(), 'requires Unix bash and Perl')
class Lifecycle(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='setup lifecycle ')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.home = self.root / 'home'
        self.home.mkdir()
        self.support = self.home / 'Library/Application Support/WiiCompiled'
        self.cache = self.support / 'FrontendSetup'
        self.env = dict(os.environ, HOME=str(self.home))
        self.processes = []
        self.addCleanup(self.stop_processes)
        self.a = self.bundle('1.0')
        self.b = self.bundle('2.0')

    def stop_processes(self):
        for process in self.processes:
            try:
                process.communicate(timeout=.1)
                continue
            except subprocess.TimeoutExpired:
                pass
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.communicate(timeout=10)

    def bundle(self, version, corrupt=False):
        path = self.root / (version + '.run')
        header = (HERE / 'setup-run-header.sh').read_text().replace('@VERSION@', version)
        payload = io.BytesIO()
        with tarfile.open(fileobj=payload, mode='w:gz') as archive:
            for name, data in [('wiicompiled-setup', '#!/bin/bash\nexec bash "$(dirname "$0")/worker" "$@"\n'),
                               ('worker', STUB), ('tool-marker', version)]:
                entry = tarfile.TarInfo(name)
                data = data.encode()
                entry.size = len(data)
                entry.mode = 0o755
                archive.addfile(entry, io.BytesIO(data))
        path.write_bytes(header.encode() + (b'broken payload' if corrupt else payload.getvalue()))
        return path

    def case(self, name):
        path = self.root / name
        path.mkdir()
        return path

    def start(self, script, args, case, **extra):
        env = dict(self.env, CASE=str(case), **extra)
        process = subprocess.Popen([BASH, str(script), *args], env=env,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   start_new_session=True)
        self.processes.append(process)
        return process

    def ready(self, case, name='ready', process=None):
        deadline = time.monotonic() + 10
        while not (case / name).exists():
            if process is not None and process.poll() is not None:
                _, stderr = process.communicate(timeout=10)
                self.fail(f'parent exited with {process.returncode}: {stderr.decode(errors="replace")}')
            if time.monotonic() >= deadline:
                self.fail('timed out waiting for ' + str(case / name))
            time.sleep(.02)

    def finish(self, process, code=0):
        stdout, stderr = process.communicate(timeout=10)
        self.assertEqual(process.returncode, code, stderr.decode(errors='replace'))
        return stdout, stderr

    def busy(self, script, args=('uninstall',)):
        case = self.case('busy-' + str(len(self.processes)))
        stdout, stderr = self.finish(self.start(script, list(args), case), 75)
        self.assertEqual(stdout, b'')
        self.assertIn(b'another setup or game is running', stderr)

    def release(self, case, process, code=0):
        (case / 'release').touch()
        return self.finish(process, code)

    def test_same_and_different_versions_and_operations(self):
        for command in ['install', 'launch-base', 'launch-retro', 'uninstall']:
            with self.subTest(command=command):
                case = self.case(command)
                args = [command, '--progress-json', 'spaces and $literal', '', '--dash']
                process = self.start(self.a, args, case, RESULT='23')
                self.ready(case)
                for contender in [self.a, self.b]:
                    for other in ['install', 'launch-base', 'uninstall']:
                        self.busy(contender, [other])
                self.busy(HERE / 'setup.command', ['--game', 'unused'])
                self.assertEqual((case / 'argv').read_bytes(), b'\0'.join(x.encode() for x in args) + b'\0')
                self.assertTrue((self.cache / '1.0/tool-marker').exists())
                self.assertFalse((self.cache / '2.0').exists())
                self.release(case, process, 23)

    def test_busy_install_reports_terminal_error(self):
        case = self.case('active')
        process = self.start(self.a, ['install'], case)
        self.ready(case)
        output, _ = self.finish(self.start(self.b, ['install', '--progress-json'], self.case('blocked')), 75)
        event = json.loads(output)
        self.assertEqual(event['type'], 'result')
        self.assertFalse(event['success'])
        self.assertIn('running', event['error'])
        self.release(case, process)

    def test_simultaneous_first_runs(self):
        case1, case2 = self.case('first'), self.case('second')
        processes = [(self.start(self.a, ['install'], case1), case1),
                     (self.start(self.b, ['install'], case2), case2)]
        deadline = time.monotonic() + 10
        while not any((case / 'ready').exists() for _, case in processes):
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.02)
        winner, active = next((p, c) for p, c in processes if (c / 'ready').exists())
        loser = next(p for p, _ in processes if p is not winner)
        self.finish(loser, 75)
        self.release(active, winner)

    def test_version_is_fast_even_when_locked(self):
        case = self.case('active')
        process = self.start(self.a, ['launch-base'], case)
        self.ready(case)
        stdout, stderr = self.finish(self.start(self.b, ['--version'], self.case('version')))
        self.assertEqual((stdout, stderr), (b'2.0\n', b''))
        self.assertFalse((self.cache / '2.0').exists())
        self.release(case, process)
        shutil.rmtree(self.support)
        self.finish(self.start(self.a, ['--version'], self.case('fresh-version')))
        self.assertFalse(self.support.exists())

    def test_stale_cache_cleanup_and_cached_rerun(self):
        for script in [self.a, self.b, self.a]:
            case = self.case('rerun-' + str(len(self.processes)))
            process = self.start(script, ['install'], case)
            self.ready(case)
            self.release(case, process)
            versions = [p.name for p in self.cache.iterdir()]
            self.assertEqual(versions, [script.stem])
        (self.cache / '.unpack.abandoned').mkdir()
        case = self.case('cached')
        process = self.start(self.a, ['uninstall'], case)
        self.ready(case)
        self.assertFalse((self.cache / '.unpack.abandoned').exists())
        self.release(case, process)

    def test_legacy_setup_cache_survives(self):
        legacy = self.support / 'Setup'
        for name in ['0.9.5', '.unpack.legacy']:
            (legacy / name).mkdir(parents=True)
            (legacy / name / 'active').touch()
        case = self.case('upgrade')
        process = self.start(self.b, ['install'], case)
        self.ready(case)
        self.release(case, process)
        self.assertTrue((legacy / '0.9.5/active').exists())
        self.assertTrue((legacy / '.unpack.legacy/active').exists())

    def test_failed_unpack_can_retry(self):
        (self.cache / '.unpack.abandoned').mkdir(parents=True)
        broken = self.bundle('3.0', corrupt=True)
        stdout, stderr = self.finish(self.start(broken, ['install'], self.case('broken')), 1)
        self.assertEqual(stdout, b'')
        self.assertIn(b'could not unpack', stderr)
        self.assertEqual(list(self.cache.iterdir()), [])
        fixed = self.bundle('3.0')
        case = self.case('fixed')
        process = self.start(fixed, ['install'], case)
        self.ready(case)
        self.release(case, process)

    def test_signal_during_unpack(self):
        case = self.case('unpacking')
        tools = self.root / 'unpack-tools'
        tools.mkdir()
        tail = tools / 'tail'
        tail.write_text('#!/bin/bash\ntouch "$CASE/ready"\nwhile [[ ! -f "$CASE/release" ]]; do sleep .05; done\nexec "$REAL_TAIL" "$@"\n')
        tail.chmod(0o755)
        process = self.start(self.a, ['install'], case,
                             PATH=str(tools) + os.pathsep + os.environ['PATH'],
                             REAL_TAIL=shutil.which('tail'))
        self.ready(case)
        self.busy(self.b)
        process.terminate()
        self.busy(self.b)
        self.release(case, process, 143)
        self.assertEqual(list(self.cache.iterdir()), [])
        case = self.case('retry-after-signal')
        process = self.start(self.a, ['install'], case)
        self.ready(case)
        self.release(case, process)

    def test_cancel_holds_lock_until_cleanup_finishes(self):
        for sig in [signal.SIGHUP, signal.SIGINT, signal.SIGTERM]:
            case = self.case('signal-' + str(sig))
            process = self.start(self.a, ['install'], case)
            self.ready(case)
            process.send_signal(sig)
            self.ready(case, 'cancelled')
            self.busy(self.b)
            self.release(case, process)
        case = self.case('after-cancel')
        process = self.start(self.b, ['install'], case)
        self.ready(case)
        self.release(case, process)

    def test_inherited_lock_survives_killed_parent(self):
        case = self.case('orphan')
        process = self.start(self.a, ['launch-base'], case, ORPHAN='1')
        self.ready(case, 'child')
        process.kill()
        process.wait(timeout=10)
        self.busy(self.b)
        (case / 'release').touch()
        process.communicate(timeout=10)
        case = self.case('after-orphan')
        process = self.start(self.b, ['install'], case)
        self.ready(case)
        self.release(case, process)

    def test_same_version_repairs_missing_source_without_touching_assets(self):
        package = self.root / 'package'
        workspace = self.root / 'build workspace'
        for directory in (package, workspace):
            (directory / 'projects/mkwii').mkdir(parents=True)
            (directory / 'projects/mkwii/recomp.yml').write_text('project')
            (directory / '.bundle-version').write_text('1.0')
        (package / 'Launcher').mkdir()
        shutil.copy(HERE.parent / 'build-cache.sh', package / 'Launcher/build-cache.sh')
        (package / 'runtime').mkdir()
        (package / 'runtime/CMakeLists.txt').write_text('runtime')
        (workspace / 'Assets').mkdir()
        (workspace / 'Assets/disc').write_text('user disc')
        project = workspace / 'projects/mkwii/recomp.yml'
        timestamp = project.stat().st_mtime_ns
        subprocess.run([BASH, str(HERE / 'sync-workspace.command'), str(package), str(workspace)], check=True)
        self.assertEqual((workspace / 'runtime/CMakeLists.txt').read_text(), 'runtime')
        self.assertEqual((workspace / 'Assets/disc').read_text(), 'user disc')
        self.assertEqual(project.stat().st_mtime_ns, timestamp)

    def test_extraction_child_shares_lease_and_parent_keeps_it(self):
        case = self.case('standalone-lease')
        assets = self.root / 'assets'
        game = case / 'image'
        game.touch()
        nodtool = case / 'nodtool'
        nodtool.write_text('#!/bin/sh\nexit 1\n')
        nodtool.chmod(0o755)
        extract = [str(HERE / 'extract-disc.command'), '--game', str(game),
                   '--assets-dir', str(assets), '--nodtool', str(nodtool)]
        parent = case / 'parent.sh'
        parent.write_text('''set -eu
source "$1"
exec 8>>"$CASE/unrelated"
mkw_lock_disc_assets "$2"
shift 2
if bash "$@" 2>"$CASE/child.log"; then exit 1; fi
grep -q 'nodtool could not read' "$CASE/child.log" || { cat "$CASE/child.log" >&2; exit 1; }
touch "$CASE/ready"
while [[ ! -f "$CASE/release" ]]; do sleep .05; done
''')
        process = self.start(parent, [str(HERE.parent / 'build-cache.sh'), str(assets), *extract], case)
        self.ready(case, process=process)
        contender = subprocess.run([BASH, *extract], capture_output=True, timeout=10)
        self.assertNotEqual(contender.returncode, 0)
        self.assertIn(b'Disc assets are in use', contender.stderr)
        self.release(case, process)
        retry = subprocess.run([BASH, *extract], capture_output=True, timeout=10)
        self.assertIn(b'nodtool could not read', retry.stderr)

    def test_standalone_owns_same_lock(self):
        case = self.case('standalone')
        tools = self.root / 'tools'
        tools.mkdir()
        uname = tools / 'uname'
        uname.write_text('#!/bin/bash\ntouch "$CASE/ready"\nwhile [[ ! -f "$CASE/release" ]]; do sleep .05; done\necho unsupported\n')
        uname.chmod(0o755)
        process = self.start(HERE / 'setup.command', ['--game', 'unused'], case,
                             PATH=str(tools) + os.pathsep + os.environ['PATH'])
        self.ready(case)
        self.busy(self.a, ['install'])
        self.assertFalse(self.cache.exists())
        self.release(case, process, 1)
        case = self.case('after-standalone')
        process = self.start(self.a, ['install'], case)
        self.ready(case)
        self.release(case, process)


if __name__ == '__main__':
    unittest.main()
