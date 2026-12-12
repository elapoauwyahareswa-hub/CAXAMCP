"""Offline engineering audit regressions. No CAD session required."""
import hashlib
import tempfile
import json
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "mcp_server"))
import engineering_audit as e


def evidence(**args):
    return dict(schema="shaft-review/1", unit="mm", frame="X+", **args)


class Engineering(unittest.TestCase):
    def test_signed_chain(self):
        variables = {"A": {"value": 10, "dev": [-.1,.2]}, "B": {"value": 6, "dev": [0,.3]},
                     "D": {"value": 30}}
        spec = dict(id="closing", terms=[["D",1],["A",1],["B",-1],["D",-1]], band=[3.6,4.2])
        result = e.chain(variables, spec)
        self.assertEqual((result["limits"],result["status"]), ([3.6,4.2],"CONTAINED"))
        spec["band"][0] = 3.61
        self.assertEqual(e.chain(variables,spec)["status"],"RANGE")
        del variables["B"]["dev"]
        self.assertEqual(e.chain(variables,spec)["status"],"NOMINAL")

    def test_limits(self):
        for bad in (True, float("inf"),float("nan"),None,"2"):
            with self.assertRaises(ValueError):
                e.number(bad)
        with self.assertRaises(ValueError):
            e.pose([0,1,12,30,60])
        with self.assertRaises(ValueError):
            e.unique([{"id":"a"},{"id":"a"}])
        with self.assertRaises(ValueError):
            e.pair([2,1])

    def test_finite(self):
        a = ((0,0,0),(1,0,0),10)
        for b, distance in [(((13,-1,0),(0,1,0),8),3),(((3,2,0),(1,0,0),7),2),
                            (((3,-1,4),(0,1,0),2),4),(((7,0,0),(-1,0,0),2),0)]:
            self.assertAlmostEqual(e.closest(a,b)[0],distance)
            self.assertAlmostEqual(e.closest(b,a)[0],distance)
        self.assertEqual(e.connection(a,((1,2,0),(1,0,0),7),1,1)["result"], "分离或仅相切")
        self.assertEqual(e.connection(a,((5,-5,0),(0,1,0),10),1,3)["result"],"目标孔包住一处完整法截面")
        self.assertEqual(e.connection(a,((11,0,0),(1,0,0),10),1,1)["result"],"需复核")

    def test_compensation(self):
        a = dict(kind="through", id="a", pose=[0,0,10,0,0], depth=20, tool=1, diameter=2, compensation=0)
        b = dict(kind="oblique", id="b", pose=[-6,0,0,90,0], depth=6, tool=1, diameter=2, target="a")
        data = evidence(bores=[a,b])
        self.assertEqual(e.run(data)["coverage"]["paired"],0)
        b["compensation"] = 3
        self.assertEqual(e.run(data,True)["connections"][0]["distance"],3)
        b["compensation"] = 6
        with self.assertRaises(ValueError):
            e.run(data)
        b["compensation"] = 0
        b["target"] = "unknown"
        self.assertEqual(e.run(data)["findings"][0]["rule"], "PAIR-MISSING")

    def test_fixture(self):
        s = dict(op=1,grip_diameter=90,clamp_range=[50,80],supports=[
            dict(journal=1,width=10,x=16),dict(journal=1,x=5,width=10)])
        data=evidence(setups=[s],journal_spans=[[0,20]])
        self.assertCountEqual([v["rule"] for v in e.run(data)["findings"]],["REST-EDGE","REST-DUP","CLAMP"])


    def test_packet(self):
        packet = evidence(variables={"a":{"value":1}},chains=[
            {"id":"demo","terms":[["a",1]],"band":[0,2]}])
        with tempfile.TemporaryDirectory() as d:
            f=Path(d)/"example.json"
            f.write_text(json.dumps(packet),encoding="utf8")
            digest=hashlib.sha256(f.read_bytes()).hexdigest()
            self.assertTrue(e.execute(dict(case_path=str(f),expected_sha256=digest))["ok"])
            self.assertFalse(e.execute(dict(case_path=str(f),expected_sha256="invalid"))["ok"])


if __name__=="__main__":
    unittest.main()
