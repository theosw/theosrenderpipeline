"""Stage the private c15 pack and original 310.9.1 provider with its notice for Universal."""
import argparse
import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory

MANIFEST = Path(__file__).resolve().parents[2] / "package/DLSSG-CompatibilityAssets.json"


def verify(data, asset):
    if len(data) != asset["size"] or hashlib.sha256(data).hexdigest().upper() != asset["sha256"]:
        raise ValueError(f"Size or SHA-256 mismatch for {asset['path']}")


def stage(pack, provider, notice, output, edition):
    manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
    if edition != manifest["edition"]:
        raise ValueError("GTX 10 DLSS-G requires Universal")
    if output.exists():
        raise FileExistsError(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=output.parent) as temp:
        root = Path(temp) / "supplement"
        for source, asset in ((pack, manifest), (provider, manifest["requires"]), (notice, manifest["notice"])):
            data = source.read_bytes()
            verify(data, asset)
            dest = root / asset["path"]
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data)
            verify(dest.read_bytes(), asset)
        root.rename(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pack", type=Path, required=True)
    parser.add_argument("--provider", type=Path, required=True)
    parser.add_argument("--notice", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--edition", choices=["Standard", "Universal"], required=True)
    args = parser.parse_args()
    stage(args.pack, args.provider, args.notice, args.output, args.edition)
