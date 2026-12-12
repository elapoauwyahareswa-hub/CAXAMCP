"""Public build checks with synthetic inputs only."""
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "mcp_server"))
import server
import workflows
from process_audit import Review, validate


class PublicBuild(unittest.TestCase):
    def test_tool_registry(self):
        names = {t["name"] for t in server.TOOLS}
        self.assertEqual(len(names), 42)
        self.assertEqual(len(names), len(server.TOOLS))
        self.assertIn("capp_audit_engineering", names)
        self.assertIn("capp_audit_process", names)
        for tool in server.TOOLS:
            self.assertEqual(tool["inputSchema"]["type"], "object")

    def test_constraints(self):
        controls = {"part_numbers":["A"], "equipment":{"1":"X"}}
        validate(controls)
        warnings = []
        review = Review(controls, [], warnings)
        review.card(0, {"工序号":(0,"1"),"零部件图号":(0,"B"),"设备型号":(0,"Y")}, {}, str)
        self.assertEqual(review.finish()["controls_not_seen"], [])
        self.assertCountEqual([x["rule"] for x in warnings],["PART-HEADER","EQUIPMENT"])
        with self.assertRaises(ValueError):
            validate({"unknown":1})

    def test_readonly(self):
        def read(method, args, **kwargs):
            if method == "get_card_tree":
                return {"ok":True,"cards":[{"card_index":0,"name":"A"}]}
            if method == "get_common_info":
                return {"ok":True,"common_info":{}}
            if method == "get_card_data":
                return {"ok":True,"header":{"rows":[]},"body_tables":[]}
            self.fail(method)
        with patch.object(workflows, "call_bridge", read), patch.object(
                workflows, "_run_sync_process_flow", return_value={"ok":True}):
            result = workflows.execute_workflow_tool("capp_audit_process", {}, str, str, len)
            self.assertTrue(result["ok"], result)
            self.assertEqual(result["coverage"]["cards_read"],1)


if __name__ == "__main__":
    unittest.main()
