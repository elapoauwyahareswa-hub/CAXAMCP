"""
Low-level Windows Named Pipe JSON-RPC client for CaxaMcpBridge.dll
running inside CAXA CAPP 2026 (CDRAFT_P.exe).

v2.4.0:
- Auto-discovers CDRAFT_P.exe via env var -> Windows Registry -> standard paths.
- Transparently auto-launches CAXA CAPP 2026 when not running and waits until
  the in-process CaxaMcpBridge Named Pipe is ready to accept commands.
- Prevents duplicate CDRAFT_P.exe launches by checking active processes via
  Win32 Toolhelp32 API (zero external dependencies, zero console flicker).
"""
import ctypes
from ctypes import wintypes
import json
import os
import shutil
import subprocess
import tempfile
import threading
import time
from typing import Any, Dict, List, Optional

try:
    import winreg
except ImportError:  # pragma: no cover
    winreg = None  # type: ignore

PIPE_NAME = r"\\.\pipe\caxa_capp_2026_mcp"
DEFAULT_CAXA_EXE = r"C:\Program Files\CAXA\CAXA CAPP\2026\bin\CDRAFT_P.exe"
CAXA_PROCESS_NAME = "cdraft_p.exe"

_LAUNCH_LOCK = threading.Lock()


class CaxaBridgeError(RuntimeError):
    pass


def _env_bool(name: str, default: bool) -> bool:
    val = os.environ.get(name)
    if val is None or val.strip() == "":
        return default
    return val.strip().lower() not in ("0", "false", "no", "off")


def _env_float(name: str, default: float) -> float:
    val = os.environ.get(name)
    if val is None or val.strip() == "":
        return default
    try:
        return max(1.0, float(val.strip()))
    except ValueError:
        return default


def auto_launch_enabled() -> bool:
    """Whether MCP should automatically start CAXA when the bridge pipe is offline."""
    return _env_bool("CAXA_AUTO_LAUNCH", True)


def default_start_minimized() -> bool:
    """Whether auto-launched CAXA starts minimized (recommended for licensed/dongle installs)."""
    return _env_bool("CAXA_START_MINIMIZED", False)


def default_launch_timeout() -> float:
    """Max seconds to wait for CAXA + CaxaMcpBridge to become ready after launch."""
    return _env_float("CAXA_LAUNCH_TIMEOUT", 45.0)


def _extract_exe_from_command(cmd: str) -> Optional[str]:
    """Extract executable path from a Windows registry shell command string."""
    if not cmd:
        return None
    s = cmd.strip()
    if s.startswith('"'):
        end = s.find('"', 1)
        if end > 1:
            candidate = s[1:end]
            if os.path.isfile(candidate):
                return candidate
    else:
        lower = s.lower()
        idx = lower.find(".exe")
        if idx > 0:
            candidate = s[: idx + 4].strip()
            if os.path.isfile(candidate):
                return candidate
    return None


def find_caxa_exe() -> Optional[str]:
    """Locate CAXA CAPP 2026 CDRAFT_P.exe: env -> registry -> standard paths."""
    # 1. Explicit environment variable override
    env_exe = os.environ.get("CAXA_EXE_PATH", "").strip().strip('"')
    if env_exe and os.path.isfile(env_exe):
        return os.path.abspath(env_exe)

    # 2. Windows Registry lookup (.cxp file association & App Paths)
    if winreg is not None:
        reg_queries = [
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\CDRAFT_P.exe", ""),
            (winreg.HKEY_CURRENT_USER, r"SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\CDRAFT_P.exe", ""),
            (winreg.HKEY_CLASSES_ROOT, r"CAXACAPP.Document\shell\open\command", ""),
            (winreg.HKEY_CLASSES_ROOT, r"CappDoc.Document\shell\open\command", ""),
        ]
        # Also resolve .cxp ProgID dynamically
        try:
            with winreg.OpenKey(winreg.HKEY_CLASSES_ROOT, ".cxp") as k:
                progid, _ = winreg.QueryValueEx(k, "")
                if isinstance(progid, str) and progid.strip():
                    reg_queries.insert(
                        0,
                        (winreg.HKEY_CLASSES_ROOT, rf"{progid.strip()}\shell\open\command", ""),
                    )
        except OSError:
            pass

        for root, subkey, val_name in reg_queries:
            try:
                with winreg.OpenKey(root, subkey) as k:
                    val, _ = winreg.QueryValueEx(k, val_name)
                    if isinstance(val, str):
                        exe = _extract_exe_from_command(val)
                        if exe and os.path.basename(exe).lower() == CAXA_PROCESS_NAME:
                            return os.path.abspath(exe)
            except OSError:
                continue

    # 3. Known default & common Windows install drives
    candidates = [DEFAULT_CAXA_EXE]
    for drive in ("C", "D", "E", "F", "G", "H"):
        candidates.append(rf"{drive}:\Program Files\CAXA\CAXA CAPP\2026\bin\CDRAFT_P.exe")
        candidates.append(rf"{drive}:\CAXA\CAXA CAPP\2026\bin\CDRAFT_P.exe")
    for p in candidates:
        if os.path.isfile(p):
            return os.path.abspath(p)
    return None


