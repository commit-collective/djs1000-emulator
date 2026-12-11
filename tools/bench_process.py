#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Manage only the local Deckbench process recorded by this emulator installation."""
import argparse
import http.client
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory
import time
from urllib.request import urlopen
import zlib
from zipfile import BadZipFile, ZipFile


# What a broken download, a damaged archive or a missing file can raise
DOWNLOAD_ERRORS = (BadZipFile, OSError, ValueError, RuntimeError, http.client.HTTPException, zlib.error)


def identity(pid):
    """Linux start time protects against a recycled PID, without broad process matching."""
    try:
        fields = Path('/proc/%d/stat' % pid).read_text().rsplit(')', 1)[1].split()
        return None if fields[0] == 'Z' else fields[19]
    except (OSError, IndexError):
        return None


PAGE = 'http://127.0.0.1:8750/'
DECKBENCH_API = 'https://api.github.com/repos/commit-collective/deckbench'
RELEASE_TAG = re.compile(r'v[0-9]+\.[0-9]+\.[0-9]+')
COMMIT_SHA = re.compile(r'[0-9a-f]{40}')


def cached_repo(home):
    try:
        commit = (home / 'deckbench-current').read_text().strip()
    except FileNotFoundError:
        return None
    if COMMIT_SHA.fullmatch(commit):
        repo = home / ('deckbench-' + commit)
        if (repo / 'deckbench' / 'cli.py').is_file():
            return repo
    return None


def download(url, limit, timeout):
    deadline = time.monotonic() + timeout
    data = io.BytesIO()
    with urlopen(url, timeout=min(timeout, 8)) as reply:
        while chunk := reply.read1(65536):
            data.write(chunk)
            if data.tell() > limit or time.monotonic() > deadline:
                raise RuntimeError('Deckbench download exceeded its size or time limit')
    return data.getvalue()


def latest_repo(home):
    release = json.loads(download(DECKBENCH_API + '/releases/latest', 1024 * 1024, 4))
    tag = release.get('tag_name', '') if isinstance(release, dict) else ''
    if not isinstance(tag, str) or not RELEASE_TAG.fullmatch(tag):
        raise RuntimeError('GitHub did not return a stable Deckbench release')
    details = json.loads(download(DECKBENCH_API + '/commits/' + tag, 4 * 1024 * 1024, 4))
    commit = details.get('sha', '') if isinstance(details, dict) else ''
    if not isinstance(commit, str) or not COMMIT_SHA.fullmatch(commit):
        raise RuntimeError(f'Could not resolve the Deckbench {tag} release commit')
    repo = home / ('deckbench-' + commit)
    if (repo / 'deckbench' / 'cli.py').is_file():
        return repo
    if repo.exists() or repo.is_symlink():
        raise RuntimeError(f'Deckbench installation folder is incomplete: {repo}')
    url = 'https://codeload.github.com/commit-collective/deckbench/zip/' + commit
    archive = download(url, 4 * 1024 * 1024, 30)
    with TemporaryDirectory(prefix='.deckbench-', dir=home) as stage, ZipFile(io.BytesIO(archive)) as source:
        members = source.infolist()
        if sum(member.file_size for member in members) > 32 * 1024 * 1024:
            raise RuntimeError('Deckbench archive is too large')
        for member in members:
            path = PurePosixPath(member.filename)
            if not path.parts or path.parts[0] != repo.name or '..' in path.parts or '\\' in member.filename:
                raise RuntimeError('Deckbench archive contains an unexpected path')
        source.extractall(stage)
        extracted = Path(stage) / repo.name
        if not (extracted / 'deckbench' / 'cli.py').is_file():
            raise RuntimeError('Deckbench download is missing its launcher')
        extracted.rename(repo)
    return repo


