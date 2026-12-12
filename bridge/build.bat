@echo off
setlocal
cd /d "%~dp0"
if not defined CAXA_DIR set "CAXA_DIR=%ProgramFiles%\CAXA\CAXA CAPP\2026"
if not exist "%CAXA_DIR%\bin\CappService.dll" (
    echo Set CAXA_DIR to the CAPP 2026 installation directory.
    exit /b 1
)
if not exist "%CAXA_DIR%\CRX\lib\CrxEdApi.lib" (
    echo Missing CRX SDK.
    exit /b 1
)
where cl.exe >nul 2>nul || (
    echo Run from an x64 Native Tools Command Prompt for Visual Studio.
    exit /b 1
)
if not exist build mkdir build
set "CRX_DIR=%CAXA_DIR%\CRX"
set "INCLUDE=%CAXA_DIR%\bin;%INCLUDE%"
cl /nologo /O2 /EHsc /MD /DUNICODE /D_UNICODE /I"%CRX_DIR%\inc" /c /Fo:build\mfc_open_helper.obj mfc_open_helper.cpp
if errorlevel 1 exit /b 1
cl /nologo /O2 /EHsc /MD /utf-8 /DUNICODE /D_UNICODE /LD /Ibuild /I"%CAXA_DIR%\bin" /Fo:build\ /Fe:build\CaxaMcpBridge.dll CaxaMcpBridge.cpp build\mfc_open_helper.obj /link /DEF:CaxaMcpBridge.def /LIBPATH:"%CRX_DIR%\lib" CrxEdApi.lib ole32.lib oleaut32.lib user32.lib advapi32.lib
exit /b %errorlevel%
