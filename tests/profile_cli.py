"""Smoke tests for the packaged controller. Run with RustDeskIddApp.exe as the first argument."""
import pathlib
import subprocess
import sys
import tempfile
import unittest

APP = pathlib.Path(sys.argv.pop(1)).resolve()


class DisplayProfileTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.profile = pathlib.Path(temp.name) / "gaming.profile"

    def command(self, *args):
        return subprocess.run([str(APP), *map(str, args)], stdin=subprocess.DEVNULL,
                              capture_output=True, text=True, timeout=3)

    def write_profile(self, modes, extra=""):
        self.profile.write_text(
            "connector=0\nid={C26C0A51-A356-4D96-ACD5-DD624A0A2BE9}\n"
            + "".join(f"mode={mode}\n" for mode in modes) + extra,
            encoding="utf-8")

    def validate_profile(self, modes, extra=""):
        self.write_profile(modes, extra)
        return self.command("profile", "validate", self.profile)

    def test_fractional_and_high_refresh(self):
        result = self.validate_profile(["3840x2160@120", "1920x1080@60000/1001", "1920x1080@60"], "hdr=0\ncursor=0\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("60000/1001", result.stdout)
        self.assertIn("3840x2160@120", result.stdout)

    def test_generated_refresh_rates_survive_preference_changes(self):
        modes = ["160x90@1/10", "160x90@11/100", "1280x720@60/1", "160x90@54259519/123457"]
        for preferred in modes:
            ordered = [preferred] + [mode for mode in modes if mode != preferred]
            with self.subTest(preferred=preferred):
                result = self.validate_profile(ordered)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.splitlines()[1:], ordered)

    def test_invalid_modes(self):
        for mode in ["16385x1080@60", "1920x0@60", "1920x1080@1/0", "1920x1080@-1",
                     "1920x1080@60junk", "4294967295x4294967295@4294967295"]:
            with self.subTest(mode=mode):
                self.assertNotEqual(self.validate_profile([mode]).returncode, 0)

    def test_preferred_clock_outside_base_edid(self):
        for preferred in ("16384x16384@625", "160x90@1/10"):
            for modes in ([preferred], [preferred, "1280x720@60"]):
                with self.subTest(modes=modes):
                    result = self.validate_profile(modes, "hdr=1\ncursor=1\n")
                    self.assertEqual(result.returncode, 0, result.stderr)
                    expected = [mode if "/" in mode else mode + "/1" for mode in modes]
                    self.assertEqual(result.stdout.splitlines()[1:], expected)

    def test_equivalent_rates_are_duplicates(self):
        self.assertNotEqual(self.validate_profile(["1920x1080@60", "1920x1080@120/2"]).returncode, 0)

    def test_rejects_edid_import(self):
        for enabled in (0, 1):
            with self.subTest(enabled=enabled):
                result = self.validate_profile(["1920x1080@60"], f"enabled={enabled}\nedid=monitor.bin\n")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("edid", result.stderr.lower())
                self.assertIn("not supported", result.stderr.lower())

    def test_generated_modes_include_60hz_switches(self):
        created = self.command("profile", "init", self.profile, "1")
        self.assertEqual(created.returncode, 0, created.stderr)
        result = self.command("profile", "validate", self.profile)
        self.assertEqual(result.returncode, 0, result.stderr)
        modes = result.stdout.splitlines()[1:]
        self.assertEqual(modes[0], "1920x1080@60/1")
        self.assertIn("2560x1440@60/1", modes)
        self.assertIn("3840x2160@60/1", modes)

    def test_init_keeps_existing_identity(self):
        self.assertEqual(self.command("profile", "init", self.profile, "1").returncode, 0)
        original = self.profile.read_bytes()
        for default in (b"hdr=auto", b"cursor=1"):
            self.assertIn(default, original.splitlines())
        self.assertNotEqual(self.command("profile", "init", self.profile, "1").returncode, 0)
        self.assertEqual(self.profile.read_bytes(), original)
        self.assertEqual(self.command("profile", "validate", self.profile).returncode, 0)

    def test_disabled_profile_without_modes(self):
        result = self.validate_profile([], "enabled=0\nhdr=auto\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("disabled", result.stdout)

    def test_effective_profile_settings(self):
        for settings, expected in [("", "hdr=auto cursor=1"), ("hdr=0\n", "hdr=0 cursor=1"),
                                   ("hdr=1\ncursor=0\n", "hdr=1 cursor=0")]:
            with self.subTest(settings=settings):
                result = self.validate_profile(["1920x1080@60"], settings)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(expected, result.stdout.splitlines()[0])

    def test_invalid_boolean_and_unknown_options(self):
        for field in ["hdr=yes", "cursor=2", "colour=10", "connector=1"]:
            with self.subTest(field=field):
                self.assertNotEqual(self.validate_profile(["1920x1080@60"], field + "\n").returncode, 0)

    def test_address_idle_adapter_by_instance_id(self):
        self.write_profile(["1920x1080@60"], "hdr=auto\n")
        missing = r"ROOT\RUSTDESK_IDD_TEST\ABSENT"
        result = self.command("adapter", "list")
        self.assertEqual(result.returncode, 0, result.stderr)
        for command in (("gpu", "set", "auto"), ("profile", "apply", self.profile), ("modes", self.profile),
                        ("cursor", "--profile", self.profile), ("color", "0")):
            with self.subTest(command=command):
                result = self.command(*command, "--adapter", missing)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("adapter instance", result.stderr)
                self.assertNotIn("Retrying in SDR", result.stderr)

    def test_adapter_requires_an_instance_id(self):
        for option in (("--adapter",), ("--adapter", "")):
            with self.subTest(option=option):
                result = self.command("profile", "apply", self.profile, *option)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("--adapter requires a device instance ID", result.stderr)

    def test_modes_requires_profile_connector(self):
        self.profile.write_text("id={C26C0A51-A356-4D96-ACD5-DD624A0A2BE9}\n",
                                encoding="utf-8")
        result = self.command("modes", self.profile)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Missing connector", result.stderr)


if __name__ == "__main__":
    unittest.main()