def ensure_managed(home, run, audio_port, observe, feed, install, cached_only=False):
    cached = cached_repo(home) or cached_repo(run.parent)
    if not cached and not install:
        raise RuntimeError('Deckbench is optional. Click DECKBENCH to install it, or use a sibling checkout.')
    if cached_only:
        return ensure(cached, run, audio_port, observe, feed)
    if cached and owned(run) and not install:
        state = json.loads((run / 'deckbench-owned.json').read_text())
        active = Path(state.get('repo', str(cached)))
        if active.parent in (home, run.parent) and (active / 'deckbench' / 'cli.py').is_file():
            return ensure(active, run, audio_port, observe, feed)
    try:
        repo = latest_repo(home)
        url = ensure(repo, run, audio_port, observe, feed)
    except DOWNLOAD_ERRORS as error:
        if not cached:
            raise
        print(f'Using the installed Deckbench release. Update check: {error}', file=sys.stderr)
        return ensure(cached, run, audio_port, observe, feed)
    # Mark the release current only after it starts successfully.
    marker = home / 'deckbench-current'
    staged = marker.with_suffix('.tmp')
    staged.write_text(repo.name.partition('-')[2] + '\n')
    staged.replace(marker)
    return url


def other_bench():
    """Whether a Deckbench answers on its page's port: its state, or its refusal without the token."""
    import urllib.error
    import urllib.request
    try:
        with urllib.request.urlopen(PAGE + 'api/state', timeout=2) as reply:
            return 'decks' in json.load(reply)
    except urllib.error.HTTPError as error:
        return error.code == 401 and b'token' in error.read()
    except (OSError, ValueError):
        return False


def owned(run):
    try:
        state = json.loads((run / 'deckbench-owned.json').read_text())
        pid = int(state['pid'])
        args = Path('/proc/%d/cmdline' % pid).read_bytes().split(b'\0')
        if (pid > 1 and identity(pid) == state['start'] and
                b'deckbench' in args and b'--ready-file' in args and
                os.fsencode(str(run / 'deckbench-ready.json')) in args):
            return pid
    except (OSError, ValueError, KeyError, TypeError):
        pass
    return None


