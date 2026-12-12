#!/usr/bin/env python3
"""
CAXA CAPP 工艺图表 2026 MCP Server (Zero-Dependency Stdlib Implementation)
=========================================================================
面向 AI Agent设计的 CAXA CAPP 2026 标准化 MCP 服务。
- 零第三方 pip 依赖（仅使用 Python 标准库 + 本机预装 win32com 可选读知识库）
- 支持标准 MCP JSON-RPC 2.0 over stdio
- 内置「人类工程符号 <-> CAXA 原生格式」自动转换（φ/%c、±/%p、°/%d、×/%x、上下公差堆叠）
- 内置防误改原始文件保护 + 失败自愈提示（返回可用列名与下一步操作建议）
"""

import json
import os
import re
import shutil
import subprocess
import sys
import time
import traceback
from typing import Any, Dict, List, Optional

# Ensure sibling modules import cleanly regardless of CWD
_HERE = os.path.dirname(os.path.abspath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

from caxa_client import (
    CaxaBridgeError,
    PIPE_NAME,
    auto_launch_enabled,
    call_bridge,
    default_launch_timeout,
    default_start_minimized,
    ensure_caxa_running,
    find_caxa_exe,
    find_caxa_pids,
)
import engineering_audit
from workflows import WORKFLOW_TOOLS, execute_workflow_tool
from layout_tools import LAYOUT_TOOLS, execute_layout_tool

SERVER_NAME = "caxa-capp-2026-mcp"
SERVER_VERSION = "2.8.6"
PROTOCOL_VERSION = "2024-11-05"


# =============================================================================
# 1. CAXA 原生格式 <-> 人类工程符号 双向自动转换器
# =============================================================================

_STACK_CAXA_RE = re.compile(r"\\D\\H[0-9.]+x;([^;\^]+)\^([^;|]+)(?:\|[a-zA-Z])?;")
_STACK_HUMAN_RE = re.compile(r"\(([+-]?\d+(?:\.\d+)?)/([+-]?\d+(?:\.\d+)?)\)")


def caxa_to_human(text: str) -> str:
    """将 CAXA 原生转义字符转成人类/AI 易读的工程字符串。"""
    if not text:
        return ""
    s = text
    s = _STACK_CAXA_RE.sub(r"(\1/\2)", s)
    s = s.replace("%c", "φ").replace("%C", "φ")
    s = s.replace("%p", "±").replace("%P", "±")
    s = s.replace("%d", "°").replace("%D", "°")
    s = s.replace("%x", "×").replace("%X", "×")
    s = s.replace("%%", "%")
    s = s.replace("^/", " / ").replace("\\P", " | ")
    return s


def human_to_caxa(text: str, convert_stacked_tol: bool = True) -> str:
    """将常见工程符号自动转为 CAXA 原生格式，避免较写错转义符。"""
    if not text:
        return ""
    s = text
    s = s.replace("φ", "%c").replace("Φ", "%c").replace("Ø", "%c").replace("ø", "%c")
    s = s.replace("±", "%p")
    s = s.replace("°", "%d")
    s = s.replace("×", "%x")
    if convert_stacked_tol:
        # 例如 40(+0.04/-0.02) -> 43\D\H0.707107x;+0.076^-0.025|a;
        s = _STACK_HUMAN_RE.sub(r"\\D\\H0.707107x;\1^\2|a;", s)
    return s


def _display_width(s: str) -> int:
    """估算字符串在 CAXA 表格单元格中的半角显示宽度（中文/全角=2，英文/数字=1）。"""
    w = 0
    for ch in s:
        w += 2 if ord(ch) > 127 else 1
    return w


def wrap_caxa_lines(text: str, max_halfwidth: int = 42) -> List[str]:
    """按 CAXA 工艺卡单元格安全宽度（默认 42 半角 ≈ 21 汉字）自动分行，优先在标点处断行且不劈断数字/公差，杜绝多行上下重叠。"""
    break_after = set("、，；。/;,: ")
    lines: List[str] = []
    min_keep_w = max(4, int(max_halfwidth * 0.58))
    for para in text.replace("\r\n", "\n").split("\n"):
        cur = ""
        cur_w = 0
        for ch in para:
            cw = 2 if ord(ch) > 127 else 1
            if cur_w + cw > max_halfwidth and cur:
                # Prefer breaking right after Chinese/ASCII punctuation within the tail window
                split_idx = -1
                prefix_w = 0
                for idx, c in enumerate(cur):
                    prefix_w += 2 if ord(c) > 127 else 1
                    if c in break_after and prefix_w >= min_keep_w and idx < len(cur) - 1:
                        split_idx = idx + 1
                if split_idx > 0:
                    lines.append(cur[:split_idx])
                    rem = cur[split_idx:] + ch
                    cur = rem
                    cur_w = sum(2 if ord(c) > 127 else 1 for c in cur)
                else:
                    lines.append(cur)
                    cur = ch
                    cur_w = cw
            else:
                cur += ch
                cur_w += cw
        if cur or not lines:
            lines.append(cur)
    return lines


def _table_to_rows(tbl: Optional[Dict[str, Any]]) -> Dict[str, Any]:
    """将 C++ 返回的列式表格转换为 AI 最容易理解的行式表格。"""
    if not tbl:
        return {"table_name": "", "columns": [], "rows": []}
    cols = tbl.get("columns", [])
    col_names = [c.get("column_name", "") for c in cols]
    row_map: Dict[int, Dict[str, str]] = {}
    for c in cols:
        cname = c.get("column_name", "")
        for cell in c.get("cells", []):
            r = int(cell.get("row", 0))
            txt = cell.get("text", "")
            if txt != "":
                row_map.setdefault(r, {})[cname] = caxa_to_human(txt)
    rows = [{"row": r, "values": row_map[r]} for r in sorted(row_map.keys())]
    return {
        "table_name": tbl.get("table_name", ""),
        "is_main_table": tbl.get("is_main_table", False),
        "row_count": tbl.get("row_count", 0),
        "columns": col_names,
        "rows": rows,
    }


def _enrich_entities(raw: Dict[str, Any]) -> Dict[str, Any]:
    """给附图实体补充 human_display 字段，方便一眼看懂。"""
    out = dict(raw)
    dims = []
    for d in raw.get("dimensions", []):
        nd = dict(d)
        nd["human_display"] = caxa_to_human(d.get("display", ""))
        dims.append(nd)
    out["dimensions"] = dims

    txts = []
    for t in raw.get("texts", []):
        nt = dict(t)
        nt["human_text"] = caxa_to_human(t.get("text", ""))
        txts.append(nt)
    out["texts"] = txts
    return out


# =============================================================================
# 2. SOP 指南文本（通用文档操作）
# =============================================================================

SOP_GUIDE_TEXT = """# 文档操作
1. 用 caxa_status 核对打开的文档。
2. 使用 caxa_clone_and_open 创建工作副本。
3. 重新核实 doc_index 和 expected_path。
4. 读取卡片树、表结构及附图信息。
5. 在副本上应用明确指定的更改，支持 dry_run 时优先预览。
6. 用 capp_audit_process 检查一致性，复核附图。
7. 经确认后保存，重开核对。关闭文档后重新获取索引。
"""


# =============================================================================
# 3. MCP Tool Definitions (专为AI 优化：中文详细说明 + 调用示例)
# =============================================================================

TOOLS: List[Dict[str, Any]] = [
    {
        "name": "caxa_status",
        "description": (
            "【第一步必调】检查 CAXA CAPP 2026 主程序及 CaxaMcpBridge 插件是否正常运行，"
            "返回插件版本、已打开文档列表和当前活动文档路径。"
            "默认开启 auto_launch=true：若 CAXA 未启动，会自动拉起 CAXA 并等待插件就绪！"
            "若只想被动探测而不启动 CAXA，传 auto_launch=false。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "auto_launch": {
                    "type": "boolean",
                    "description": "当 CAXA 未运行时是否自动拉起并等待插件就绪（默认 true）",
                    "default": True,
                },
                "minimized": {
                    "type": "boolean",
                    "description": "自动拉起时是否最小化启动不抢焦点（正式加密锁版建议 true；试用版建议 false 以显示试用弹窗）",
                },
                "wait_seconds": {
                    "type": "number",
                    "description": "自动拉起后等待插件就绪的最长秒数（默认 45）",
                    "default": 45,
                },
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "caxa_launch",
        "description": (
            "显式拉起（或复用已运行的）CAXA CAPP 2026 并等待 CaxaMcpBridge 插件就绪。"
            "未传 file_to_open 时会自动用内置轻量引导文档跳过「新建」弹窗直接触发插件加载；"
            "若传了 file_to_open 则启动后直接打开该 .cxp/.exb/.dwg 文件。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "file_to_open": {
                    "type": "string",
                    "description": "可选：启动时直接打开的 .cxp / .exb / .dwg 绝对路径",
                },
                "minimized": {
                    "type": "boolean",
                    "description": "是否最小化启动（默认读取环境变量 CAXA_START_MINIMIZED，未设置则为 false）",
                },
                "wait_seconds": {
                    "type": "number",
                    "description": "等待桥接插件就绪的最长秒数（默认 45）",
                    "default": 45,
                },
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "caxa_open_document",
        "description": (
            "在 CAXA CAPP 2026 中打开指定的 .cxp 工艺文件或 .dwg/.exb CAD图纸"
            "（自动抑制缺字形 SHX 弹窗）。注意：如果要基于旧工艺改编新工艺，请优先使用 caxa_clone_and_open！"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "path": {
                    "type": "string",
                    "description": "要打开的文件绝对路径，例如 \"C:\\\\CAXA\\\\work\\\\new_process.cxp\"",
                },
                "new_doc": {
                    "type": "boolean",
                    "description": "是否新建窗口打开（默认 true）",
                    "default": True,
                },
            },
            "required": ["path"],
        },
    },
    {
        "name": "caxa_clone_and_open",
        "description": (
            "【强烈推荐入口】先将原始 .cxp 工艺文件安全复制为新的目标 .cxp 文件，再在 CAXA 2026 中打开该新文件。"
            "确保绝不会意外覆盖原始工艺文件。示例：{\"source_path\": \"C:\\\\CAXA\\\\原工艺.cxp\", \"target_path\": \"C:\\\\CAXA\\\\work\\\\新工艺.cxp\"}"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "source_path": {"type": "string", "description": "原始 .cxp 模板文件绝对路径"},
                "target_path": {"type": "string", "description": "新生成的目标 .cxp 文件绝对路径"},
                "overwrite": {
                    "type": "boolean",
                    "description": "若目标文件已存在是否覆盖（默认 true）",
                    "default": True,
                },
            },
            "required": ["source_path", "target_path"],
        },
    },
    {
        "name": "caxa_save_document",
        "description": (
            "保存当前 CAXA 2026 中的活动文档（支持不关闭 CAXA 直接原位保存已打开的 .cxp，也支持传 path 另存为新路径）。"
            "内置安全锁：禁止直接覆盖路径中含「原始」字样的文件，除非明确传 confirm_overwrite_original=true。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "path": {
                    "type": "string",
                    "description": "可选：另存为的绝对路径；留空或传当前打开路径则自动触发原位保存（不产生多余副本）",
                },
                "doc_index": {
                    "type": "integer",
                    "description": "可选：文档序号（默认 -1 表示当前活动文档）",
                    "default": -1,
                },
                "confirm_overwrite_original": {
                    "type": "boolean",
                    "description": "仅在确实要覆盖含“原始”字样文件时才设为 true（默认 false）",
                    "default": False,
                },
            },
        },
    },
    {
        "name": "caxa_activate_document",
        "description": "在不关闭 CAXA 的情况下，切换当前活动文档标签页（可按 doc_index 或 path 指定）并立即刷新画面。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "doc_index": {"type": "integer", "description": "文档序号（来自 caxa_status 的 documents 列表）"},
                "path": {"type": "string", "description": "可选：按已打开文档的绝对路径匹配"},
            },
        },
    },
    {
        "name": "caxa_close_document",
        "description": "在不关闭 CAXA 主程序的前提下，安全关闭指定的单个文档标签页（先核对路径，默认保护未保存修改，最后核验剩余文档）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "discard_changes": {"type": "boolean", "default": False, "description": "仅在明确要放弃该文件改动时设为 true。"},
                "doc_index": {"type": "integer", "description": "要关闭的文档序号（默认 -1 表示当前活动文档）", "default": -1},
            },
        },
    },
    {
        "name": "caxa_refresh_view",
        "description": "强制刷新当前 CAXA 视图画面，让脚本刚写入的表格/标注修改立即在打开的 CAXA 窗口中可见（各写入接口默认也会自动刷新）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_get_common_info",
        "description": (
            "读取当前 .cxp 工艺文件的公共信息表（产品型号、零部件图号、材料牌号、文件编号、工艺编号、毛坯尺寸、生产线等）。"
            "在调用 capp_set_common_info 之前必须先调用此接口确认准确的字段名。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_set_common_info",
        "description": (
            "批量修改当前 .cxp 工艺文件的公共信息，并可一键同步刷新全部卡片的表头单元格！"
            "示例：{\"updates\": {\"产品型号\": \"MODEL-B\", \"零部件图号\": \"TEST-001\", \"材料牌号\": \"MAT-C\"}, \"sync_cards\": true}"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "updates": {
                    "type": "object",
                    "description": "键值对字典，键必须是 capp_get_common_info 中存在的公共字段名",
                    "additionalProperties": {"type": "string"},
                },
                "sync_cards": {
                    "type": "boolean",
                    "description": "是否同步刷新所有卡片表头中的同名列（强烈建议保持 true）",
                    "default": True,
                },
                "auto_convert_symbols": {
                    "type": "boolean",
                    "description": "是否自动将 φ/±/°/× 转为 CAXA 格式（默认 true）",
                    "default": True,
                },
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["updates"],
        },
    },
    {
        "name": "capp_get_card_tree",
        "description": (
            "获取当前 .cxp 工艺文件的全部卡片目录树（含封面、工艺流程图、全部工序指导卡及续页/工艺附图），"
            "返回每张卡片的 card_index、card_id、name、template_name、工序号、工序名称、设备型号。"
            "所有单卡操作都以这里的 card_index 作为定位依据。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "filter_keyword": {
                    "type": "string",
                    "description": "可选：按名称、工序号或工序名称过滤卡片（留空返回全部）",
                },
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_get_card_schema",
        "description": (
            "查看指定卡片（card_index）的表格结构：表头所有列名与示例值、正文所有表名及列名列表。"
            "写入卡片单元格前如果不确定列名，必须先调用此工具。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "卡片序号（来自 capp_get_card_tree）"},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index"],
        },
    },
    {
        "name": "capp_read_card",
        "description": (
            "读取指定卡片的表头字段和全部正文表格数据（按行整理并自动将 CAXA 转义符显示为人类可读符号）。"
            "修改流程图或工序指导卡前，请先调用此工具查看准确的行号 row 与列名 column_name。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "卡片序号（来自 capp_get_card_tree）"},
                "include_empty": {"type": "boolean", "description": "是否包含空单元格（默认 false）", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index"],
        },
    },
    {
        "name": "capp_write_cells",
        "description": (
            "批量写入指定卡片的表头或正文表格单元格。"
            "table_name 填 \"__HEAD__\" 改表头（row 填 0），填 \"__MAIN__\" 改主表正文（或填具体表名）。"
            "可直接写 φ、±、°、× 等符号（auto_convert_symbols=true 时自动转 CAXA 编码）。"
            "示例：{\"card_index\": 42, \"edits\": [{\"table_name\": \"__MAIN__\", \"column_name\": \"工步内容\", \"row\": 2, \"text\": \"示例文本\"}]}"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "目标卡片序号"},
                "edits": {
                    "type": "array",
                    "description": "要写入的单元格修改列表",
                    "items": {
                        "type": "object",
                        "properties": {
                            "table_name": {
                                "type": "string",
                                "description": "\"__HEAD__\"（表头）、\"__MAIN__\"（正文主表）或具体表名",
                                "default": "__HEAD__",
                            },
                            "column_name": {"type": "string", "description": "准确列名，如 \"工序名称\"、\"工步内容\"、\"工艺装备\""},
                            "row": {"type": "integer", "description": "行号（表头一般为 0，正文行号从 capp_read_card 获取）", "default": 0},
                            "text": {"type": "string", "description": "要写入的新文本"},
                            "use_format": {"type": "boolean", "description": "是否按 CAXA 富文本格式解析写入（含上下偏差堆叠时设为 true，普通文字 false）", "default": False},
                        },
                        "required": ["column_name", "text"],
                    },
                },
                "auto_convert_symbols": {
                    "type": "boolean",
                    "description": "自动转换 φ/±/°/×（默认 true）",
                    "default": True,
                },
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index", "edits"],
        },
    },
    {
        "name": "capp_write_wrapped_lines",
        "description": (
            "【防文字重叠专用写接口】向工艺卡正文表格的某列（如“工步内容”）写入长文本时，"
            "按 CAXA 单元格安全行宽（默认 42 半角 ≈ 21 个汉字）自动拆分成多行连续写入 start_row, start_row+1...，"
            "并可在首行同步写入工步号与工艺装备，彻底避免 CAXA 单行塞入长文本导致的上下行重叠！"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "目标卡片序号"},
                "table_name": {"type": "string", "default": "__MAIN__"},
                "column_name": {"type": "string", "default": "工步内容"},
                "start_row": {"type": "integer", "description": "起始行号"},
                "text": {"type": "string", "description": "要写入的完整段落文本（支持 \\n 手动换行）"},
                "max_halfwidth": {"type": "integer", "description": "单行最大半角宽度，工步内容默认 42（约 21 汉字）", "default": 42},
                "step_no": {"type": "string", "description": "可选：同时在 start_row 写入工步号（续行自动留空）"},
                "equipment": {"type": "string", "description": "可选：同时在 start_row 写入工艺装备"},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index", "start_row", "text"],
        },
    },
    {
        "name": "capp_add_table_rows",
        "description": "【谨慎使用】尝试在可动态扩展表格中插行。注意：CAXA 固定版面 A4/A3 工艺卡（如固定 17 行工序指导卡）禁止动态插行，默认受安全保护拦截；请把工步控制在卡片物理行数内或写入续页。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "目标卡片序号"},
                "table_name": {"type": "string", "description": "默认 \"__MAIN__\" 表示正文主表", "default": "__MAIN__"},
                "at_row": {"type": "integer", "description": "插入位置行号", "default": 0},
                "count": {"type": "integer", "description": "插入行数", "default": 1},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index"],
        },
    },
    {
        "name": "capp_rename_card",
        "description": "修改指定卡片的卡片名称（工艺树中显示的卡片名）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "目标卡片序号"},
                "new_name": {"type": "string", "description": "新卡片名称"},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index", "new_name"],
        },
    },
    {
        "name": "capp_move_card",
        "description": (
            "物理调整工艺卡片在左侧工艺树中的排列顺序（支持前移 prev、后移 next、移到目标卡之前 before、移到目标卡之后 after、或两卡直接对调 swap）。"
            "注意：建议对主工序卡片执行换序，换序后请重新调用 capp_get_card_tree 获取最新 card_index。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "要移动的源卡片序号（0 开始）"},
                "action": {
                    "type": "string",
                    "enum": ["prev", "next", "before", "after", "swap"],
                    "description": "移动方式：prev(前移一位) / next(后移一位) / before(移至 target 之前) / after(移至 target 之后) / swap(与 target 互换位置)",
                },
                "target_card_index": {
                    "type": "integer",
                    "description": "当 action 为 before / after / swap 时必填：目标卡片序号",
                },
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index", "action"],
        },
    },
    {
        "name": "capp_switch_card",
        "description": "在 CAXA CAPP 2026 界面中切换到指定卡片（用于人工核对或截图检查）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "目标卡片序号"},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index"],
        },
    },
    {
        "name": "capp_get_sketch_entities",
        "description": (
            "【修改工序附图核心读接口】读取指定卡片（Paper Space）内的全部矢量 CAD 标注与注释实体："
            "包括 dimensions（尺寸标注，含 pid、base_value、text、tol、tol_up/tol_down、note_text、human_display、坐标 x/y）、"
            "texts（图面文字说明）、roughness（表面粗糙度）、geotols（形位公差）。"
            "修改任何附图尺寸前，必须先调用本接口拿到目标实体的精确 pid！"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "工序附图卡片序号（来自 capp_get_card_tree）"},
                "filter_text": {"type": "string", "description": "可选：只返回包含该关键字的标注/文字"},
                "max_items": {"type": "integer", "description": "最大返回条数（默认 500）", "default": 500},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index"],
        },
    },
    {
        "name": "capp_update_sketch_entities",
        "description": (
            "【修改工序附图核心写接口】批量修改指定卡片附图中的尺寸标注、上下公差、文字说明、粗糙度、形位公差。"
            "强烈建议先调 capp_get_sketch_entities 拿到 pid 后按 pid 精准修改！"
            "自动转换符号：你可以直接写 \"φ10.0±0.1\" 或 \"40(+0.04/-0.02)\" 或 \"R5.2±0.2\"，系统会自动转为 CAXA 原生格式！\n"
            "常见改法示例：\n"
            "1) 改带独立数值公差的尺寸：{\"pid\": 1234, \"kind\": \"dimension\", \"base_value\": \"10.0\", \"tol_up\": 0.1, \"tol_down\": -0.1}\n"
            "2) 改文字覆盖型尺寸并清旧公差：{\"pid\": 1234, \"kind\": \"dimension\", \"base_value\": \"40(+0.04/-0.02)\", \"text\": \"40(+0.04/-0.02)\", \"clear_tol\": true}\n"
            "3) 改图面技术要求文字：{\"pid\": 5678, \"kind\": \"text\", \"text\": \"示例注释\"}\n"
            "4) 改形位公差值/基准：{\"pid\": 9012, \"kind\": \"geotol\", \"val1\": \"0.03\", \"datum1\": \"B-C\"}\n"
            "5) 批量关键字替换：{\"old_text\": \"DEMO-OLD\", \"new_text\": \"TEST-001\"}"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "目标工序附图卡片序号"},
                "edits": {
                    "type": "array",
                    "description": "修改指令数组",
                    "items": {
                        "type": "object",
                        "properties": {
                            "pid": {"type": "integer", "description": "实体唯一 PID（推荐，来自 capp_get_sketch_entities）"},
                            "kind": {
                                "type": "string",
                                "enum": ["any", "dimension", "text", "roughness", "geotol"],
                                "default": "any",
                            },
                            "match_text": {"type": "string", "description": "不传 pid 时可按原文本匹配"},
                            "substring": {"type": "boolean", "default": False},
                            "base_value": {"type": "string", "description": "尺寸主值（支持 φ、±、(+a/-b) 自动转换）"},
                            "text": {"type": "string", "description": "尺寸覆盖文字 或 文字实体的新内容"},
                            "prefix": {"type": "string", "description": "尺寸前缀（如 φ、6×）"},
                            "postfix": {"type": "string", "description": "尺寸后缀"},
                            "note_text": {"type": "string", "description": "尺寸旁注说明"},
                            "clear_tol": {"type": "boolean", "description": "清除尺寸自带的旧偏差对象（当把公差直接写进 base_value/text 时建议设为 true）"},
                            "tol_up": {"type": "number", "description": "直接修改尺寸数值上偏差（如 0.1）"},
                            "tol_down": {"type": "number", "description": "直接修改尺寸数值下偏差（如 -0.1）"},
                            "txt_height": {"type": "number", "description": "可选：强制指定该尺寸标注的字高(mm)，如 2.5 或 3.35"},
                            "auto_fix_scale": {"type": "boolean", "description": "自动修复旧图纸遗留的 10× 异常字高样式（默认 true，强烈建议保持 true）", "default": True},
                            "caxa_format": {"type": "string", "description": "文字实体的 CAXA 富文本格式串"},
                            "up_val": {"type": "string", "description": "粗糙度上方数值"},
                            "down_val": {"type": "string", "description": "粗糙度下方数值"},
                            "val1": {"type": "string", "description": "形位公差数值（如 0.03）"},
                            "datum1": {"type": "string", "description": "形位公差第一基准（如 B-C）"},
                            "datum2": {"type": "string", "description": "形位公差第二基准"},
                            "geotol_row": {"type": "integer", "description": "形位公差第几行（从 0 开始）", "default": 0},
                            "old_text": {"type": "string", "description": "替换模式：要查找的旧子串"},
                            "new_text": {"type": "string", "description": "替换模式：替换后的新子串"},
                        },
                    },
                },
                "auto_convert_symbols": {
                    "type": "boolean",
                    "description": "是否自动把 φ/±/°/×/(+a/-b) 转为 CAXA 原生格式（默认 true）",
                    "default": True,
                },
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index", "edits"],
        },
    },
    {
        "name": "capp_batch_replace",
        "description": (
            "一键全文件批量查找替换（同时覆盖公共信息、全部卡片表格单元格、全部工序附图尺寸标注与文字）。"
            "适合全局替换零件图号、产品型号、文件编号等。示例：{\"rules\": [{\"old\": \"DEMO-OLD\", \"new\": \"TEST-001\"}]}"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "rules": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "properties": {
                            "old": {"type": "string"},
                            "new": {"type": "string"},
                        },
                        "required": ["old", "new"],
                    },
                },
                "include_common": {"type": "boolean", "default": True},
                "include_cells": {"type": "boolean", "default": True},
                "include_entities": {"type": "boolean", "default": True},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["rules"],
        },
    },
    {
        "name": "kdb_list_tables",
        "description": "列出 CAXA 工艺知识库（DataBase-CN.mdb）中的数据表（如设备库、刀具库、材料库、量具库），支持按关键字过滤。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "keyword": {"type": "string", "description": "可选：按中文/英文关键字过滤表名，如 \"材料\"、\"设备\"、\"刀具\""},
            },
        },
    },
    {
        "name": "kdb_query",
        "description": "只读查询 CAXA 工艺知识库指定表中的记录（支持关键字过滤与限制条数）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "table_name": {"type": "string", "description": "表名（来自 kdb_list_tables）"},
                "keyword": {"type": "string", "description": "可选：在各列中搜索包含该关键字的行"},
                "limit": {"type": "integer", "description": "最大返回条数（默认 30）", "default": 30},
            },
            "required": ["table_name"],
        },
    },
    {
        "name": "capp_get_sop_guide",
        "description": "获取文档副本操作与检查流程。",
        "inputSchema": {
            "type": "object",
            "properties": {},
        },
    },
] + WORKFLOW_TOOLS + LAYOUT_TOOLS + [engineering_audit.TOOL]

