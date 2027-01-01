"""Exercise the same Git diffs used by the hook and CI in a disposable checkout."""

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


class Changes(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.tool = Path(__file__).with_name("check.py").resolve()
        for config in [".clang-format", "ruff.toml"]:
            shutil.copy(self.tool.parents[2] / config, self.root)
        self.git("init", "-q")
        self.source = self.root / "test file.cpp"
        self.source.write_text("int  legacy=1;\n\nint current = 1;\n")
        self.git("config", "core.autocrlf", "false")
        self.git("add", ".")
        self.git("-c", "user.name=Tester", "-c", "user.email=test@example.org", "commit", "-qm", "base")

    def git(self, *args):
        subprocess.run(["git", *args], cwd=self.root, check=True)

    def check(self, *args, success=True):
        result = subprocess.run([sys.executable, self.tool, *args], cwd=self.root, capture_output=True, text=True)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)

    def test_cpp_and_staging(self):
        self.source.write_text("int  legacy=1;\n\nint  current=42;\n")
        self.check(success=False)
        self.check("--fix")
        self.assertEqual(self.source.read_text(), "int  legacy=1;\n\nint current = 42;\n")
        self.git("add", ".")
        self.check("--staged")
        self.source.write_text("int current = 3;\n")
        self.check("--staged", success=False)
        self.check("--fix", "--staged", success=False)

    def test_new_python_and_exclusions(self):
        for folder in ["third_party", "out", "extern"]:
            (self.root / folder).mkdir()
            (self.root / folder / "bad.py").write_text("print(missing)\n")
        self.check()
        script = self.root / "new.py"
        script.write_text("import sys\nanswer=42\n")
        self.check(success=False)
        self.check("--fix")
        self.check()
        self.assertEqual(script.read_text().strip(), "answer = 42")
        script.write_text("print(unknown)\n")
        self.git("add", ".")
        self.check("--staged", success=False)

    def test_machine_path(self):
        (self.root / "src").mkdir()
        source = self.root / "src" / "path.h"
        source.write_text('const char* path = "D:/Games/Example";\n')
        self.check("--fix", success=False)
        source.write_text('const char* path = "textures/example";\n')
        self.check("--fix")
        self.check()

    def test_deletion_and_bad_base(self):
        self.source.write_text("int  legacy=1;\n")
        self.check()
        self.check("--base=does-not-exist", success=False)
