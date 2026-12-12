import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


BINARY = Path(sys.argv.pop(1)).resolve()


class DedupTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def run_program(self, *arguments):
        return subprocess.run(
            [str(BINARY), *map(str, arguments)],
            capture_output=True, text=True, timeout=15,
        )

    def test_nested_duplicates_become_links_and_unique_files_survive(self):
        nested = self.root / "вложенная папка"
        nested.mkdir()
        first = self.root / "first.bin"
        duplicate = nested / "copy.bin"
        unique = self.root / "unique.bin"
        content = bytes(range(256)) * 1025
        first.write_bytes(content)
        duplicate.write_bytes(content)
        unique.write_bytes(content[:-1] + b"x")
        result = self.run_program(self.root)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(os.path.samefile(first, duplicate))
        self.assertFalse(os.path.samefile(first, unique))
        self.assertEqual(first.read_bytes(), content)
        self.assertEqual(unique.read_bytes(), content[:-1] + b"x")
        self.assertEqual(len(list(self.root.rglob("*"))), 4)

    def test_empty_files_and_existing_links_are_idempotent(self):
        first = self.root / "a"
        first.touch()
        os.link(first, self.root / "b")
        duplicate = self.root / "c"
        duplicate.touch()
        for attempt in range(2):
            result = self.run_program(self.root)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(os.path.samefile(first, duplicate))
            self.assertEqual(first.stat().st_nlink, 3)

    def test_lists_sha256_for_every_file(self):
        for filename in ("a", "b"):
            (self.root / filename).write_bytes(b"abc")
        result = self.run_program(self.root)
        self.assertEqual(result.returncode, 0, result.stderr)
        digest = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        self.assertEqual(result.stdout.count(digest), 2)

    def test_symbolic_links_and_special_files_are_ignored(self):
        real = self.root / "real"
        real.write_bytes(b"data")
        alias = self.root / "alias"
        alias.symlink_to(real)
        (self.root / "loop").symlink_to(self.root, target_is_directory=True)
        (self.root / "broken").symlink_to(self.root / "missing")
        os.mkfifo(self.root / "fifo")
        result = self.run_program(self.root)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(alias.is_symlink())
        self.assertEqual(real.stat().st_nlink, 1)

    def test_invalid_arguments_fail(self):
        regular = self.root / "file"
        regular.touch()
        for arguments in ((), (self.root / "missing",), (regular,),
                          (self.root, self.root)):
            with self.subTest(arguments=arguments):
                result = self.run_program(*arguments)
                self.assertNotEqual(result.returncode, 0)
                self.assertTrue(result.stderr)

    def test_empty_directory_succeeds(self):
        result = self.run_program(self.root)
        self.assertEqual(result.returncode, 0, result.stderr)

    @unittest.skipIf(os.geteuid() == 0, "root bypasses file permissions")
    def test_failed_replacement_preserves_both_files(self):
        first = self.root / "a"
        first.write_bytes(b"same")
        protected = self.root / "z"
        protected.mkdir()
        duplicate = protected / "b"
        duplicate.write_bytes(b"same")
        protected.chmod(0o555)
        self.addCleanup(protected.chmod, 0o755)
        result = self.run_program(self.root)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(first.read_bytes(), b"same")
        self.assertEqual(duplicate.read_bytes(), b"same")
        self.assertFalse(os.path.samefile(first, duplicate))
        self.assertEqual(list(protected.iterdir()), [duplicate])

    @unittest.skipIf(os.geteuid() == 0, "root bypasses file permissions")
    def test_unreadable_file_reports_error_and_continues(self):
        unreadable = self.root / "a"
        unreadable.write_bytes(b"secret")
        unreadable.chmod(0)
        self.addCleanup(unreadable.chmod, 0o600)
        first = self.root / "b"
        second = self.root / "c"
        first.write_bytes(b"same")
        second.write_bytes(b"same")
        result = self.run_program(self.root)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(result.stderr)
        self.assertTrue(os.path.samefile(first, second))

    @unittest.skipIf(os.geteuid() == 0, "root bypasses file permissions")
    def test_failed_link_does_not_prevent_later_replacements(self):
        first = self.root / "a"
        first.write_bytes(b"same")
        blocked = self.root / "b"
        blocked.mkdir()
        (blocked / "copy").write_bytes(b"same")
        blocked.chmod(0o555)
        self.addCleanup(blocked.chmod, 0o755)
        second = self.root / "c"
        second.write_bytes(b"same")
        result = self.run_program(self.root)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(os.path.samefile(first, second))

    @unittest.skipIf(os.geteuid() == 0, "root bypasses file permissions")
    def test_unreadable_subdirectory_reports_error_and_continues(self):
        blocked = self.root / "blocked"
        blocked.mkdir()
        blocked.chmod(0)
        self.addCleanup(blocked.chmod, 0o755)
        first = self.root / "a"
        second = self.root / "b"
        first.write_bytes(b"same")
        second.write_bytes(b"same")
        result = self.run_program(self.root)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(result.stderr)
        self.assertTrue(os.path.samefile(first, second))


if __name__ == "__main__":
    unittest.main()
