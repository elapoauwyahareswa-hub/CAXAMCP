"""
Read-only query helper for CAXA CAPP 2026 Knowledge Base (DataBase-CN.mdb)
via Windows built-in ADO/ACE OLEDB (zero extra pip packages needed beyond pywin32,
and falls back gracefully if unavailable).
"""
import os
from typing import Any, Dict, List

from caxa_client import find_caxa_exe, DEFAULT_CAXA_EXE
DEFAULT_MDB = os.getenv("CAXA_MDB_PATH") or os.path.join(
    os.path.dirname(os.path.dirname(find_caxa_exe() or DEFAULT_CAXA_EXE)), "Database", "DataBase-CN.mdb"
)


def _conn_str(mdb_path: str) -> str:
    return f"Provider=Microsoft.ACE.OLEDB.12.0;Data Source={mdb_path};Mode=Read;"


def list_kdb_tables(keyword: str = "", mdb_path: str = DEFAULT_MDB) -> Dict[str, Any]:
    if not os.path.exists(mdb_path):
        return {"ok": False, "error": f"知识库文件不存在: {mdb_path}"}
    try:
        import pythoncom
        import win32com.client
        pythoncom.CoInitialize()
        cat = win32com.client.Dispatch("ADOX.Catalog")
        cat.ActiveConnection = _conn_str(mdb_path)
        tables = [t.Name for t in cat.Tables if t.Type == "TABLE"]
        if keyword:
            kw = keyword.lower()
            tables = [t for t in tables if kw in t.lower()]
        return {"ok": True, "mdb_path": mdb_path, "count": len(tables), "tables": sorted(tables)}
    except Exception as e:
        return {"ok": False, "error": f"读取知识库表列表失败: {e}"}


def query_kdb_table(table_name: str, keyword: str = "", limit: int = 30, mdb_path: str = DEFAULT_MDB) -> Dict[str, Any]:
    if not os.path.exists(mdb_path):
        return {"ok": False, "error": f"知识库文件不存在: {mdb_path}"}
    # Sanitize bracketed table identifier
    safe_tbl = table_name.replace("]", "").replace("[", "")
    try:
        import pythoncom
        import win32com.client
        pythoncom.CoInitialize()
        conn = win32com.client.Dispatch("ADODB.Connection")
        conn.Open(_conn_str(mdb_path))
        rs = win32com.client.Dispatch("ADODB.Recordset")
        rs.Open(f"SELECT TOP 200 * FROM [{safe_tbl}]", conn)
        cols = [rs.Fields(i).Name for i in range(rs.Fields.Count)]
        rows: List[Dict[str, Any]] = []
        kw = keyword.lower().strip()
        while not rs.EOF and len(rows) < limit:
            row = {}
            joined = []
            for i, cname in enumerate(cols):
                val = rs.Fields(i).Value
                sval = "" if val is None else str(val)
                row[cname] = sval
                joined.append(sval.lower())
            if not kw or kw in " ".join(joined):
                rows.append(row)
            rs.MoveNext()
        rs.Close()
        conn.Close()
        return {"ok": True, "table": safe_tbl, "columns": cols, "count": len(rows), "rows": rows}
    except Exception as e:
        return {"ok": False, "error": f"查询知识库表 [{safe_tbl}] 失败: {e}"}