def find_caxa_pids() -> List[int]:
    """Return PIDs of all running CDRAFT_P.exe processes via Win32 Toolhelp32."""
    TH32CS_SNAPPROCESS = 0x00000002
    INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

    class PROCESSENTRY32W(ctypes.Structure):
        _fields_ = [
            ("dwSize", wintypes.DWORD),
            ("cntUsage", wintypes.DWORD),
            ("th32ProcessID", wintypes.DWORD),
            ("th32DefaultHeapID", ctypes.POINTER(wintypes.ULONG)),
            ("th32ModuleID", wintypes.DWORD),
            ("cntThreads", wintypes.DWORD),
            ("th32ParentProcessID", wintypes.DWORD),
            ("pcPriClassBase", wintypes.LONG),
            ("dwFlags", wintypes.DWORD),
            ("szExeFile", wintypes.WCHAR * 260),
        ]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    kernel32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    kernel32.Process32FirstW.restype = wintypes.BOOL
    kernel32.Process32FirstW.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
    kernel32.Process32NextW.restype = wintypes.BOOL
    kernel32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]

    snap = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snap == INVALID_HANDLE_VALUE or not snap:
        return []
    pids: List[int] = []
    try:
        pe = PROCESSENTRY32W()
        pe.dwSize = ctypes.sizeof(PROCESSENTRY32W)
        if kernel32.Process32FirstW(snap, ctypes.byref(pe)):
            while True:
                if pe.szExeFile.lower() == CAXA_PROCESS_NAME:
                    pids.append(int(pe.th32ProcessID))
                if not kernel32.Process32NextW(snap, ctypes.byref(pe)):
                    break
    finally:
        kernel32.CloseHandle(snap)
    return pids


def _raw_call_pipe(method: str, params: Optional[Dict[str, Any]] = None, timeout: float = 30.0) -> Dict[str, Any]:
    """Send one JSON-RPC request directly over Named Pipe without auto-launch."""
    payload = json.dumps({"method": method, "params": params or {}}, ensure_ascii=False) + "\n"
    raw_req = payload.encode("utf-8")

    deadline = time.time() + timeout
    last_err: Optional[Exception] = None
    while time.time() < deadline:
        try:
            with open(PIPE_NAME, "r+b", buffering=0) as f:
                f.write(raw_req)
                chunks = []
                while True:
                    data = f.read(65536)
                    if not data:
                        break
                    chunks.append(data)
                    if b"\n" in data:
                        break
            raw_resp = b"".join(chunks).split(b"\n", 1)[0].decode("utf-8", errors="replace").strip()
            if not raw_resp:
                raise CaxaBridgeError("Empty response from CaxaMcpBridge")
            return json.loads(raw_resp)
        except FileNotFoundError as e:
            last_err = e
            time.sleep(0.25)
        except OSError as e:
            # Pipe busy (ERROR_PIPE_BUSY = 231) or momentarily unavailable
            last_err = e
            time.sleep(0.2)
    raise CaxaBridgeError(
        f"无法连接到 CAXA CAPP 2026 桥接插件 ({PIPE_NAME})。"
        f"请确认 CAXA CAPP 2026 已启动且已运行 install.ps1 部署插件。最后错误: {last_err}"
    )