for _tool in TOOLS:
    _props = _tool["inputSchema"].get("properties", {})
    if "doc_index" in _props:
        _props["expected_path"] = {"type":"string","description":"多文档建议传目标完整路径。执行前与 doc_index 交叉核验，漂移时拒绝操作。"}


# =============================================================================
# 4. Tool Execution Dispatcher (含自愈错误引导)
# =============================================================================

def _convert_edit_item(item: Dict[str, Any], auto_conv: bool) -> Dict[str, Any]:
    out = dict(item)
    if not auto_conv:
        return out
    for k in ("base_value", "prefix", "postfix", "note_text", "caxa_format"):
        if k in out and isinstance(out[k], str):
            out[k] = human_to_caxa(out[k], convert_stacked_tol=True)
    if "text" in out and isinstance(out["text"], str):
        # For plain text entities vs dimension text: convert symbols; stacked tol only if (+a/-b) pattern
        out["text"] = human_to_caxa(out["text"], convert_stacked_tol=True)
    return out


def _find_open_doc_by_path(abs_path: str, require_cards: bool = False) -> Optional[Dict[str, Any]]:
    """Find an already-open document matching abs_path (case-insensitive) in live CAXA."""
    norm = os.path.normcase(os.path.abspath(abs_path))
    docs_res = call_bridge("list_documents", timeout=5.0, auto_launch=False)
    for d in docs_res.get("documents", []):
        dp = d.get("path", "")
        if dp and os.path.normcase(os.path.abspath(dp)) == norm:
            if not require_cards or int(d.get("card_count", 0)) > 0:
                return d
    return None


