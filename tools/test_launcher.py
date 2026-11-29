#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Launcher ownership checks without firmware or a running emulator."""
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch, Mock
from zipfile import ZipFile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import start
import bench_process
from app.bench import request
from tools import storage


class BenchOwnership(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.run = Path(self.folder.name)
        (self.run / 'deckbench-owned.json').write_text(json.dumps({'pid': 1234, 'start': 'original'}))

    def command(self):
        return b'python3\0-m\0deckbench\0--ready-file\0' + bytes(str(self.run / 'deckbench-ready.json'), 'utf-8') + b'\0'

    def test_storage_path_is_one_literal_shell_argument(self):
        import shlex
        path = "/tmp/DJ's set $1"
        with patch.dict(os.environ, DJS_EMMC=path):
            emu = start.Emulator(None, 7310)
        self.assertIn("DJS_EMMC=" + path, shlex.split(emu.env))

    def test_windows_tools_resolve_paths_in_the_same_login_shell(self):
        linux = "/home/test/My DJ's data"
        windows = r'\\wsl.localhost\Test Linux\home\test'
        with (patch.object(storage, 'WINDOWS', True),
              patch.object(start, 'WINDOWS', True),
              patch.dict(os.environ, DJS_HOME=linux, DJS_WSL_DISTRO='Test Linux', DJS_SLOT=''),
              patch.object(storage.subprocess, 'check_output', return_value=(windows + '\n').encode()) as shell):
            self.assertEqual(storage.unit_home(), windows)
            emu = start.Emulator('Test Linux', 7310)
            self.assertEqual(shell.call_args.args[0], emu.shell_command())
            self.assertEqual(emu.shell_command()[-3:], ['bash', '-l', '-s'])
            self.assertTrue(shell.call_args.kwargs['input'].endswith(b'wslpath -w "$DJS"\n'))
            self.assertIn(storage.windows_home_override(), emu.prelude)
            self.assertIn(storage.windows_home_override().encode(), shell.call_args.kwargs['input'])
            with patch.dict(os.environ, DJS_HOME=r'C:\data'):
                with self.assertRaisesRegex(ValueError, 'absolute Linux path'):
                    storage.unit_home()
                with self.assertRaisesRegex(ValueError, 'absolute Linux path'):
                    start.Emulator('Test Linux', 7310)

    def test_two_slots_use_distinct_bench_ports(self):
        with patch.dict(os.environ, DJS_SLOT="98"):
            first = start.Emulator(None, 7408)
        with patch.dict(os.environ, DJS_SLOT="99"):
            second = start.Emulator(None, 7409)
        self.assertNotEqual(first.feed, second.feed)
        self.assertNotEqual(first.audio_port, second.audio_port)

    @unittest.skipUnless(os.name == 'posix', 'needs Bash')
    def test_launcher_uses_the_same_unit_paths_as_setup(self):
        with patch.dict(os.environ, {'HOME': str(self.run), 'DJS_HOME': '', 'DJS_SLOT': '',
                                     'XDG_DATA_HOME': str(self.run / 'data')}):
            root = self.run / 'data/djs1000-emulator'
            emu = start.Emulator(None, 7310, unit='sp16')
            self.assertEqual(emu.sh('echo "$DJS_HOME"')[1], str(root / 'sp16'))
            legacy = self.run / 'sp16'
            legacy.mkdir()
            (legacy / '.djs1000-emu').touch()
            self.assertEqual(emu.sh('echo "$DJS_HOME"')[1], str(legacy))
            self.assertIn('--data "$DJS_STORAGE/deckbench"', emu.bench_script())
            (self.run / 'sp16-s7').mkdir()
            (self.run / 'sp16-s7/.slot-copying').touch()
            with patch.dict(os.environ, {'DJS_SLOT': '7'}):
                slot = start.Emulator(None, 7310, unit='sp16')
                self.assertEqual(slot.sh('echo "$DJS_HOME"')[1], str(self.run / 'sp16-s7'))
            with patch.dict(os.environ, {'DJS_HOME': str(self.run / 'custom')}):
                self.assertEqual(emu.sh('echo "$DJS_HOME"')[1], str(self.run / 'custom'))

    def test_managed_install_updates_and_keeps_last_working_release(self):
        def release_data(tag, commit):
            archive = io.BytesIO()
            with ZipFile(archive, 'w') as release:
                release.writestr(f'deckbench-{commit}/deckbench/cli.py', '')
            return [json.dumps({'tag_name': tag}), json.dumps({'sha': commit}), archive.getvalue()]

        first, second, broken = 'a' * 40, 'b' * 40, 'c' * 40
        args = (self.run, self.run / 'run', 7320, None, None)
        with (patch.object(bench_process, 'download') as download,
              patch.object(bench_process, 'ensure', return_value=bench_process.PAGE) as launch,
              patch.object(bench_process, 'owned', return_value=None),
              patch.object(sys, 'stderr', io.StringIO())):
            with self.assertRaisesRegex(RuntimeError, 'optional'):
                bench_process.ensure_managed(*args, install=False)
            download.assert_not_called()
            download.side_effect = release_data('v1.0.0', first)
            self.assertEqual(bench_process.ensure_managed(*args, install=True), bench_process.PAGE)
            self.assertEqual(bench_process.cached_repo(self.run).name, f'deckbench-{first}')
            self.assertTrue(download.call_args.args[0].endswith('/zip/' + first))

            download.side_effect = release_data('v1.1.0', second)
            bench_process.ensure_managed(*args, install=False)
            cached = bench_process.cached_repo(self.run)
            self.assertEqual(cached.name, f'deckbench-{second}')

            download.reset_mock()
            bench_process.ensure_managed(*args, install=False, cached_only=True)
            download.assert_not_called()
            self.assertEqual(launch.call_args.args[0], cached)

            download.side_effect = OSError('offline')
            bench_process.ensure_managed(*args, install=False)
            self.assertEqual(launch.call_args.args[0], cached)

            download.side_effect = release_data('v1.2.0', broken)
            launch.side_effect = [RuntimeError('did not start'), bench_process.PAGE]
            bench_process.ensure_managed(*args, install=False)
            self.assertEqual(launch.call_args.args[0], cached)
            self.assertEqual(bench_process.cached_repo(self.run), cached)

    def test_recycled_pid_is_not_owned(self):
        with patch.object(bench_process, 'identity', return_value='another'), patch.object(Path, 'read_bytes', return_value=self.command()):
            self.assertIsNone(bench_process.owned(self.run))

    def test_matching_pid_with_another_command_is_not_owned(self):
        with patch.object(bench_process, 'identity', return_value='original'), patch.object(Path, 'read_bytes', return_value=b'python3\0-m\0deckbench\0'):
            self.assertIsNone(bench_process.owned(self.run))

    def test_matching_identity_and_ready_path_are_owned(self):
        with patch.object(bench_process, 'identity', return_value='original'), patch.object(Path, 'read_bytes', return_value=self.command()):
            self.assertEqual(bench_process.owned(self.run), 1234)

    def test_stop_does_not_signal_an_unowned_bench(self):
        with patch.object(bench_process, 'owned', return_value=None), patch.object(bench_process.os, 'kill') as kill:
            bench_process.stop(self.run)
            kill.assert_not_called()

    def test_failed_start_does_not_adopt_or_kill_an_external_bench(self):
        process = Mock(pid=4321)
        process.poll.return_value = 1
        with patch.object(bench_process, 'owned', return_value=None), patch.object(bench_process, 'identity', return_value=None), patch.object(bench_process.subprocess, 'Popen', return_value=process) as launch, patch.object(bench_process.os, 'kill') as kill:
            with self.assertRaisesRegex(RuntimeError, '--bench-url'):
                bench_process.ensure(self.run, self.run, 7320)
            kill.assert_not_called()
            self.assertIn('--ready-file', launch.call_args.args[0])

    def test_with_a_dj_adapter_the_bench_only_watches_it(self):
        ready = self.run / 'deckbench-ready.json'
        line = bench_process.command(7320, ready, {'address': '169.254.10.5', 'netmask': '255.255.0.0',
                                                   'broadcast': '169.254.255.255'})
        self.assertIn('--observe', line)
        self.assertEqual(line[line.index('--bind') + 1], '169.254.10.5')
        self.assertEqual(line[line.index('--broadcast') + 1], '169.254.255.255')
        self.assertNotIn('--numbers', line)
        self.assertIn('--numbers', bench_process.command(7320, ready))
        feed = bench_process.command(7320, ready, feed='127.0.0.1:7330')
        self.assertEqual(feed[feed.index('--feed') + 1], '127.0.0.1:7330')
        self.assertNotIn('--bind', feed)
        self.assertNotEqual(bench_process.mode_of(None, '127.0.0.1:7330'), bench_process.mode_of(None))

    def test_the_launcher_asks_for_a_watching_bench_on_another_address(self):
        emu = start.Emulator(None, 7310)
        emu._repo = '/tmp/emulator'
        emu.network = {'DJSDEV_INTERFACE': 'eth1', 'DJSDEV_ADDRESS': '169.254.10.5', 'DJSDEV_NETMASK': '255.255.0.0',
                       'DJSDEV_BROADCAST': '169.254.255.255'}
        emu.sh = Mock(return_value=(0, 'http://127.0.0.1:8750/'))
        with patch.object(start, 'WINDOWS', False), patch.object(start.os.path, 'isfile', return_value=True):
            self.assertEqual(emu.deckbench(), 'http://127.0.0.1:8750/')  # no second address: through the feed
            self.assertIn('--feed ' + start.FEED, emu.sh.call_args.args[0])
            self.assertNotIn('--observe', emu.sh.call_args.args[0])
            emu.bench_row = {'interface': 'eth1', 'address': '169.254.10.6', 'netmask': '255.255.0.0',
                             'broadcast': '169.254.255.255'}
            self.assertEqual(emu.deckbench(), 'http://127.0.0.1:8750/')
        self.assertIn('--observe 169.254.10.6 255.255.0.0 169.254.255.255', emu.sh.call_args.args[0])
        emu.network = {}                                             # local testing: the simulated decks, as before
        with patch.object(start, 'WINDOWS', False), patch.object(start.os.path, 'isfile', return_value=True):
            emu.deckbench()
        self.assertNotIn('--observe', emu.sh.call_args.args[0])

    def test_the_benchs_address_is_another_one_on_the_same_network(self):
        environment = {'DJSDEV_INTERFACE': 'eth1', 'DJSDEV_ADDRESS': '169.254.10.5', 'DJSDEV_NETMASK': '255.255.0.0'}
        row = lambda name, address, prefix=16: {'interface': name, 'address': address, 'prefix': prefix,
                                                'netmask': '255.255.0.0', 'broadcast': '169.254.255.255'}
        self.assertIsNone(start.bench_address([row('eth1', '169.254.10.5'), row('eth0', '192.168.1.4')], environment))
        self.assertEqual(start.bench_address([row('eth2', '169.254.7.7'), row('eth1', '169.254.10.5'),
                                              row('eth1', '169.254.10.6')], environment)['address'], '169.254.10.6')
        self.assertEqual(start.bench_address([row('eth2', '169.254.7.7')], environment)['address'], '169.254.7.7')
        self.assertIsNone(start.bench_address([], {'DJSDEV_INTERFACE': ''}))

    def test_the_two_clock_keepers_of_wsl_are_said(self):
        emu = start.Emulator(None, 7310)
        for out, said in (("active\n", True), ("inactive\n", False), ("", False)):
            emu.sh = Mock(return_value=(0 if said else 3, out))
            with patch.object(start, 'WINDOWS', True):
                self.assertEqual(emu.clock_fought(), said, out)
        with patch.object(start, 'WINDOWS', False):
            self.assertFalse(emu.clock_fought())                    # on Linux the service is the only one

    def test_stop_invokes_only_the_owned_bench_helper(self):
        emu = start.Emulator(None, 7310)
        emu._repo = '/tmp/emulator'
        emu.sh = Mock(return_value=(0, ''))
        emu.stop()
        commands = '\n'.join(call.args[0] for call in emu.sh.call_args_list)
        self.assertIn('bench_process.py stop', commands)
        self.assertNotIn("pkill -f '[d]eckbench", commands)

    def test_external_bench_token_stays_out_of_request_urls(self):
        result = request('http://localhost:8750/#token=test-token', 'api/state')
        self.assertEqual(result.full_url, 'http://127.0.0.1:8750/api/state')
        self.assertEqual(result.get_header('Authorization'), 'Bearer test-token')

    def test_external_mode_does_not_stop_a_local_bench_either(self):
        emu = start.Emulator(None, 7310)
        emu.manage_bench = False
        emu.sh = Mock(return_value=(0, ''))
        emu.stop()
        commands = '\n'.join(call.args[0] for call in emu.sh.call_args_list)
        self.assertNotIn('bench_process.py stop', commands)

    def test_external_url_validation(self):
        for url in ('file:///tmp/bench', 'http://user:password@localhost:8750/', 'not a URL'):
            with self.assertRaises(ValueError):
                request(url, 'api/state')


class NetworkSelection(unittest.TestCase):
    def test_network_command_uses_backend_home_and_distro(self):
        emu = start.Emulator('Test Linux', 7310)
        emu._repo = '/tmp/emulator'
        emu.sh = Mock(return_value=(0, '/home/test/djs-s7'))
        with patch.object(start, 'WINDOWS', True):
            command = emu.network_command()
        self.assertEqual(command[:4], ['wsl.exe', '-d', 'Test Linux', '--'])
        self.assertEqual(command[-2:], ['--home', '/home/test/djs-s7'])

    def test_configuration_is_explicit_and_running_match_is_checked(self):
        emu = start.Emulator(None, 7310)
        with patch.object(start, 'network_query', return_value={'DJSDEV_INTERFACE': '', 'DJSDEV_ADDRESS': ''}) as query:
            self.assertFalse(emu.configure_network(['helper']))
            self.assertIn("DJSDEV_INTERFACE=''", emu.env)
        with patch.object(start, 'network_query', return_value={'DJSDEV_INTERFACE': 'eth2', 'DJSDEV_ADDRESS': '169.254.10.5'}):
            self.assertTrue(emu.configure_network(['helper']))
            self.assertIn('DJSDEV_INTERFACE=eth2', emu.env)
        emu.sh = Mock(return_value=(0, '123'))
        with patch.object(start, 'network_query', return_value=False) as query:
            self.assertFalse(emu.network_matches(['helper']))
            query.assert_called_once_with(['helper'], 'matches', '123')


def reap(pid):
    """Waits for a stopped bench, unless subprocess already did: it reaps what ended at the next Popen."""
    try:
        os.waitpid(pid, 0)
    except ChildProcessError:
        pass


@unittest.skipUnless(sys.platform.startswith('linux'), 'needs Linux process identity')
class LinuxOwnership(unittest.TestCase):
    def test_start_reuse_and_stop_only_the_recorded_child(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = Path(folder) / 'repo'
            package = repo / 'deckbench'
            package.mkdir(parents=True)
            (package / '__init__.py').write_text('')
            (package / '__main__.py').write_text(
                'import json,sys,time\nfrom pathlib import Path\n'
                "ready=Path(sys.argv[sys.argv.index('--ready-file')+1])\n"
                "ready.write_text(json.dumps({'http':'http://127.0.0.1:8750/'}))\n"
                'while True: time.sleep(.1)\n')
            run = Path(folder) / 'run'
            pid = None
            try:
                self.assertEqual(bench_process.ensure(repo, run, 0), 'http://127.0.0.1:8750/')
                pid = bench_process.owned(run)
                self.assertIsNotNone(pid)
                bench_process.ensure(repo, run, 0)
                self.assertEqual(bench_process.owned(run), pid)
                observe = {'address': '127.0.0.5', 'netmask': '255.0.0.0', 'broadcast': '127.255.255.255'}
                bench_process.ensure(repo, run, 0, observe)          # another mode: started again
                reap(pid)
                pid = bench_process.owned(run)
                self.assertIsNotNone(pid)
                bench_process.ensure(repo, run, 0, observe)
                self.assertEqual(bench_process.owned(run), pid)
                bench_process.stop(run)
                self.assertIsNone(bench_process.owned(run))
            finally:
                bench_process.stop(run)
                if pid:
                    reap(pid)


@unittest.skipUnless(sys.platform.startswith('linux'), 'needs Linux process identity')
class HeldPage(unittest.TestCase):
    def test_a_page_port_still_held_moves_the_page_to_a_free_one(self):
        """8750 held a little while after a bench closed (Windows keeps the port, with mirrored WSL): any free port."""
        with tempfile.TemporaryDirectory() as folder:
            repo = Path(folder) / 'repo'
            package = repo / 'deckbench'
            package.mkdir(parents=True)
            (package / '__init__.py').write_text('')
            (package / '__main__.py').write_text(
                'import json,sys,time\nfrom pathlib import Path\n'
                "if '--http-port' not in sys.argv:\n"
                "    sys.exit('deckbench: the page cannot listen on 127.0.0.1:8750 (Address already in use).')\n"
                "ready=Path(sys.argv[sys.argv.index('--ready-file')+1])\n"
                "ready.write_text(json.dumps({'http':'http://127.0.0.1:41234/'}))\n"
                'while True: time.sleep(.1)\n')
            run = Path(folder) / 'run'
            try:
                with patch.object(bench_process, 'other_bench', return_value=False):
                    self.assertEqual(bench_process.ensure(repo, run, 0, feed='127.0.0.1:7330'), 'http://127.0.0.1:41234/')
                pid = bench_process.owned(run)
                self.assertIsNotNone(pid)
            finally:
                bench_process.stop(run)


if __name__ == '__main__':
    unittest.main()