def _prepare_bootstrap_file(caxa_exe: str) -> Optional[str]:
    """
    CAXA 2026 loads CAPP/CAD ICxAddonModule plugins only after opening/creating
    at least one document (ID_CAPP_TMPL / ID_DFT_TMPL). Launching CDRAFT_P.exe
    with no file argument pauses at the interactive 'New Document' dialog.
    Passing a writable temporary copy of CAXA's built-in 331KB Pic1.cxp sample
    skips the 'New Document' modal and triggers CaxaMcpBridge.dll immediately!
    """
    env_boot = os.environ.get("CAXA_BOOTSTRAP_FILE", "").strip().strip('"')
    if env_boot:
        if env_boot.lower() in ("none", "0", "false"):
            return None
        if os.path.isfile(env_boot):
            return os.path.abspath(env_boot)

    # Locate CAXA install root from ...\2026\bin\CDRAFT_P.exe -> ...\2026
    bin_dir = os.path.dirname(os.path.abspath(caxa_exe))
    root_dir = os.path.dirname(bin_dir)
    sample_candidates = [
        os.path.join(root_dir, "Samples", "zh-CN", "Pic1.cxp"),
        os.path.join(root_dir, "Samples", "zh-CN", "S00-000", "HM-00-01-0101.exb"),
    ]
    for src in sample_candidates:
        if os.path.isfile(src):
            ext = os.path.splitext(src)[1]
            dst = os.path.join(tempfile.gettempdir(), f"caxa_mcp_bootstrap{ext}")
            try:
                if not os.path.isfile(dst) or os.path.getsize(dst) != os.path.getsize(src):
                    shutil.copy2(src, dst)
                return dst
            except OSError:
                return src
    return None


