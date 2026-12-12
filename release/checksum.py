"""Hash the actual setup executable for release verification."""
import hashlib
from pathlib import Path
import re

folder = Path(__file__).resolve().parent
version = re.search(r'#define ReleaseVersion "([^"]+)"', (folder / "setup.iss").read_text("utf-8-sig"))[1]
exe = folder.parent / "dist" / "setup" / f"CAXAMCP-{version}-Windows-x64-Setup.exe"
digest = hashlib.sha256(exe.read_bytes()).hexdigest()
exe.with_name("SHA256SUMS.txt").write_text(f"{digest}  {exe.name}\n", encoding="ascii")
print(digest, exe.name)
