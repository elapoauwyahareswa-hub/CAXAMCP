from pathlib import Path
from importlib.metadata import files
import shutil
import sys

out = Path("build/release/licenses")
out.mkdir(parents=True, exist_ok=True)
shutil.copyfile(Path(sys.base_prefix) / "LICENSE.txt", out / "Python.txt")
for package, suffix, name in [
    ("pyinstaller", "licenses/COPYING.txt", "PyInstaller"),
    ("pywin32", "licenses/com/License.txt", "PyWin32-COM"),
    ("pywin32", "licenses/win32/License.txt", "PyWin32"),
    ("pywin32", "licenses/pythonwin/License.txt", "PythonWin"),
]:
    path = next(p for p in files(package) if str(p).endswith(suffix))
    shutil.copyfile(path.locate(), out / (name + ".txt"))
shutil.copyfile(Path(__file__).with_name("OpenSSL.txt"), out / "OpenSSL.txt")