def ensure_caxa_running(
    file_to_open: Optional[str] = None,
    wait_seconds: Optional[float] = None,
    minimized: Optional[bool] = None,
) -> Dict[str, Any]:
    """
    Ensure CAXA CAPP 2026 is running and CaxaMcpBridge responds to ping.
    - If bridge is already online: returns immediately (already_running=True).
    - If CDRAFT_P.exe is not running: launches it (passing file_to_open or a tiny
      temp bootstrap .cxp so CAXA skips the 'New' dialog and immediately loads
      CaxaMcpBridge.dll) and polls until bridge comes online or timeout expires.
    - If CDRAFT_P.exe IS already running (e.g. still booting or waiting on a
      trial/license dialog): waits without spawning a duplicate instance and gives
      an actionable diagnostic message if it times out.
    """
    timeout_sec = default_launch_timeout() if wait_seconds is None else max(2.0, float(wait_seconds))
    start_min = default_start_minimized() if minimized is None else bool(minimized)

    # Fast path without acquiring launch lock
    try:
        ping = _raw_call_pipe("ping", timeout=1.2)
        if ping.get("ok"):
            return {
                "ok": True,
                "already_running": True,
                "auto_launched": False,
                "opened_at_launch": "",
                "launch_elapsed_sec": 0.0,
                "caxa_exe": find_caxa_exe() or "",
                "ping": ping,
            }
    except CaxaBridgeError:
        pass

    with _LAUNCH_LOCK:
        # Double-check after acquiring lock
        try:
            ping = _raw_call_pipe("ping", timeout=1.2)
            if ping.get("ok"):
                return {
                    "ok": True,
                    "already_running": True,
                    "auto_launched": False,
                    "opened_at_launch": "",
                    "launch_elapsed_sec": 0.0,
                    "caxa_exe": find_caxa_exe() or "",
                    "ping": ping,
                }
        except CaxaBridgeError:
            pass

        t0 = time.time()
        existing_pids = find_caxa_pids()
        caxa_exe = find_caxa_exe()
        spawned_pid: Optional[int] = None
        launch_doc = ""

        if not existing_pids:
            if not caxa_exe:
                raise CaxaBridgeError(
                    "未检测到运行中的 CAXA CAPP 2026，且自动查找主程序 CDRAFT_P.exe 失败。"
                    "请设置环境变量 CAXA_EXE_PATH 指向 CDRAFT_P.exe 完整路径后重试。"
                )

            args = [caxa_exe]
            if file_to_open:
                abs_f = os.path.abspath(file_to_open)
                if not os.path.exists(abs_f):
                    raise CaxaBridgeError(f"指定的启动打开文件不存在: {abs_f}")
                args.append(abs_f)
                launch_doc = abs_f
            else:
                boot = _prepare_bootstrap_file(caxa_exe)
                if boot:
                    args.append(boot)
                    launch_doc = boot

            startupinfo = None
            creationflags = 0
            if os.name == "nt":
                startupinfo = subprocess.STARTUPINFO()
                startupinfo.dwFlags |= subprocess.STARTF_USESHOWWINDOW
                # SW_SHOWMINNOACTIVE = 7 (minimized without stealing focus); SW_SHOWNORMAL = 1
                startupinfo.wShowWindow = 7 if start_min else 1
                # Prevent inheriting stdio handles (critical for MCP stdio JSON-RPC!)
                # and detach from short-lived parent scripts so CAXA stays alive after script exit.
                creationflags = (
                    getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
                    | getattr(subprocess, "DETACHED_PROCESS", 0)
                )

            try:
                proc = subprocess.Popen(
                    args,
                    cwd=os.path.dirname(caxa_exe),
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    close_fds=True,
                    startupinfo=startupinfo,
                    creationflags=creationflags | getattr(subprocess, "CREATE_BREAKAWAY_FROM_JOB", 0),
                )
            except OSError:
                proc = subprocess.Popen(
                    args,
                    cwd=os.path.dirname(caxa_exe),
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    close_fds=True,
                    startupinfo=startupinfo,
                    creationflags=creationflags,
                )
            spawned_pid = proc.pid

        # Poll Named Pipe until CaxaMcpBridge.dll finishes ICxAddonModule::Initialize
        deadline = t0 + timeout_sec
        while time.time() < deadline:
            try:
                ping = _raw_call_pipe("ping", timeout=1.0)
                if ping.get("ok"):
                    return {
                        "ok": True,
                        "already_running": bool(existing_pids),
                        "auto_launched": spawned_pid is not None,
                        "spawned_pid": spawned_pid,
                        "opened_at_launch": launch_doc,
                        "launch_elapsed_sec": round(time.time() - t0, 2),
                        "caxa_exe": caxa_exe or "",
                        "ping": ping,
                    }
            except CaxaBridgeError:
                pass
            time.sleep(0.5)

        live_pids = find_caxa_pids()
        if live_pids:
            raise CaxaBridgeError(
                f"已检测到 CAXA 进程运行中 (PID={live_pids})，但在 {timeout_sec:.0f} 秒内未等到 CaxaMcpBridge 插件上线。\n"
                f"常见原因：\n"
                f"  1) 当前为试用版或未登录授权，CAXA 启动弹窗正等待人工点击「试用」或登录（正式加密锁版将全程无弹窗自动就绪）；\n"
                f"  2) 若 CAXA 停留在空界面/「新建」对话框，请新建或打开任意 .cxp 文档以触发插件加载；\n"
                f"  3) 尚未执行 install.ps1 注册桥接插件，可检查 bridge\\bridge.log 排查。"
            )
        raise CaxaBridgeError(
            f"已尝试启动 CAXA ({caxa_exe})，但进程未能保持运行且在 {timeout_sec:.0f} 秒内未检测到桥接插件上线，请手动启动 CAXA 检查异常或查看 bridge\\bridge.log。"
        )


def call_bridge(
    method: str,
    params: Optional[Dict[str, Any]] = None,
    timeout: float = 30.0,
    auto_launch: Optional[bool] = None,
    file_to_open: Optional[str] = None,
) -> Dict[str, Any]:
    """
    Send one JSON-RPC request over Named Pipe and return parsed JSON dict.
    If the pipe is offline and auto_launch is enabled (default via CAXA_AUTO_LAUNCH=1),
    automatically starts CAXA CAPP 2026 and waits until the bridge is ready, then executes.
    """
    should_auto = auto_launch_enabled() if auto_launch is None else bool(auto_launch)

    if not should_auto:
        return _raw_call_pipe(method, params, timeout=timeout)

    # Fast initial attempt (1.0s) when CAXA is already running
    try:
        return _raw_call_pipe(method, params, timeout=1.0)
    except CaxaBridgeError:
        pass

    # Not reachable -> auto-launch CAXA and wait until ready
    ensure_caxa_running(file_to_open=file_to_open)

    # Now execute the actual requested method with full requested timeout
    return _raw_call_pipe(method, params, timeout=timeout)