def stop(run):
    pid = owned(run)
    if pid:
        try:
            os.kill(pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        deadline = time.monotonic() + 3
        while owned(run) and time.monotonic() < deadline:
            time.sleep(.05)
        if owned(run):
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
    for name in ('deckbench-owned.json', 'deckbench-ready.json'):
        (run / name).unlink(missing_ok=True)


def command(audio_port, ready, observe=None, feed=None, http_port=None):
    """Deckbench's command line. With `observe` (an address of the DJ adapter's network other than the unit's, its
    netmask and broadcast), a bench that only watches that network from there: no simulated decks on a real link.
    With `feed` (address:port), one that watches it through the copy the emulator sends there, binding nothing of the
    link. Otherwise the usual simulated decks on the loopback, switched off until the page turns them on."""
    page = ['--http-port', str(http_port)] if http_port is not None else []
    if feed:
        return [sys.executable, '-m', 'deckbench', '--feed', feed, '--ready-file', str(ready)] + page
    if observe:
        return [sys.executable, '-m', 'deckbench', '--observe', '--bind', observe['address'],
                '--netmask', observe['netmask'], '--broadcast', observe['broadcast'], '--ready-file', str(ready)] + page
    return [sys.executable, '-m', 'deckbench', '--numbers', '1,2,3,4', '--audio-port', str(audio_port),
            '--ready-file', str(ready)] + page


def mode_of(observe, feed=None):
    return 'feed %s' % feed if feed else 'observe %s' % observe['address'] if observe else 'decks'


def ensure(repo, run, audio_port, observe=None, feed=None):
    run.mkdir(parents=True, exist_ok=True)
    ready = run / 'deckbench-ready.json'
    mode = mode_of(observe, feed)
    if mode == "decks" and audio_port != 7320:
        mode += " audio %d" % audio_port
    pid = owned(run)
    if pid:
        began = (run / 'deckbench-owned.json').stat().st_mtime
        try:
            was = json.loads((run / 'deckbench-owned.json').read_text())
        except (OSError, ValueError):
            was = {}
        if (not isinstance(was, dict) or was.get('mode', 'decks') != mode or
                was.get('repo', str(repo)) != str(repo) or not ready.exists() or
                any(path.stat().st_mtime > began for path in (repo / 'deckbench').rglob('*')
                    if path.is_file() and (path.suffix == '.py' or 'ui' in path.relative_to(repo).parts))):
            stop(run)
            pid = None
    # Its page on 8750, as always. A port a bench closed a moment ago can stay held for two minutes or so (Windows
    # keeps a closed connection's port, and with mirrored networking that holds the port in WSL too, whatever
    # wsl --shutdown does): when nothing answers there, the page goes on any free port, which the deck is given.
    for http_port in ((0,) if os.environ.get("DJSDEV_TAG") else (None, 0)):
        if pid:
            break
        ready.unlink(missing_ok=True)
        log_path = run / 'deckbench.log'
        with log_path.open('ab') as log:
            began_at = log.tell()                   # what this start writes, for the message if it fails
            process = subprocess.Popen(command(audio_port, ready, observe, feed, http_port),
                                       cwd=repo, stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                       start_new_session=True)
        state = {'pid': process.pid, 'start': identity(process.pid), 'mode': mode, 'repo': str(repo)}
        (run / 'deckbench-owned.json').write_text(json.dumps(state))
        # A checkout on a Windows drive (/mnt/c) loads slowly in WSL: give the first start time.
        deadline = time.monotonic() + 30
        while not ready.exists() and time.monotonic() < deadline and process.poll() is None:
            time.sleep(.05)
        if ready.exists():
            break
        gone = process.poll() is not None
        stop(run)
        if gone and http_port is None and other_bench():
            raise RuntimeError('A Deckbench this emulator did not start already answers at %s (with mirrored WSL '
                               'networking a Windows one counts too). Use it with --bench-url %s (add '
                               '#token=... if it has one), stop it, or use --no-bench.' % (PAGE, PAGE))
        with log_path.open('rb') as log:
            log.seek(began_at)
            said = [line for line in log.read().decode('utf-8', 'replace').splitlines() if line.strip()][-4:]
        if gone and http_port is None and any('page cannot listen' in line for line in said):
            continue                                # 8750 still held by a closed one: any free port
        raise RuntimeError('The local bench %s. %s'
                           'Use --bench-url for an existing bench or --no-bench for hardware-only use. See %s'
                           % ('stopped before it was ready' if gone else 'was not ready after 30 s',
                              ('It said: ' + ' / '.join(said).rstrip('.') + '. ') if said else '', log_path))
    return json.loads(ready.read_text())['http'].replace('0.0.0.0', '127.0.0.1')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('ensure', 'stop'))
    parser.add_argument('--run', required=True, type=Path)
    parser.add_argument('--repo', type=Path)
    parser.add_argument('--data', type=Path, help='shared directory for managed Deckbench releases')
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument('--install', action='store_true', help='install or update Deckbench to its latest stable release')
    selection.add_argument('--cached', action='store_true', help='restart the installed release offline')
    parser.add_argument('--audio-port', type=int, default=7320)
    parser.add_argument('--observe', nargs=3, metavar=('ADDRESS', 'NETMASK', 'BROADCAST'),
                        help="watch the chosen DJ adapter's network instead of simulating decks")
    parser.add_argument('--feed', metavar='ADDRESS:PORT', help="watch the link through the emulator's copy of it")
    args = parser.parse_args()
    observe = dict(zip(('address', 'netmask', 'broadcast'), args.observe)) if args.observe else None
    try:
        import fcntl
        run = args.run.resolve()
        run.mkdir(parents=True, exist_ok=True)
        with (run / 'deckbench-manager.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            if args.action == 'stop':
                stop(run)
            elif args.repo:
                repo = args.repo.resolve()
                if not (repo / 'deckbench' / 'cli.py').is_file():
                    raise RuntimeError(f'Deckbench checkout not found at {repo}')
                print(ensure(repo, run, args.audio_port, observe, args.feed))
            else:
                home = args.data.resolve() if args.data else run.parent
                home.mkdir(parents=True, exist_ok=True)
                with (home / 'install.lock').open('a') as shared:
                    fcntl.flock(shared, fcntl.LOCK_EX)
                    print(ensure_managed(home, run, args.audio_port, observe, args.feed, args.install, args.cached))
    except DOWNLOAD_ERRORS as error:
        print(str(error), file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
