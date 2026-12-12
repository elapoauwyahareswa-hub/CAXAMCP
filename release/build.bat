@echo off
setlocal
cd /d "%~dp0.."
if not defined ISCC set "ISCC=%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe"
if not exist "%ISCC%" set "ISCC=%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe"
if not exist "%ISCC%" (
  echo Set ISCC to the full path of the Inno Setup 6 compiler.
  exit /b 1
)
set "PYTHONUTF8=1"
python -c "import sys, struct; assert sys.version_info[:2] == (3,12) and struct.calcsize('P') == 8" || exit /b 1
python -m unittest discover -s tests || exit /b 1
pushd bridge
call build.bat
if errorlevel 1 exit /b 1
popd
python -m PyInstaller --noconfirm --clean --onedir --console --noupx --name CAXAMCP --distpath dist --workpath build\pyi --specpath build\release --paths mcp_server --hidden-import win32timezone --exclude-module tkinter --exclude-module numpy --exclude-module matplotlib --exclude-module IPython --exclude-module pytest --exclude-module pandas --exclude-module PyQt5 --exclude-module PySide6 release\entry.py
if errorlevel 1 exit /b 1
python release\notices.py || exit /b 1
python release\smoke.py dist\CAXAMCP\CAXAMCP.exe || exit /b 1
"%ISCC%" release\setup.iss || exit /b 1
python release\checksum.py || exit /b 1