def _ensure_and_open_document(path: str, new_doc: bool = True) -> Dict[str, Any]:
    """
    Open `path` inside CAXA with full CAPP card tree loaded — WITHOUT closing CAXA!
    1. If CAXA is offline & auto-launch is enabled: boots CAXA directly with `path`.
    2. If CAXA is online: calls Bridge v2.4.1 `open_document`, which activates an
       existing tab if already open or opens a real native MDI tab in-process via
       MFC `CWinApp::OpenDocumentFile()` (100% full CAPP card tree, single process!).
    """
    abs_path = os.path.abspath(path)
    is_cxp = abs_path.lower().endswith(".cxp")

    bridge_online = False
    try:
        p0 = call_bridge("ping", timeout=0.8, auto_launch=False)
        bridge_online = bool(p0.get("ok"))
    except CaxaBridgeError:
        bridge_online = False

    if not bridge_online and auto_launch_enabled():
        launch = ensure_caxa_running(file_to_open=abs_path)
        hit = _find_open_doc_by_path(abs_path, require_cards=is_cxp)
        if hit is not None:
            return {
                "ok": True,
                "path": hit.get("path", abs_path),
                "title": hit.get("title", os.path.basename(abs_path)),
                "doc_index": hit["index"],
                "card_count": hit.get("card_count", 0),
                "auto_launched": launch.get("auto_launched", False),
                "launch_elapsed_sec": launch.get("launch_elapsed_sec", 0.0),
                "opened_at_launch": True,
                "open_mode": "cold_launch_direct",
            }

    return call_bridge("open_document", {"path": abs_path, "new_doc": new_doc, "mfc_open": True}, timeout=60.0)


