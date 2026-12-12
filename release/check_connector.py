"""Exercise the installer helper using an isolated temporary profile."""
import os,json,sys,tempfile,subprocess
from pathlib import Path
p=Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as td:
    env={**os.environ,"USERPROFILE":td}
    cfg=Path(td)/".workbuddy"/"mcp.json"
    cfg.parent.mkdir()
    def run(arg,code=0):
        assert subprocess.run([str(p),*arg.split(),"--quiet"],env=env,timeout=10).returncode==code
    orig={"mcpServers":{"demo":{"args":["text"]}},"中文":True}
    cfg.write_text(json.dumps(orig),encoding='utf8')
    run("--connect")
    t=json.loads((p.parent/"workbuddy.example.json").read_text('utf8'))
    name="caxa-capp-2026"
    expect=t["mcpServers"][name]
    assert Path(expect["env"]["CAXA_EXE_PATH"]).exists()
    assert Path(expect["command"])==p
    assert json.loads(cfg.read_text("utf8"))["mcpServers"][name]==expect
    run("--connect")
    run("--disconnect --owned-only")
    assert json.loads(cfg.read_text("utf8"))==orig
    for txt,rc in [('{"mcpServers":{"caxa-capp-2026":{"command":"old"}}}',3),('{"unfinished":',2),('{"mcpServers":{},"mcpServers":{}}',2)]:
        cfg.write_text(txt,encoding='utf8')
        run("--connect",rc)
        assert cfg.read_text("utf8")==txt
    print("Template, existing connectors, idempotency, removal, conflicts and malformed JSON OK")
