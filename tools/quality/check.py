"""Check authored changes. Run at the repository root via Check-CodeQuality.ps1."""

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

CPP = {".cpp", ".cc", ".cxx", ".h", ".hpp", ".inl"}
SCRIPTS = {".ps1", ".psm1"}
EXCLUDED = {"third_party", "external", "extern", "vendor", "generated", ".dependencies", "out", "build", "dist"}


def git(*args):
    return subprocess.check_output(["git", "--literal-pathspecs", *args])


def paths(*args):
    return {os.fsdecode(name) for name in git(*args).split(b"\0") if name}


def authored(name):
    path = Path(name)
    return (
        path.suffix.lower() in CPP | SCRIPTS | {".py"}
        and not EXCLUDED.intersection(part.lower() for part in path.parts[:-1])
        and not name.startswith("src/FrameGen/XeFGExtension/pacing/")
        and not path.is_symlink()
        and path.is_file()
    )


def ranges(diff):
    for match in re.finditer(rb"^@@ -[\d,]+ \+(\d+)(?:,(\d+))? @@", diff, re.MULTILINE):
        start = int(match[1])
        count = int(match[2] or 1)
        if count:
            yield start, start + count - 1


def run(*cmd):
    return subprocess.run(cmd).returncode == 0


def check_paths(name, lines):
    # Test fixtures may intentionally contain local paths for redaction checks.
    if Path(name).stem.lower().endswith("tests"):
        return True
    source = Path(name).read_bytes().splitlines()
    ok = True
    for start, end in lines if lines is not None else [(1, len(source))]:
        for row in range(start, end + 1):
            if re.search(rb'"(?:\()?[a-z]:[\\/]+(?:users|games)[\\/]', source[row - 1], re.I):
                print(f"{name}:{row}: derive installation paths at runtime", file=sys.stderr)
                ok = False
    return ok


def format_file(name, lines, fix):
    if lines == []:
        return True
    if name.lower().endswith(".py"):
        # Bottom first, so inserting lines cannot shift a pending range.
        for span in reversed(lines or [None]):
            region = [f"--range={span[0]}-{span[1] + 1}"] if span else []
            if not run("ruff", "format", *([] if fix else ["--diff"]), *region, "--", name):
                return False
        return True
    regions = [f"--lines={a}:{b}" for a, b in lines or []]
    return run("clang-format", *(["-i"] if fix else ["--dry-run", "--Werror"]), *regions, "--", name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", default="HEAD")
    parser.add_argument("--fix", action="store_true")
    parser.add_argument("--staged", action="store_true")
    args = parser.parse_args()
    if args.staged and args.fix:
        parser.error("Fix the working tree and review it before staging.")
    base = git("rev-parse", "--verify", "--end-of-options", args.base + "^{commit}").decode().strip()
    diff = ["diff", "--no-ext-diff", "--no-textconv", "--find-renames", "--diff-filter=ACMRT"]
    if args.staged:
        diff.append("--cached")
    names = paths(*diff, "--name-only", "-z", base, "--")
    if args.staged:
        unstaged = paths("diff", "--name-only", "-z")
        partial = unstaged & (names | {".clang-format", "ruff.toml"})
        if partial:
            parser.error(f"Unstaged edits would change the check. Review these first: {sorted(partial)}")
    else:
        names.update(paths("ls-files", "-z", "--others", "--exclude-standard"))

    names = sorted(filter(authored, names))
    python = [name for name in names if name.lower().endswith(".py")]
    powershell = [name for name in names if Path(name).suffix.lower() in SCRIPTS]
    passed = True
    if python:
        passed = run("ruff", "check", *(["--fix"] if args.fix else []), "--", *python)
    for name in names:
        if name in powershell:
            continue
        patch = git(*diff, "--unified=0", base, "--", name)
        # New files need complete formatting, including blank lines at EOF.
        lines = None if not patch or b"\nnew file mode " in patch else list(ranges(patch))
        if name.startswith(("src/", "include/")) and Path(name).suffix.lower() in CPP:
            passed &= check_paths(name, lines)
        if not format_file(name, lines, args.fix):
            passed = False
    if powershell:
        passed &= run("pwsh", "-NoProfile", "-File", "tools/quality/scripts.ps1", *powershell)
    if not passed:
        print("Quality checks failed. Run ./tools/Check-CodeQuality.ps1 -Fix and review the diff.", file=sys.stderr)
    else:
        print(f"Checked {len(names)} changed source files.")
    return int(not passed)


if __name__ == "__main__":
    sys.exit(main())