def execute_tool(name: str, args: Dict[str, Any]) -> Dict[str, Any]:
    if "expected_path" in args:
        expected = args["expected_path"]
        if not isinstance(expected, str) or not os.path.isabs(expected):
            return {"ok":False, "error":"expected_path 必须是完整路径"}
        status = call_bridge("list_documents", {}, auto_launch=False)
        idx = int(args.get("doc_index", -1))
        candidates = [d for d in status.get("documents", []) if d.get("path") and
                      os.path.normcase(os.path.abspath(d["path"])) == os.path.normcase(os.path.abspath(expected))]
        if len(candidates) != 1 or (idx != -1 and candidates[0]["index"] != idx):
            return {"ok":False,"error":"文档索引与路径不匹配或路径不唯一，已拒绝操作。请重新查询 caxa_status。"}
        args = dict(args, doc_index=candidates[0]["index"])
    if name == "capp_get_sop_guide":
        return {"ok": True, "sop_guide": SOP_GUIDE_TEXT}

    if name == "caxa_launch":
        file_to_open = args.get("file_to_open")
        wait_seconds = args.get("wait_seconds")
        minimized = args.get("minimized")
        if file_to_open:
            abs_f = os.path.abspath(file_to_open)
            if not os.path.exists(abs_f):
                return {"ok": False, "error": f"指定的启动打开文件不存在: {abs_f}"}
            file_to_open = abs_f
        launch = ensure_caxa_running(
            file_to_open=file_to_open,
            wait_seconds=wait_seconds,
            minimized=minimized,
        )
        ping = launch.get("ping", {})
        # If CAXA was already running and user asked to open a specific file, open it now
        if file_to_open and launch.get("already_running"):
            active = os.path.abspath(ping.get("active_doc_path", "")) if ping.get("active_doc_path") else ""
            if not active or os.path.normcase(active) != os.path.normcase(file_to_open):
                call_bridge("open_document", {"path": file_to_open, "new_doc": True}, timeout=60.0, auto_launch=False)
                ping = call_bridge("ping", timeout=5.0, auto_launch=False)
        docs = call_bridge("list_documents", timeout=10.0, auto_launch=False)
        return {
            "ok": bool(ping.get("ok")),
            "already_running": launch.get("already_running", False),
            "auto_launched": launch.get("auto_launched", False),
            "launch_elapsed_sec": launch.get("launch_elapsed_sec", 0.0),
            "opened_at_launch": launch.get("opened_at_launch", ""),
            "caxa_exe": launch.get("caxa_exe", ""),
            "bridge_version": ping.get("bridge_version"),
            "pipe": PIPE_NAME,
            "active_doc_path": ping.get("active_doc_path", ""),
            "documents": docs.get("documents", []),
        }

    if name == "caxa_status":
        want_auto = args.get("auto_launch", True) and auto_launch_enabled()
        if want_auto:
            launch = ensure_caxa_running(
                wait_seconds=args.get("wait_seconds"),
                minimized=args.get("minimized"),
            )
            ping = launch.get("ping", {})
            docs = call_bridge("list_documents", timeout=10.0, auto_launch=False)
            return {
                "ok": bool(ping.get("ok")),
                "bridge_online": True,
                "already_running": launch.get("already_running", False),
                "auto_launched": launch.get("auto_launched", False),
                "launch_elapsed_sec": launch.get("launch_elapsed_sec", 0.0),
                "caxa_exe": launch.get("caxa_exe", ""),
                "bridge_version": ping.get("bridge_version"),
                "pipe": PIPE_NAME,
                "active_doc_path": ping.get("active_doc_path", ""),
                "documents": docs.get("documents", []),
                "next_action": "若需基于旧工艺改编新工艺，请调用 caxa_clone_and_open 复制一份新文件再编辑。",
            }
        # Passive check without launching CAXA
        try:
            ping = call_bridge("ping", timeout=1.5, auto_launch=False)
            docs = call_bridge("list_documents", timeout=5.0, auto_launch=False)
            return {
                "ok": bool(ping.get("ok")),
                "bridge_online": True,
                "auto_launched": False,
                "caxa_exe": find_caxa_exe() or "",
                "bridge_version": ping.get("bridge_version"),
                "pipe": PIPE_NAME,
                "active_doc_path": ping.get("active_doc_path", ""),
                "documents": docs.get("documents", []),
                "next_action": "若需基于旧工艺改编新工艺，请调用 caxa_clone_and_open 复制一份新文件再编辑。",
            }
        except CaxaBridgeError:
            pids = find_caxa_pids()
            return {
                "ok": False,
                "bridge_online": False,
                "process_running": bool(pids),
                "pids": pids,
                "caxa_exe": find_caxa_exe() or "",
                "pipe": PIPE_NAME,
                "auto_launch_config": auto_launch_enabled(),
                "next_action": "CAXA 当前未就绪。请调用 caxa_launch() 或 caxa_status(auto_launch=true) 自动拉起并等待就绪。",
            }

    if name == "caxa_open_document":
        path = os.path.abspath(args["path"])
        if not os.path.exists(path):
            return {"ok": False, "error": f"文件不存在: {path}", "next_action": "请检查文件路径拼写。"}
        return _ensure_and_open_document(path, new_doc=args.get("new_doc", True))

    if name == "caxa_clone_and_open":
        src = os.path.abspath(args["source_path"])
        dst = os.path.abspath(args["target_path"])
        if not os.path.exists(src):
            return {"ok": False, "error": f"源工艺文件不存在: {src}"}
        if os.path.normcase(src) == os.path.normcase(dst):
            return {"ok": False, "error": "target_path 不能与 source_path 相同！请指定一个新文件路径。"}
        if os.path.exists(dst) and not args.get("overwrite", True):
            return {"ok": False, "error": f"目标文件已存在且 overwrite=false: {dst}"}
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst)
        res = _ensure_and_open_document(dst, new_doc=True)
        res["cloned_from"] = src
        res["opened_copy"] = dst
        res["next_action"] = "新工艺副本已安全打开！下一步请调用 capp_get_common_info 和 capp_get_card_tree。"
        return res

    if name in ("caxa_save_document", "caxa_close_document"):
        before = call_bridge("list_documents", {})
        if not before.get("ok"):
            return before
        docs = before["documents"]
        idx = int(args.get("doc_index", -1))
        target = next((d for d in docs if (d["is_active"] if idx == -1 else d["index"] == idx)), None)
        if not target:
            return {"ok": False, "error": "目标文档不存在，请刷新 caxa_status。"}
        path = target.get("path") or ""
        def key(s):
            return os.path.normcase(os.path.abspath(s)) if s else ""
        p = {"doc_index": target["index"], "expected_path": path}
        if name == "caxa_close_document":
            from collections import Counter
            if not path or sum(key(d["path"]) == key(path) for d in docs) != 1:
                return {"ok": False, "error": "文档路径不唯一或为空，取消关闭。"}
            p["discard_changes"] = bool(args.get("discard_changes", False))
            res = call_bridge("close_document", p, timeout=10.0)
            if not res.get("ok"):
                return res
            expected = Counter(key(d["path"]) for d in docs if d != target)
            for _ in range(36):
                time.sleep(0.12)
                current = call_bridge("list_documents", {}, auto_launch=False)
                if not current.get("ok"):
                    return current
                remaining = Counter(key(d["path"]) for d in current["documents"])
                if remaining == expected:
                    return dict(res, closed=True, verified=True)
                if expected - remaining:
                    break
            return {"ok": False, "closed": False, "error": "关闭后标签页列表与预期不符，停止后续操作。", "path": path}

        save_path = args.get("path") or path
        if not save_path:
            return {"ok": False, "error": "未命名文档需指定另存路径。"}
        if "原始" in os.path.basename(save_path) and not args.get("confirm_overwrite_original", False):
            return {"ok": False, "error": f"安全保护拦截：禁止直接覆盖含“原始”字样的文件 ({save_path})！"}
        if any(d != target and key(d["path"]) == key(save_path) for d in docs):
            return {"ok": False, "error": "目标路径已由另一个打开的文档占用，未保存。"}
        p["path"] = os.path.abspath(save_path)
        res = call_bridge("save_document", p, timeout=60.0)
        if res.get("ok") and (key(res.get("saved_path")) != key(save_path) or not os.path.isfile(save_path)):
            return {"ok": False, "error": "未在指定路径确认保存结果。"}
        return res

    if name == "caxa_activate_document":
        p: Dict[str, Any] = {}
        if "doc_index" in args and args["doc_index"] is not None:
            p["doc_index"] = int(args["doc_index"])
        if args.get("path"):
            p["path"] = os.path.abspath(args["path"])
        return call_bridge("activate_document", p, timeout=10.0)

    if name == "caxa_close_document":
        res = call_bridge(
            "close_document",
            {"doc_index": args.get("doc_index", -1), "mfc_close": True, "force": False},
            timeout=10.0,
        )
        if res.get("closed"):
            time.sleep(0.35)
        return res

    if name == "caxa_refresh_view":
        return call_bridge("refresh_view", {"doc_index": args.get("doc_index", -1)}, timeout=10.0)

    if name == "capp_get_common_info":
        raw = call_bridge("get_common_info", {"doc_index": args.get("doc_index", -1)})
        if not raw.get("ok"):
            return raw
        ci = raw.get("common_info", {})
        non_empty = {k: caxa_to_human(v) for k, v in ci.items() if v != ""}
        return {
            "ok": True,
            "non_empty_fields": non_empty,
            "all_field_names": list(ci.keys()),
            "next_action": "如需修改，请用以上 all_field_names 中的精确字段名调用 capp_set_common_info。",
        }

    if name == "capp_set_common_info":
        auto_conv = args.get("auto_convert_symbols", True)
        updates = {}
        for k, v in args.get("updates", {}).items():
            updates[k] = human_to_caxa(str(v), convert_stacked_tol=False) if auto_conv else str(v)
        return call_bridge(
            "set_common_info",
            {
                "updates": updates,
                "sync_cards": args.get("sync_cards", True),
                "doc_index": args.get("doc_index", -1),
            },
            timeout=60.0,
        )

    if name == "capp_get_card_tree":
        raw = call_bridge("get_card_tree", {"doc_index": args.get("doc_index", -1)})
        if not raw.get("ok"):
            return raw
        kw = (args.get("filter_keyword") or "").strip()
        cards = raw.get("cards", [])
        if kw:
            cards = [
                c for c in cards
                if kw in str(c.get("name", ""))
                or kw in str(c.get("工序号", ""))
                or kw in str(c.get("工序名称", ""))
                or kw in str(c.get("template_name", ""))
            ]
        return {"ok": True, "total_cards": raw.get("total_cards", len(cards)), "returned": len(cards), "cards": cards}

    if name == "capp_get_card_schema":
        return call_bridge(
            "get_card_schema",
            {"card_index": int(args["card_index"]), "doc_index": args.get("doc_index", -1)},
        )

    if name == "capp_read_card":
        raw = call_bridge(
            "get_card_data",
            {
                "card_index": int(args["card_index"]),
                "include_empty": bool(args.get("include_empty", False)),
                "doc_index": args.get("doc_index", -1),
            },
        )
        if not raw.get("ok"):
            return raw
        return {
            "ok": True,
            "meta": raw.get("meta"),
            "header": _table_to_rows(raw.get("header_table")),
            "body_tables": [_table_to_rows(bt) for bt in raw.get("body_tables", [])],
        }

    if name == "capp_write_cells":
        auto_conv = args.get("auto_convert_symbols", True)
        edits = []
        layout_warnings = []
        for ed in args.get("edits", []):
            item = {k:v for k,v in ed.items() if k in ("table_name","column_name","row","text","use_format")}
            raw_txt = item.get("text", "")
            if isinstance(raw_txt, str) and item.get("table_name", "__HEAD__") != "__HEAD__":
                col_n = item.get("column_name", "")
                dw = _display_width(raw_txt)
                if col_n == "工步内容" and dw > 46:
                    layout_warnings.append(
                        f"row={item.get('row',0)} 【工步内容】显示宽度={dw} 超过单行安全上限 46（约23汉字），"
                        "CAXA 中可能出现上下行重叠！建议拆分为连续多行或改用 capp_write_wrapped_lines。"
                    )
            if auto_conv and isinstance(item.get("text"), str):
                item["text"] = human_to_caxa(item["text"], convert_stacked_tol=bool(item.get("use_format", False)))
            edits.append(item)
        res = call_bridge(
            "write_card_cells",
            {
                "card_index": int(args["card_index"]),
                "edits": edits,
                "doc_index": args.get("doc_index", -1),
            },
        )
        if layout_warnings:
            res["layout_warnings"] = layout_warnings
        if res.get("failures"):
            res["next_action"] = "部分单元格写入失败，请查看 failures 中的 available_columns 修正列名后重试。"
        return res

    if name == "capp_write_wrapped_lines":
        tbl = args.get("table_name", "__MAIN__")
        col = args.get("column_name", "工步内容")
        start_row = int(args["start_row"])
        max_hw = int(args.get("max_halfwidth", 42))
        lines = wrap_caxa_lines(str(args["text"]), max_halfwidth=max_hw)
        edits = []
        for idx, ln in enumerate(lines):
            r = start_row + idx
            edits.append({
                "table_name": tbl,
                "column_name": col,
                "row": r,
                "text": human_to_caxa(ln, convert_stacked_tol=False),
            })
            if "step_no" in args and args["step_no"] is not None:
                edits.append({
                    "table_name": tbl,
                    "column_name": "工步号",
                    "row": r,
                    "text": str(args["step_no"]) if idx == 0 else "",
                })
            if idx == 0 and args.get("equipment"):
                edits.append({
                    "table_name": tbl,
                    "column_name": "工艺装备",
                    "row": r,
                    "text": human_to_caxa(str(args["equipment"]), convert_stacked_tol=False),
                })
        res = call_bridge(
            "write_card_cells",
            {"card_index": int(args["card_index"]), "edits": edits, "doc_index": args.get("doc_index", -1)},
        )
        res["lines_written"] = len(lines)
        res["next_row"] = start_row + len(lines)
        res["wrapped_lines"] = lines
        return res

    if name == "capp_add_table_rows":
        return call_bridge(
            "add_table_rows",
            {
                "card_index": int(args["card_index"]),
                "table_name": args.get("table_name", "__MAIN__"),
                "at_row": int(args.get("at_row", 0)),
                "count": int(args.get("count", 1)),
                "doc_index": args.get("doc_index", -1),
            },
        )

    if name == "capp_rename_card":
        return call_bridge(
            "rename_card",
            {
                "card_index": int(args["card_index"]),
                "new_name": str(args["new_name"]),
                "doc_index": args.get("doc_index", -1),
            },
        )

    if name == "capp_move_card":
        p = {
            "card_index": int(args["card_index"]),
            "action": str(args["action"]),
            "doc_index": args.get("doc_index", -1),
        }
        if "target_card_index" in args and args["target_card_index"] is not None:
            p["target_card_index"] = int(args["target_card_index"])
        res = call_bridge("move_card", p, timeout=15.0)
        if res.get("ok"):
            res["next_action"] = "卡片顺序已物理调整并刷新视图；后续操作请重新调用 capp_get_card_tree 获取最新 card_index。"
        return res

    if name == "capp_switch_card":
        return call_bridge(
            "switch_card",
            {"card_index": int(args["card_index"]), "doc_index": args.get("doc_index", -1)},
        )

    if name == "capp_get_sketch_entities":
        raw = call_bridge(
            "get_card_entities",
            {
                "card_index": int(args["card_index"]),
                "filter_text": args.get("filter_text", ""),
                "max_items": int(args.get("max_items", 500)),
                "doc_index": args.get("doc_index", -1),
            },
        )
        if not raw.get("ok"):
            return raw
        return _enrich_entities(raw)

    if name == "capp_update_sketch_entities":
        auto_conv = args.get("auto_convert_symbols", True)
        edits = [_convert_edit_item(e, auto_conv) for e in args.get("edits", [])]
        res = call_bridge(
            "update_card_entities",
            {
                "card_index": int(args["card_index"]),
                "edits": edits,
                "doc_index": args.get("doc_index", -1),
            },
        )
        if res.get("ok"):
            for a in res.get("audit", []):
                if "new_text" in a:
                    a["human_new_text"] = caxa_to_human(a["new_text"])
                if "new_base_value" in a:
                    a["human_new_base_value"] = caxa_to_human(a["new_base_value"])
        return res

    if name == "capp_batch_replace":
        return call_bridge(
            "batch_replace_all",
            {
                "rules": args.get("rules", []),
                "include_common": bool(args.get("include_common", True)),
                "include_cells": bool(args.get("include_cells", True)),
                "include_entities": bool(args.get("include_entities", True)),
                "doc_index": args.get("doc_index", -1),
            },
            timeout=90.0,
        )

    if name == "kdb_list_tables":
        from kdb_reader import list_kdb_tables
        res = list_kdb_tables(keyword=(args.get("keyword") or "").strip())
        if res.get("ok"):
            res["tables"] = res.get("tables", [])[:200]
        return res

    if name == "kdb_query":
        from kdb_reader import query_kdb_table
        return query_kdb_table(
            args["table_name"],
            keyword=args.get("keyword") or "",
            limit=int(args.get("limit", 30)),
        )

    if name == "capp_audit_engineering":
        return engineering_audit.execute(args)
    wf_res = execute_workflow_tool(name, args, caxa_to_human, human_to_caxa, _display_width)
    if wf_res is not None:
        return wf_res

    ck_res = execute_layout_tool(name, args, caxa_to_human, human_to_caxa, wrap_caxa_lines, _display_width)
    if ck_res is not None:
        return ck_res

    return {"ok": False, "error": f"未知工具名: {name}"}


