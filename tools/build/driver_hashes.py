"""Write the DKM checksum list for the exact drivers staged on the ESP."""
import hashlib
import json
import sys
from pathlib import Path


def write_hashes(esp):
    directory = esp / "driver"
    manifest = json.loads((directory / "manifest.json").read_text(encoding="utf-8"))
    lines = []
    for stage in manifest["stages"]:
        for driver in stage["drivers"]:
            name = driver["path"]
            path = esp / name
            if not path.is_file() and driver.get("required") is False:
                print(f"[build] skipping absent optional driver: {name}", file=sys.stderr)
                continue
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            lines.append(f"{digest}  {name}\n")
    (directory / "DRIVER.SHA").write_bytes("".join(lines).encode("utf-8"))
    print(f"[build] DRIVER.SHA: {len(lines)} drivers")


if __name__ == "__main__":
    write_hashes(Path(sys.argv[1]))
