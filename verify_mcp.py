#!/usr/bin/env python3
r"""
CAXA CAPP 2026 MCP Server 端到端自检脚本 (通过真实 MCP stdio 协议测试)
用法: python verify_mcp.py
"""
import json
import os
import subprocess
import sys
import time


class McpStdioClient:
    def __init__(self, server_script: str):
        self.proc = subprocess.Popen(
            [sys.executable, server_script],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            bufsize=1,
        )
        self._id = 0

    def request(self, method: str, params=None):
        self._id += 1
        req = {"jsonrpc": "2.0", "id": self._id, "method": method}
        if params is not None:
            req["params"] = params
        assert self.proc.stdin and self.proc.stdout
        self.proc.stdin.write(json.dumps(req, ensure_ascii=False) + "\n")
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        if not line:
            err = self.proc.stderr.read() if self.proc.stderr else ""
            raise RuntimeError(f"MCP Server EOF while waiting for {method}. stderr={err}")
        return json.loads(line)

    def call_tool(self, name: str, arguments=None):
        resp = self.request("tools/call", {"name": name, "arguments": arguments or {}})
        if "error" in resp:
            raise RuntimeError(f"JSON-RPC error calling {name}: {resp['error']}")
        txt = resp["result"]["content"][0]["text"]
        return json.loads(txt), resp["result"].get("isError", False)

    def close(self):
        try:
            if self.proc.stdin:
                self.proc.stdin.close()
            self.proc.wait(timeout=5)
        except Exception:
            self.proc.kill()


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    server_py = os.path.join(here, "mcp_server", "server.py")
    print(f"[1/5] 启动 MCP Server (stdio): {server_py}", flush=True)
    cli = McpStdioClient(server_py)
    try:
        init = cli.request("initialize", {
            "protocolVersion": "2024-11-05",
            "capabilities": {},
            "clientInfo": {"name": "verify-script", "version": "1.0"},
        })
        info = init["result"]["serverInfo"]
        print(f"      OK -> {info['name']} v{info['version']}", flush=True)

        tools = cli.request("tools/list")["result"]["tools"]
        print(f"[2/5] tools/list 返回 {len(tools)} 个工具: {[t['name'] for t in tools]}", flush=True)

        # caxa_status now auto-launches CAXA if not running (v2.4.0)
        status, is_err = cli.call_tool("caxa_status", {"auto_launch": True, "wait_seconds": 45})
        print(
            f"[3/5] caxa_status -> ok={status.get('ok')}, auto_launched={status.get('auto_launched')}, "
            f"bridge_version={status.get('bridge_version')}, caxa_exe={status.get('caxa_exe')}, "
            f"active={status.get('active_doc_path')}",
            flush=True,
        )
        if is_err or not status.get("ok"):
            print("FAIL: CAXA CAPP 2026 未连接成功!", status)
            sys.exit(1)

        launch_res, lerr = cli.call_tool("caxa_launch")
        assert not lerr and launch_res.get("ok"), f"caxa_launch failed: {launch_res}"
        print(
            f"      caxa_launch -> ok={launch_res.get('ok')}, already_running={launch_res.get('already_running')}, "
            f"elapsed={launch_res.get('launch_elapsed_sec')}s",
            flush=True,
        )

        kdb, kerr = cli.call_tool("kdb_list_tables", {"keyword": "材料"})
        print(f"[4/5] kdb_list_tables('材料') -> ok={kdb.get('ok')}, tables={kdb.get('tables', [])[:5]}", flush=True)

        if "--smoke-clone" in sys.argv:
            i = sys.argv.index("--smoke-clone")
            if len(sys.argv) != i+3:
                raise SystemExit("--smoke-clone <source.cxp> <copy.cxp>")
            src, dst = map(os.path.abspath, sys.argv[i+1:])
            if os.path.exists(dst):
                raise SystemExit("Destination exists")
            cl, cerr = cli.call_tool("caxa_clone_and_open", {"source_path": src, "target_path": dst})
            print(f"[5/5] caxa_clone_and_open -> ok={cl.get('ok')}, path={cl.get('opened_copy')}", flush=True)
        elif status.get("active_doc_path", "").lower().endswith(".cxp"):
            tr, _ = cli.call_tool("capp_get_card_tree")
            tc = tr.get("total_cards", 0)
            target_card = 9 if tc > 9 else 0
            sk, serr = cli.call_tool("capp_get_sketch_entities", {"card_index": target_card})
            print(
                f"[5/5] capp_get_card_tree -> total_cards={tc}; "
                f"capp_get_sketch_entities(card_index={target_card}) -> ok={sk.get('ok')}, block={sk.get('block_name')}, summary={sk.get('summary')}",
                flush=True,
            )
            for d in sk.get("dimensions", [])[:4]:
                print(f"      dim pid={d['pid']} human={d['human_display']!r}", flush=True)
        else:
            print("[5/5] 基础自检全部通过！", flush=True)
    finally:
        cli.close()


if __name__ == "__main__":
    main()