# =============================================================================
# 5. MCP JSON-RPC 2.0 Stdio Server Loop
# =============================================================================

def _send_json(obj: Dict[str, Any]) -> None:
    line = json.dumps(obj, ensure_ascii=False) + "\n"
    sys.stdout.write(line)
    sys.stdout.flush()


def handle_mcp_message(msg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
    msg_id = msg.get("id")
    method = msg.get("method", "")
    params = msg.get("params") or {}

    # Notifications have no id -> no response required
    if msg_id is None and method.startswith("notifications/"):
        return None

    if method == "initialize":
        return {
            "jsonrpc": "2.0",
            "id": msg_id,
            "result": {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {
                    "tools": {"listChanged": False},
                    "prompts": {"listChanged": False},
                },
                "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
                "instructions": (
                    "这是 CAXA CAPP 工艺图表 2026 的本地自动化 MCP 服务（v2.8.6）。"
                    "先用 caxa_status 核对文档并在副本上编辑，传 expected_path 防止改错文件。附图重排用 capp_optimize_sketch_layout、调序用 capp_reorder_operations、写表用 capp_batch_fill_process_table、"
                    "表格消重叠用 capp_optimize_table_layout、批量改图号用 capp_batch_update_drawing_info；复杂任务可先调 capp_get_sop_guide 获取完整 7 步 SOP，完成后调 caxa_save_document 原位保存。"
                ),
            },
        }

    if method == "ping":
        return {"jsonrpc": "2.0", "id": msg_id, "result": {}}

    if method == "tools/list":
        return {"jsonrpc": "2.0", "id": msg_id, "result": {"tools": TOOLS}}

    if method == "prompts/list":
        return {
            "jsonrpc": "2.0",
            "id": msg_id,
            "result": {
                "prompts": [
                    {
                        "name": "author_new_process_from_existing",
                        "description": "标准 7 步 SOP：基于现有 CAXA 工艺文件 (.cxp) 改编新零件工艺文件",
                        "arguments": [
                            {"name": "source_cxp", "description": "现有工艺文件绝对路径", "required": True},
                            {"name": "target_cxp", "description": "目标新工艺文件绝对路径", "required": True},
                        ],
                    }
                ]
            },
        }

    if method == "prompts/get":
        pargs = params.get("arguments") or {}
        src = pargs.get("source_cxp", "<原工艺.cxp>")
        dst = pargs.get("target_cxp", "<新工艺.cxp>")
        return {
            "jsonrpc": "2.0",
            "id": msg_id,
            "result": {
                "description": "CAXA CAPP 2026 拿现有工艺改编新工艺 SOP",
                "messages": [
                    {
                        "role": "user",
                        "content": {
                            "type": "text",
                            "text": f"请先调用 caxa_clone_and_open(source_path={src!r}, target_path={dst!r})，然后严格按以下 SOP 执行：\n\n{SOP_GUIDE_TEXT}",
                        },
                    }
                ],
            },
        }

    if method == "tools/call":
        tname = params.get("name", "")
        targs = params.get("arguments") or {}
        try:
            result = execute_tool(tname, targs)
            is_err = not bool(result.get("ok", True))
            return {
                "jsonrpc": "2.0",
                "id": msg_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps(result, ensure_ascii=False, indent=2)}],
                    "isError": is_err,
                },
            }
        except CaxaBridgeError as e:
            err_payload = {
                "ok": False,
                "error": str(e),
                "next_action": (
                    "MCP 已尝试自动检测/拉起 CAXA CAPP 2026。若当前为试用版/授权登录弹窗，请点选「试用」或完成登录后重试；"
                    "若未部署插件，请运行 install.ps1。"
                ),
            }
            return {
                "jsonrpc": "2.0",
                "id": msg_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps(err_payload, ensure_ascii=False, indent=2)}],
                    "isError": True,
                },
            }
        except Exception as e:
            err_payload = {
                "ok": False,
                "error": f"{type(e).__name__}: {e}",
                "traceback": traceback.format_exc()[-1000:],
            }
            return {
                "jsonrpc": "2.0",
                "id": msg_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps(err_payload, ensure_ascii=False, indent=2)}],
                    "isError": True,
                },
            }

    return {
        "jsonrpc": "2.0",
        "id": msg_id,
        "error": {"code": -32601, "message": f"Method not found: {method}"},
    }


def main() -> None:
    # Ensure UTF-8 stdio on Windows
    if hasattr(sys.stdin, "reconfigure"):
        sys.stdin.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")

    for raw_line in sys.stdin:
        line = raw_line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except json.JSONDecodeError as e:
            _send_json({"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": f"Parse error: {e}"}})
            continue
        resp = handle_mcp_message(msg)
        if resp is not None:
            _send_json(resp)


if __name__ == "__main__":
    main()
