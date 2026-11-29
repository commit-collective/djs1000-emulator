#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise setup safety with fake tools and synthetic files, never firmware.

Run in Linux or WSL: python3 tools/test_setup.py
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "setup.sh"


@unittest.skipUnless(os.name == "posix", "needs Linux shell tools")
class Setup(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="djs-setup-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.destination = self.root / "installation"
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.key = self.root / "synthetic.key"
        self.update = self.root / "synthetic.UPD"
        self.key.write_text("synthetic test fixture, not a key")
        self.update.write_text("synthetic test fixture, not firmware")
        self.env = dict(os.environ, DJS_HOME=str(self.destination), DJSDEV_UNIT="djs1000",
                        PATH=str(self.bin) + os.pathsep + os.environ["PATH"])
        self.tool("python3", "touch update.iso\n")
        self.tool("7z", "mkdir -p iso/images\nprintf test > iso/images/release.txt\n")
        self.tool("unsquashfs", 'mkdir -p "$4"\n')
        self.tool("qemu-arm-static", "exit 0\n")
        self.tool("arm-linux-gnueabihf-gcc", "exit 0\n")
        self.tool("openssl", "exit 0\n")
        self.tool("tar", '''case "$2" in
    *pdj.tar.gz)
        mkdir -p "$4/pdj"
        touch "$4/pdj/${TEST_APP:-EP113_Main_R}"
        chmod +x "$4/pdj/${TEST_APP:-EP113_Main_R}"
        exit 0
        ;;
esac
if [ "${FAIL_TAR:-}" = corrupt ]; then
    echo 'tar: unexpected end of file' >&2
    exit 2
fi
if [ "${FAIL_TAR:-}" = node ]; then
    echo 'tar: dev/test: Cannot mknod: Operation not permitted' >&2
    echo 'tar: Exiting with failure status due to previous errors' >&2
    exit 2
fi
''')

    def tool(self, name, body):
        path = self.bin / name
        path.write_text("#!/bin/bash\nset -eu\n" + body)
        path.chmod(0o755)

    def run_setup(self, rebuild=False, unit=None):
        command = ["bash", str(SCRIPT)] + (["--rebuild"] if rebuild else [])
        if unit:
            command += ["--unit", unit]
        return subprocess.run(command + [str(self.update), str(self.key)], env=self.env,
                              capture_output=True, text=True, timeout=15)

    def test_fresh_units_use_separate_directories_under_the_project(self):
        self.env.pop('DJS_HOME')
        self.env.update(HOME=str(self.root), XDG_DATA_HOME='')
        run = self.run_setup()
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.env['TEST_APP'] = 'EP085_Main_R'
        run = self.run_setup(unit='sp16')
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        base = self.root / '.local/share/djs1000-emulator'
        self.assertEqual((base / 'djs1000/.djs1000-emu').read_text(), 'djs1000\n')
        self.assertEqual((base / 'sp16/.djs1000-emu').read_text(), 'sp16\n')

    def test_default_setup_rebuilds_existing_legacy_install_in_place(self):
        self.destination = self.root / 'djs'
        self.existing()
        self.env.pop('DJS_HOME')
        self.env.update(HOME=str(self.root), XDG_DATA_HOME=str(self.root / 'data'))
        run = self.run_setup(rebuild=True)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual((self.destination / 'usb/project').read_text(), 'project')
        self.assertFalse((self.root / 'data').exists())

    def test_sp16_setup_accepts_the_sp16_app(self):
        self.env["TEST_APP"] = "EP085_Main_R"
        run = self.run_setup(unit="sp16")
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertTrue((self.destination / "root/root/pdj/EP085_Main_R").is_file())

    def test_sp16_setup_does_not_publish_a_djs_root(self):
        run = self.run_setup(unit="sp16")
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("no EP085_Main_R in the update", run.stderr)
        self.assertFalse((self.destination / "root").exists())

    def existing(self):
        app = self.destination / "root" / "root" / "pdj"
        app.mkdir(parents=True)
        (app / "EP113_Main_R").write_text("old application")
        data = self.destination / "root" / "data"
        data.mkdir()
        (data / "settings").write_text("keep me")
        (self.destination / "usb").mkdir()
        (self.destination / "usb" / "project").write_text("project")

    def test_rejects_home_and_repository_roots(self):
        for target in ("/", str(Path.home()), str(SCRIPT.parents[1])):
            self.env["DJS_HOME"] = target
            run = self.run_setup(rebuild=True)
            self.assertNotEqual(run.returncode, 0)
            self.assertIn("unsafe DJS_HOME", run.stderr)

    def test_first_setup_can_retry_after_extraction_fails(self):
        self.env["FAIL_TAR"] = "corrupt"
        self.assertNotEqual(self.run_setup().returncode, 0)
        self.assertEqual(list(self.destination.iterdir()), [])
        (self.destination / ".setup.old").mkdir()
        del self.env["FAIL_TAR"]
        retry = self.run_setup()
        self.assertEqual(retry.returncode, 0, retry.stderr)

    def test_existing_installation_requires_rebuild(self):
        self.existing()
        run = self.run_setup()
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("--rebuild", run.stderr)
        self.assertEqual((self.destination / "root/data/settings").read_text(), "keep me")

    def test_rebuild_refuses_unrelated_nonempty_folder(self):
        self.destination.mkdir()
        (self.destination / "unrelated").touch()
        run = self.run_setup(rebuild=True)
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("not a recognised installation", run.stderr)

    def test_corrupt_archive_does_not_replace_existing_root(self):
        self.existing()
        self.env["FAIL_TAR"] = "corrupt"
        run = self.run_setup(rebuild=True)
        self.assertNotEqual(run.returncode, 0, run.stdout)
        self.assertIn("unexpected end", run.stderr)
        self.assertEqual((self.destination / "root/data/settings").read_text(), "keep me")
        self.assertFalse((self.destination / ".setup-lock").exists())

    def test_rebuild_keeps_old_settings_and_usb(self):
        self.existing()
        run = self.run_setup(rebuild=True)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        backups = list(self.destination.glob("previous.*"))
        self.assertEqual(len(backups), 1)
        self.assertEqual((backups[0] / "root/data/settings").read_text(), "keep me")
        self.assertEqual((self.destination / "usb/project").read_text(), "project")
        self.assertEqual((self.destination / ".djs1000-emu").read_text(), "djs1000\n")

    def test_rebuild_refuses_the_other_units_home(self):
        self.existing()
        (self.destination / ".djs1000-emu").touch()          # as setups before the unit was named leave it
        self.env["TEST_APP"] = "EP085_Main_R"
        run = self.run_setup(rebuild=True, unit="sp16")
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("holds the djs1000 installation", run.stderr)
        self.assertEqual((self.destination / "root/root/pdj/EP113_Main_R").read_text(), "old application")
        self.assertEqual(list(self.destination.glob("previous.*")), [])

    def test_rebuild_refuses_the_unit_its_marker_names(self):
        self.existing()
        (self.destination / ".djs1000-emu").write_text("djs1000\n")
        (self.destination / "root/root/pdj/EP113_Main_R").unlink()
        self.env["TEST_APP"] = "EP085_Main_R"
        run = self.run_setup(rebuild=True, unit="sp16")
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("holds the djs1000 installation", run.stderr)

    def test_expected_unprivileged_device_node_errors_are_allowed(self):
        self.env["FAIL_TAR"] = "node"
        run = self.run_setup()
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
