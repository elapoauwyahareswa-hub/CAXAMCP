"""Read-only packaged build check. No document data logged."""
import json
from pathlib import Path
import os
import subprocess
import sys
import tempfile

def test(exe):
    exe=Path(exe).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        env={k:v for k,v in os.environ.items() if k.upper() not in ('PYTHONPATH','PYTHONHOME','VIRTUAL_ENV')}
        env["PATH"]=os.path.join(os.environ["SystemRoot"],"System32")
        data={"schema":"shaft-review/1","unit":"mm","frame":"模拟坐标",
              "variables":{"a":{"value":2}}, "chains":[{"id":"x","terms":[["a",1]],"band":[1,3]}]}
        f=Path(tmp)/"模拟数据.json"
        f.write_text(json.dumps(data,ensure_ascii=False),encoding='utf8')
        def call(name,**kw):
            return ("tools/call",{"name":name,"arguments":kw})
        requests=[("initialize",{"protocolVersion":"2024-11-05","clientInfo":{"name":"check","version":"1"},"capabilities":{}}),
                  ("tools/list",{}),call("capp_get_sop_guide"),call("capp_audit_engineering",case_path=str(f)),
                  call("caxa_status",auto_launch=False),call("kdb_list_tables",keyword="__TEST__")]
        messages=[json.dumps({"jsonrpc":"2.0","id":i,"method":name,"params":args},ensure_ascii=False) for i,(name,args) in enumerate(requests)]
        p=subprocess.run([str(exe)],input='\n'.join(messages)+'\n',encoding="utf-8",capture_output=True,cwd=tmp,env=env,timeout=40,check=True)
        rows=[json.loads(s) for s in p.stdout.splitlines()]
        assert [r['id'] for r in rows]==list(range(len(requests)))
        tools=rows[1]['result']['tools']
        assert len(tools)==len(set(t["name"] for t in tools))==42
        def payload(i):
            return json.loads(rows[i]['result']['content'][0]['text'])
        assert payload(2)["ok"] and payload(3)["coverage"]["chains"]==1
        print(rows[0]["result"]["serverInfo"],"tools",len(tools),"guide OK, engineering OK")
        print("bridge",payload(4).get("bridge_version"),"optional MDB",payload(5).get("ok"))
        if not payload(5).get("ok"):
            print("KDB status",payload(5).get("error","")[:100])
if __name__=="__main__":
    test(sys.argv[1])
