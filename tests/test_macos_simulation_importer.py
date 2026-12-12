"""Run on macOS with OpenVDB installed: python3 tests/test_macos_simulation_importer.py"""
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import unittest


@unittest.skipUnless(sys.platform == "darwin", "requires the macOS SDK")
class ImporterBuildTest(unittest.TestCase):
    def test_standalone_link(self):
        # This target has its own source list. Linking against librise would
        # mask dependencies that are missing from the GUI's bundled helper.
        script = Path(__file__).resolve().parents[1] / "scripts/build_macos_simulation_importer.py"
        with tempfile.TemporaryDirectory() as work:
            env = dict(os.environ, DERIVED_FILE_DIR=work, TARGET_BUILD_DIR=work,
                       WRAPPER_NAME="RISE.app", ARCHS=platform.machine(),
                       RISE_RELEASE_PACKAGING="YES")  # Missing OpenVDB must fail the build.
            env.setdefault("MACOSX_DEPLOYMENT_TARGET", platform.mac_ver()[0])
            subprocess.run([sys.executable, script], env=env, check=True)
            exe = Path(work) / "RISE.app/Contents/MacOS/rise-cache-import"
            result = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(result.returncode, 64, result.stderr)
            self.assertIn("usage: rise-cache-import", result.stderr)


if __name__ == "__main__":
    unittest.main()
