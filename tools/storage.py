# SPDX-License-Identifier: GPL-2.0-or-later
"""Resolve a unit's data directory for tools that run outside the launcher."""

import os
from pathlib import Path
import shlex
import subprocess

WINDOWS = os.name == 'nt'


def backend_shell(windows, distro=None):
    if windows:
        return ['wsl.exe'] + (['-d', distro] if distro else []) + ['--', 'bash', '-l', '-s']
    return ['bash', '-s']


def windows_home_override():
    """Pass a Windows-side DJS_HOME as a literal Linux path inside WSL."""
    path = os.environ.get('DJS_HOME')
    if not path:
        return ''
    if not path.startswith('/') or path.startswith('//') or '\\' in path:
        raise ValueError('Set DJS_HOME to an absolute Linux path inside WSL')
    return 'export DJS_HOME=' + shlex.quote(path) + '\n'


def unit_home():
    explicit = os.environ.get('DJS_HOME')
    windows = WINDOWS
    if explicit and not windows:
        return explicit
    script = Path(__file__).resolve().parents[1] / 'scripts' / 'unit.sh'
    command = 'export DJSDEV_UNIT=' + shlex.quote(os.environ.get('DJSDEV_UNIT', 'djs1000')) + '\n'
    if windows:
        command += windows_home_override()
    command += script.read_text(encoding='utf-8')
    command += '\nwslpath -w "$DJS"\n' if windows else '\nprintf "%s\\n" "$DJS"\n'
    shell = backend_shell(windows, os.environ.get('DJS_WSL_DISTRO'))
    output = subprocess.check_output(shell, input=command.encode()).decode('utf-8', 'replace')
    lines = output.replace('\x00', '').strip().splitlines()
    if not lines:
        raise ValueError('Could not locate the emulator data folder')
    return lines[-1]
