"""Render both Limine config locations for a dual-guest ESP."""
from pathlib import Path
import sys


def configure(esp):
    preferred = esp / "limine" / "limine.conf"
    lines = preferred.read_text(encoding="utf-8").splitlines()
    if sum(line.startswith("/") for line in lines) != 1:
        raise ValueError("Expected a single Limine boot entry")
    modules = {
        "windows:ovmf-code": "OVMF_CODE_4M.fd",
        "windows:ovmf-vars": "OVMF_VARS_4M.fd",
        "windows:esp": "windows-esp.img",
    }
    for name, filename in modules.items():
        path = f"boot/windows-vm/{filename}"
        if (esp / path).stat().st_size == 0:
            raise ValueError(f"Empty Windows module: {path}")
        tag = f"module_cmdline: {name}"
        directive = f"module_path: boot():/{path}"
        hits = [i for i, line in enumerate(lines) if line.strip() == tag]
        if not hits:
            lines.extend([f"    {directive}", f"    {tag}"])
        elif len(hits) != 1 or hits[0] == 0 or lines[hits[0]-1].strip() != directive:
            raise ValueError(f"Unexpected or duplicate Limine module: {name}")
    config = ("\n".join(lines) + "\n").encode()
    preferred.write_bytes(config)
    (esp / "limine.conf").write_bytes(config)


if __name__ == "__main__":
    configure(Path(sys.argv[1]))
