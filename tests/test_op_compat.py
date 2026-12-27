"""2.4 OPCameraPro detection-only contract: xpan_op_compat must never modify OP files.

Offline only: writes only under project _tmp, never proves device filter restoration.
"""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "module/runtime.sh"

HARNESS = r'''
RUNTIME=$1 MOD=$2 STATE=$3 OPDIR=$4 DEVICE=$5
set --
. "$RUNTIME"
X_SECONDS=10 X_MOD=$MOD X_STATE=$STATE X_BOOT_ID=fixture-boot-id
export XPAN_TEST_MODE=1 XPAN_TEST_OP_DIR=$OPDIR XPAN_TEST_ROOT=$DEVICE
xpan_op_compat
printf 'rc=%s\nchanged=%s\ndetail=%s\n' "$?" "${X_OC_CHANGED:-0}" "${X_OC_SUM:-}"
'''


def sha(data):
    return hashlib.sha256(data).hexdigest()


def snapshot(folder):
    return {str(p.relative_to(folder)): sha(p.read_bytes()) for p in sorted(folder.rglob("*")) if p.is_file()}


class OpCompatTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.shell = shutil.which("sh")
        if not cls.shell:
            raise unittest.SkipTest("POSIX sh is required")
        cls.env = {k: v for k, v in os.environ.items()
                   if k not in ("BASH_ENV", "ENV") and not k.startswith("XPAN_TEST_")}

    def setUp(self):
        self.work = Path(tempfile.mkdtemp(prefix="op-compat-", dir=ROOT / "_tmp"))
        self.addCleanup(shutil.rmtree, self.work, True)
        self.mod = self.work / "module"
        self.mod.mkdir()
        self.op = self.work / "OPCameraPro"
        self.state = self.work / "state"
        self.state.mkdir()
        self.device = self.work / "device"
        self.device.mkdir()
        self.harness = self.work / "op.sh"
        self.harness.write_text(HARNESS, encoding="utf-8", newline="\n")

    def posix(self, path):
        path = str(path)
        if os.name == "nt":
            cygpath = shutil.which("cygpath")
            if cygpath:
                return subprocess.run([cygpath, "-u", path], capture_output=True, text=True,
                                      check=True).stdout.strip()
        return path

    def run_op(self):
        return subprocess.run([self.shell, self.harness, self.posix(RUNTIME), self.posix(self.mod),
                               self.posix(self.state), self.posix(self.op), self.posix(self.device)],
                              capture_output=True, text=True, encoding="utf-8", errors="replace",
                              cwd=self.work, env=self.env, timeout=30)

    def attached_module(self):
        (self.op / "system/product/framework").mkdir(parents=True)
        (self.op / "system/odm/lib64").mkdir(parents=True)
        (self.op / "system/odm/etc/camera").mkdir(parents=True)
        (self.op / "module.prop").write_text("id=OPCameraPro\nversion=fixture\n", encoding="utf-8")
        (self.op / "system/product/framework/com.oplus.camera.unit.sdk.jar").write_bytes(b"op-sdk-bytes\n")
        (self.op / "system/product/framework/com.oplus.camera.unit.sdk.adapter.jar").write_bytes(b"op-adapter-bytes\n")
        (self.op / "system/odm/lib64/libBasicTonePhoto.so").write_bytes(b"op-tone-bytes\n")
        (self.op / "system/odm/etc/camera/config").write_text('{"fixture": true}\n', encoding="utf-8")

    def test_attached_module_is_detected_but_never_modified(self):
        self.attached_module()
        before = snapshot(self.op)
        result = self.run_op()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("rc=0", result.stdout)
        self.assertIn("changed=0", result.stdout)
        self.assertIn("detail=attached-module-present", result.stdout)
        self.assertEqual(snapshot(self.op), before, "2.4 must not modify OPCameraPro files")
        record = (self.state / "op.compat").read_text(encoding="utf-8")
        self.assertEqual(record,
                         "compat_version=4\nboot_id=fixture-boot-id\ndetail=attached-module-present\nchanged=0\n")

    def test_absent_module_is_recorded_without_creating_files(self):
        result = self.run_op()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("changed=0", result.stdout)
        self.assertIn("detail=no-attached-module", result.stdout)
        self.assertFalse(self.op.exists(), "absent OPCameraPro directory must not be created")
        self.assertEqual(snapshot(self.mod), {}, "module payload must stay untouched")
        record = (self.state / "op.compat").read_text(encoding="utf-8")
        self.assertEqual(record,
                         "compat_version=4\nboot_id=fixture-boot-id\ndetail=no-attached-module\nchanged=0\n")

    def test_only_op_compat_state_file_is_written(self):
        self.attached_module()
        before = snapshot(self.op)
        result = self.run_op()
        self.assertEqual(result.returncode, 0, result.stderr)
        written = sorted(p.name for p in self.state.rglob("*") if p.is_file())
        self.assertEqual(written, ["op.compat"])
        self.assertEqual(snapshot(self.op), before)

    def test_source_contract_no_op_writes_or_bundled_payload(self):
        source = RUNTIME.read_text(encoding="utf-8")
        body = source[source.index("xpan_op_compat() {"):source.index("\nxpan_install() {")]
        self.assertIn("/data/adb/modules/OPCameraPro", body)
        self.assertIn("changed=0", body)
        for forbidden in ("xpan_op_put", "xpan_op_backup", "xpan_op_hide_c16_filters", "mv -f", "cp -f",
                          "cp \"", "rm -f", "chmod", "chcon", "umount", "mount "):
            self.assertNotIn(forbidden, body)
        self.assertFalse((ROOT / "payload/op-compat").exists(), "2.4 bundles no OP completion payload")


if __name__ == "__main__":
    unittest.main(verbosity=2)
