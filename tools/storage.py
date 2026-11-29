# SPDX-License-Identifier: GPL-2.0-or-later
"""Resolve a unit's data directory for tools that run outside the launcher."""

import os
from pathlib import Path
import shlex
import subprocess


def unit_home():
    explicit = os.environ.get('DJS_HOME')
    if explicit:
        return explicit
    script = Path(__file__).resolve().parents[1] / 'scripts' / 'unit.sh'
    command = script.read_text(encoding='utf-8') + '\nprintf "%s\\n" "$DJS"'
    if os.name == 'nt':
        shell = ['wsl.exe']
        if distro := os.environ.get('DJS_WSL_DISTRO'):
            shell += ['-d', distro]
        shell += ['--', 'bash', '-s']
        command = ('export DJSDEV_UNIT=' + shlex.quote(os.environ.get('DJSDEV_UNIT', 'djs1000'))
                   + '\n' + script.read_text(encoding='utf-8') + '\nwslpath -w "$DJS"')
    else:
        shell = ['bash', '-s']
    return subprocess.check_output(shell, input=command.encode()).decode().strip()
