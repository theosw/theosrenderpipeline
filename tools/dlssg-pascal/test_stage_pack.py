"""Exercise Universal staging without including any vendor assets."""
import hashlib
import importlib.util
import json
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("stage_pack", Path(__file__).with_name("stage_pack.py"))
staging = importlib.util.module_from_spec(spec)
spec.loader.exec_module(staging)


class PackagingTests(unittest.TestCase):
    def test_pinned_runtime(self):
        manifest = json.loads(staging.MANIFEST.read_bytes())
        source = staging.MANIFEST.parents[1] / "src/FrameGen"
        contract = (source / "DlssgPascalContract.h").read_text(encoding="utf-8")
        self.assertEqual(manifest["edition"], "Universal")
        self.assertEqual(manifest["architecture"], 61)
        for asset in (manifest, manifest["requires"]):
            self.assertIn(asset["sha256"], contract)
        self.assertEqual(manifest["notice"]["path"], "NVIDIA-LICENSES.txt")

    def test_staging(self):
        manifest = json.loads(staging.MANIFEST.read_bytes())
        with TemporaryDirectory() as folder:
            root = Path(folder)
            inputs = []
            assets = (manifest, manifest["requires"], manifest["notice"])
            for i, asset in enumerate(assets):
                data = f"test input {i}".encode()
                source = root / str(i)
                source.write_bytes(data)
                asset.update(size=len(data), sha256=hashlib.sha256(data).hexdigest().upper())
                inputs.append(source)
            temporary_manifest = root / "manifest.json"
            temporary_manifest.write_text(json.dumps(manifest), encoding="utf-8")
            dest = root / "output"
            with patch.object(staging, "MANIFEST", temporary_manifest):
                with self.assertRaises(ValueError):
                    staging.stage(*inputs, dest, "Standard")
                self.assertFalse(dest.exists())
                for source in inputs:
                    data = source.read_bytes()
                    source.write_bytes(b"X" * len(data))
                    with self.assertRaises(ValueError):
                        staging.stage(*inputs, dest, "Universal")
                    self.assertFalse(dest.exists())
                    source.write_bytes(data)
                staging.stage(*inputs, dest, "Universal")
                for source, asset in zip(inputs, assets):
                    self.assertEqual((dest / asset["path"]).read_bytes(), source.read_bytes())
                with self.assertRaises(FileExistsError):
                    staging.stage(*inputs, dest, "Universal")


if __name__ == "__main__":
    unittest.main()
