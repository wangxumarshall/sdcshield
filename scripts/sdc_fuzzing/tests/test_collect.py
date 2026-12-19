import pathlib
import tempfile
import unittest

from scripts.sdc_fuzzing import collect


class CollectTest(unittest.TestCase):
    def test_kdump_dir_absolute_and_relative(self):
        root = pathlib.Path(tempfile.mkdtemp())
        (root / "home/sdc/vmcore").mkdir(parents=True)
        mounts = "sysfs /sys sysfs rw 0 0\n/dev/mapper/home /home ext4 rw 0 0\n"
        self.assertEqual(collect.kdump_dir("path /var/crash\n", mounts, root), [])
        self.assertEqual(collect.kdump_dir("path sdc/vmcore\n", mounts, root), [root / "home/sdc/vmcore"])
        self.assertEqual(collect.kdump_dir(None, mounts, root), [])

    def test_discover(self):
        d = pathlib.Path(tempfile.mkdtemp())
        crash = d / "crash/127.0.0.1-2026-09-04-11:00:00"
        crash.mkdir(parents=True)
        (crash / "vmcore-dmesg.txt").write_text("x\n")
        (crash / "vmcore").write_bytes(b"\x7fELF")
        (d / "messages").write_text("x\n")
        (d / "messages-20260904.gz").write_bytes(b"\x1f\x8b")
        (d / "notes.txt").write_text("x\n")
        got = collect.discover([d / "crash", d])
        kinds = sorted((s.kind, s.path.name) for s in got)
        self.assertIn(("kdump", "vmcore-dmesg.txt"), kinds)
        self.assertIn(("messages", "messages"), kinds)
        self.assertIn(("messages", "messages-20260904.gz"), kinds)
        self.assertNotIn("vmcore", [s.path.name for s in got])
        self.assertNotIn("notes.txt", [s.path.name for s in got])
        self.assertEqual(len(got), 3)

    def test_unsearchable_mount_point_is_ignored(self):
        # 没有权限查看的挂载点（本机的 /sys/fs/bpf 就是例子）应当跳过，不能让程序崩溃
        root = pathlib.Path(tempfile.mkdtemp())
        locked = root / "locked"
        (locked / "sdc").mkdir(parents=True)
        locked.chmod(0o000)
        self.addCleanup(locked.chmod, 0o755)
        (root / "home/sdc/vmcore").mkdir(parents=True)
        mounts = "none /locked tmpfs rw 0 0\n/dev/mapper/home /home ext4 rw 0 0\n"
        self.assertEqual(collect.kdump_dir("path sdc/vmcore\n", mounts, root),
                         [root / "home/sdc/vmcore"])


if __name__ == "__main__":
    unittest.main()
