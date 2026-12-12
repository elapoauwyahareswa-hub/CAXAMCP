"""Frozen stdio entry point and opt-in, per-user WorkBuddy integration."""
import ctypes
import json
import os
from pathlib import Path
import sys
import tempfile

NAME = "caxa-capp-2026"


def program_dir():
    return Path(sys.executable).resolve().parent


def server_config():
    exe = program_dir() / "CAXAMCP.exe"
    target = program_dir() / "caxa-dir.txt"
    env = {"PYTHONIOENCODING": "utf-8", "CAXA_AUTO_LAUNCH": "1",
           "CAXA_START_MINIMIZED": "0", "CAXA_LAUNCH_TIMEOUT": "45"}
    if target.is_file():
        env["CAXA_EXE_PATH"] = str(Path(target.read_text("utf-8-sig").strip()) / "bin" / "CDRAFT_P.exe")
    return {"command": str(exe), "args": [], "env": env}


def unique_object(entries):
    obj = dict(entries)
    if len(obj) != len(entries):
        raise ValueError("重复的 JSON 字段")
    return obj


def change_config(path, entry, remove=False):
    # Refuse ambiguous inputs and preserve all other servers and top-level fields.
    if any(p.is_symlink() or p.is_junction() for p in (path, path.parent)):
        raise ValueError("配置位于重定向路径")
    old = path.read_bytes() if path.exists() else None
    if old is None and remove:
        return "absent"
    data = json.loads(old.decode("utf-8-sig"), object_pairs_hook=unique_object) if old is not None else {}
    if not isinstance(data, dict):
        raise ValueError("配置格式无效")
    servers = data.setdefault("mcpServers", {})
    if not isinstance(servers, dict):
        raise ValueError("mcpServers 格式无效")
    if NAME in servers:
        if servers[NAME] != entry:
            return "conflict"
        if not remove:
            return "exists"
        del servers[NAME]
    elif remove:
        return "absent"
    else:
        servers[NAME] = entry
    raw = (json.dumps(data, indent=2, ensure_ascii=False, allow_nan=False) + "\n").encode("utf-8")
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
            tmp = Path(f.name)
            f.write(raw)
        if old is None:
            # Windows rename fails when a destination already exists.
            tmp.rename(path)
        elif path.read_bytes() == old:
            tmp.replace(path)
        else:
            raise ValueError("配置已被其他程序更新")
    finally:
        if tmp:
            tmp.unlink(missing_ok=True)
    return "removed" if remove else "added"


def dialog(text, failed=False):
    if "--quiet" not in sys.argv:
        ctypes.windll.user32.MessageBoxW(None, text, "CAXAMCP", 0x10 if failed else 0x40)


def configure(remove):
    path = Path.home() / ".workbuddy" / "mcp.json"
    owner = path.parent / ".caxamcp-installed"
    if remove and "--owned-only" in sys.argv and not owner.is_file():
        return 0
    try:
        result = change_config(path, server_config(), remove)
        if result == "added":
            owner.touch(exist_ok=True)
        elif remove and result in ("removed", "absent"):
            owner.unlink(missing_ok=True)
    except (ValueError, OSError, UnicodeError):
        dialog("无法安全更新 WorkBuddy 配置，已停止。请检查文件格式和写入权限。\n" + str(path), True)
        return 2
    if result == "conflict":
        dialog("发现不同的同名连接器，已保留原配置。请在 WorkBuddy 中检查 " + NAME +
               " 或按安装目录中的配置示例手动合并。", True)
        return 3
    dialog(("配置项已移除或原本不存在。" if remove else "连接器已配置。") +
           "\n请重新启动 WorkBuddy，检查自定义连接器。\n" + str(path))
    return 0


def check():
    import server
    status = server.execute_tool("caxa_status", {"auto_launch": False})
    online = status.get("bridge_online", False)
    msg = f"Python 服务 {server.SERVER_VERSION} · {len(server.TOOLS)} 个工具\n"
    if online:
        msg += "当前桥接在线，版本 " + str(status.get("bridge_version"))
    else:
        msg += "桥接未连接。请启动 CAXA CAPP 2026 并打开空白 CXP 文档后重试。"
    if "--quiet" in sys.argv:
        print(json.dumps({"version":server.SERVER_VERSION, "tools":len(server.TOOLS),
                          "bridge_online":online, "bridge_version":status.get("bridge_version")}))
    dialog(msg, not online)
    return 0 if online else 1


def main():
    if "--connect" in sys.argv or "--disconnect" in sys.argv:
        return configure("--disconnect" in sys.argv)
    if "--write-template" in sys.argv:
        text = json.dumps({"mcpServers": {NAME: server_config()}}, ensure_ascii=False, indent=2)
        (program_dir() / "workbuddy.example.json").write_text(text + "\n", encoding="utf-8")
        return 0
    if "--check" in sys.argv:
        return check()
    if getattr(sys, "frozen", False):
        # Do not pass PyInstaller's private DLL directory to CAXA on startup.
        ctypes.windll.kernel32.SetDllDirectoryW(None)
    import server
    server.main()
    return 0


if __name__ == "__main__":
    sys.exit(main())
