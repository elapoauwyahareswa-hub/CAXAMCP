"""
High-frequency CAPP process-engineering productivity & repetitive-labor tools
for CAXA CAPP 2026 MCP Server (v2.8.5).

Covers:
  1. capp_flip_sketch_orientation  - 调整大小头方位（附图镜像翻转 + 同步互换指导卡左右方位词）
  2. capp_reorder_operations       - 一键更改工艺顺序（物理移卡 + 改工序号 + 同步流程图 + 重编页码）
  3. capp_batch_update_drawing_info- 一键批量修改图号/型号/文件号/材料/毛坯（全书联动 + dry_run）
  4. capp_batch_update_header_field- 批量修改全书表头/设备/工装/签审栏（支持条件筛选）
  5. capp_batch_update_dimensions  - 批量修改/收严/偏置附图尺寸与公差（支持尺寸 delta_mm 偏置）
  6. capp_sync_process_flow        - 一键同步工序卡 → 过程流程图
  7. capp_renumber_pages           - 一键重编全书页码（总页数/第几页/工序内共几页第几页）
  8. capp_audit_process            - 一键全书工艺体检与防错审计（旧图号残留/超宽重叠/一致性）
  9. capp_delete_card              - 删除指定工艺卡片（可选删后自动重编页码）
 10. capp_export_summary           - 一键导出全书工艺摘要（Markdown / JSON / CSV）
"""
import csv
from process_audit import CONTROL_SCHEMA, Review, interval, validate
import json
import os
import re
from typing import Any, Callable, Dict, List, Optional, Tuple

from caxa_client import call_bridge

_NOMINAL_KEYS = ("main_dia_nom", "pin_dia_nom", "thrust_width_nom")


def _dimension_label(display: str, note: str) -> str:
    """The note can include a different finished diameter. Only read the actual dimension."""
    label = display.removesuffix(note).strip() if note else display.strip()
    return label.partition("φ")[2] if "φ" in label else label


def _read_deviations(label: str) -> Optional[Tuple[float, float]]:
    """Parse an explicit tolerance immediately following a nominal. Never infer missing deviations."""
    label = re.sub(r"\s+", "", label).lstrip("（(").replace("−", "-")
    symmetric = re.match(r"±(\d+(?:\.\d+)?)", label)
    if symmetric:
        value = float(symmetric.group(1))
        return value, -value
    pair = re.match(r"([+-]\d+(?:\.\d+)?|0)(?:/([+-]?\d+(?:\.\d+)?)|([+-]\d+(?:\.\d+)?))", label)
    if pair:
        return float(pair.group(1)), float(pair.group(2) or pair.group(3))
    return None


# Direction phrase swap pairs for horizontal (大头↔小头) orientation flip
_HORIZ_SWAP_PAIRS: List[Tuple[str, str]] = [
    ("大头朝左", "大头朝右"),
    ("小头朝左", "小头朝右"),
    ("大头在左", "大头在右"),
    ("小头在左", "小头在右"),
    ("大头向左", "大头向右"),
    ("小头向左", "小头向右"),
    ("法兰端朝左", "法兰端朝右"),
    ("法兰端在左", "法兰端在右"),
    ("前端朝左", "前端朝右"),
    ("后端朝左", "后端朝右"),
    ("左端面", "右端面"),
    ("左侧面", "右侧面"),
]


def _swap_direction_phrases(text: str) -> Tuple[str, List[str]]:
    """Atomically swap paired left<->right phrases without double-swapping."""
    if not text:
        return text, []
    out = text
    hits: List[str] = []
    placeholders: List[Tuple[str, str]] = []
    for idx, (a, b) in enumerate(_HORIZ_SWAP_PAIRS):
        pa = f"\x00SWAPA_{idx}\x00"
        pb = f"\x00SWAPB_{idx}\x00"
        if a in out:
            out = out.replace(a, pa)
            placeholders.append((pa, b))
            hits.append(f"{a}->{b}")
        if b in out:
            out = out.replace(b, pb)
            placeholders.append((pb, a))
            hits.append(f"{b}->{a}")
    for ph, repl in placeholders:
        out = out.replace(ph, repl)
    return out, hits


def _is_flow_card(card: Dict[str, Any]) -> bool:
    nm = str(card.get("name", "")) + " " + str(card.get("template_name", ""))
    return ("流程" in nm) or ("过程卡" in nm and "工序" not in nm)


def _is_cover_card(card: Dict[str, Any]) -> bool:
    nm = str(card.get("name", "")) + " " + str(card.get("template_name", ""))
    return ("封皮" in nm) or ("封面" in nm)


def _is_sketch_card(card: Dict[str, Any]) -> bool:
    nm = str(card.get("name", "")) + " " + str(card.get("template_name", ""))
    return ("附图" in nm) or ("简图" in nm)


def _extract_head_cells(raw_card: Dict[str, Any], caxa_to_human: Callable[[str], str]) -> Dict[str, Tuple[int, str]]:
    """Return {col_name: (row, human_text)} for header table."""
    out: Dict[str, Tuple[int, str]] = {}
    htbl = raw_card.get("header_table") or {}
    for col in htbl.get("columns", []):
        cname = col.get("column_name", "")
        if not cname:
            continue
        cells = col.get("cells", [])
        if not cells:
            out[cname] = (0, "")
            continue
        picked = cells[0]
        for c in cells:
            if c.get("text", "") != "":
                picked = c
                break
        out[cname] = (int(picked.get("row", 0)), caxa_to_human(picked.get("text", "")))
    return out


# =============================================================================
# Tool Definitions (10 high-frequency productivity tools)
# =============================================================================

WORKFLOW_TOOLS: List[Dict[str, Any]] = [
    {
        "name": "capp_flip_sketch_orientation",
        "description": (
            "【调整大小头方位一键全自动（直接传 op_no 即可！）】一键镜像翻转工序附图中的工件轮廓、尺寸标注与符号（自动排除 A4 卡片边框与表头，绝不翻坏表框！），"
            "支持左右镜像（horizontal：大头↔小头互换）、上下镜像（vertical）、180° 旋转（rotate_180）及整体平移（translate）。"
            "默认同时开启：① sync_instruction_card=true 自动互换指导卡中的「大头朝左↔大头朝右」等装夹方位词；"
            "② auto_relayout=true 翻转后自动按主视图放大圈位置重排局部放大图（A/B 自动换边对齐）并自动消除翻转导致的尺寸与粗糙度符号遮挡！用户说“把第30序大小头反过来”只需一次调用即可完美收官。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "op_no": {"type": "string", "description": "推荐直接传工序号，如 '30'（自动定位该工序附图，无需手查 card_index；与 card_index/card_indices 任选其一）"},
                "card_index": {"type": "integer", "description": "单个目标附图卡片序号（若误传指导卡序号会自动跳转到配对附图）"},
                "card_indices": {
                    "type": "array",
                    "items": {"type": "integer"},
                    "description": "可选：批量翻转多张附图卡片序号列表，如 [9, 13, 18]",
                },
                "mode": {
                    "type": "string",
                    "enum": ["horizontal", "vertical", "rotate_180", "translate"],
                    "description": "变换模式：horizontal(左右镜像调大小头，默认) / vertical(上下镜像) / rotate_180(旋转180°) / translate(平移)",
                    "default": "horizontal",
                },
                "sync_instruction_card": {
                    "type": "boolean",
                    "description": "左右翻转时是否自动同步互换对应工序指导卡中「大头朝左↔大头朝右」「小头朝左↔小头朝右」等方位词（默认 true）",
                    "default": True,
                },
                "auto_relayout": {
                    "type": "boolean",
                    "description": "翻转后是否自动执行主视图放大圈匹配重排与防遮挡优化（默认 true，确保翻转后放大图自动换边且无尺寸/粗糙度遮挡！）",
                    "default": True,
                },
                "exclude_notes": {
                    "type": "boolean",
                    "description": "是否跳过“技术要求/注：/长说明”等独立文字块以防被镜像移动（默认 true）",
                    "default": True,
                },
                "include_dimensions": {"type": "boolean", "default": True},
                "include_texts": {"type": "boolean", "default": True},
                "bbox": {
                    "type": "array",
                    "items": {"type": "number"},
                    "description": "可选：[min_x, min_y, max_x, max_y] 仅翻转该矩形区域内的实体（如只翻某个局部剖视图）",
                },
                "dx": {"type": "number", "description": "仅 mode=translate 时有效：X 方向平移量 (mm)", "default": 0},
                "dy": {"type": "number", "description": "仅 mode=translate 时有效：Y 方向平移量 (mm)", "default": 0},
                "dry_run": {"type": "boolean", "description": "true 仅预览将翻转的实体数量、包围盒和文字改动，不写入", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_reorder_operations",
        "description": (
            "【更改工艺顺序一键全联动】物理移动或对调工序卡片（自动连带该工序的全部续页与附图一起整体移动），"
            "并可一键联动：① 按映射改写工序号与卡片名（op_no_mapping）；② 同步刷新前页「过程流程图」（sync_process_flow）；"
            "③ 自动重编全书页码（renumber_pages）。支持直接传工序号（如 op_no='330', target_op_no='340'）或 card_index！"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "源主工序卡片序号（与 op_no 二选一）"},
                "op_no": {"type": "string", "description": "源工序号，如 \"330\"（自动定位对应主工序卡）"},
                "action": {
                    "type": "string",
                    "enum": ["swap", "before", "after", "prev", "next"],
                    "description": "调序方式：swap(与目标工序互换) / before(移至目标前) / after(移至目标后) / prev(前移一位) / next(后移一位)",
                    "default": "swap",
                },
                "target_card_index": {"type": "integer", "description": "目标主工序卡片序号（与 target_op_no 二选一）"},
                "target_op_no": {"type": "string", "description": "目标工序号，如 \"340\""},
                "op_no_mapping": {
                    "type": "object",
                    "description": "仅用户明确要求重新编号时填写。普通调序请省略。工序号映射，如 {\"330\": \"340\", \"340\": \"330\"}（自动更新表头工序号及卡片显示名）",
                    "additionalProperties": {"type": "string"},
                },
                "sync_process_flow": {"type": "boolean", "description": "是否自动同步更新前页过程流程图顺序（默认 true）", "default": True},
                "renumber_pages": {"type": "boolean", "description": "是否自动重编全书总页数与页码（默认 true）", "default": True},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["action"],
        },
    },
    {
        "name": "capp_batch_update_drawing_info",
        "description": (
            "【批量修改图号/型号/文件号专用】一键完成新产品换号全书同步："
            "同时更新公共信息表、刷新全书全部卡片表头、并按旧→新映射批量替换所有表格正文（含流程图/BOM/工步）与工序附图注释中的旧图号/旧型号/旧文件号。"
            "支持 dry_run=true 先预览待改项，杜绝漏改残留！"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "old_part_no": {"type": "string", "description": "旧零部件图号（用于全文替换），如 \"DEMO-OLD\""},
                "new_part_no": {"type": "string", "description": "新零部件图号，如 \"TEST-001\""},
                "old_model": {"type": "string", "description": "旧产品型号，如 \"MODEL-A\""},
                "new_model": {"type": "string", "description": "新产品型号，如 \"MODEL-B\""},
                "old_doc_no": {"type": "string", "description": "旧文件编号"},
                "new_doc_no": {"type": "string", "description": "新文件编号"},
                "old_process_no": {"type": "string", "description": "旧工艺编号"},
                "new_process_no": {"type": "string", "description": "新工艺编号"},
                "new_part_name": {"type": "string", "description": "可选：新零部件名称"},
                "new_material": {"type": "string", "description": "可选：新材料牌号，如 \"MAT-A\""},
                "new_blank_size": {"type": "string", "description": "可选：新毛坯尺寸，如 \"SIZE-A\""},
                "extra_replacements": {
                    "type": "array",
                    "description": "可选：额外成对替换规则 [{\"old\": \"...\", \"new\": \"...\"}]",
                    "items": {
                        "type": "object",
                        "properties": {"old": {"type": "string"}, "new": {"type": "string"}},
                        "required": ["old", "new"],
                    },
                },
                "include_sketches": {"type": "boolean", "description": "是否同步替换工序附图中的文字/标注（默认 true）", "default": True},
                "dry_run": {"type": "boolean", "description": "true 仅预览将要执行的公共信息与替换规则，不写入", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_batch_update_header_field",
        "description": (
            "【批量修改表头/设备/工装/签审栏】一次性批量修改全书（或按工序号/模板名/旧值筛选的卡片）表头字段，"
            "典型用途：批量更换某型号机床（如 MACHINE-A→MACHINE-B）、批量填编制/审核/校核/日期、批量更新产线或夹具编号。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "updates": {
                    "type": "object",
                    "description": "要写入的表头键值对，如 {\"设备型号\": \"MACHINE-B\", \"编制\": \"DEMO\"}",
                    "additionalProperties": {"type": "string"},
                },
                "card_indices": {"type": "array", "items": {"type": "integer"}, "description": "可选：仅作用于指定卡片序号列表"},
                "op_nos": {"type": "array", "items": {"type": "string"}, "description": "可选：仅作用于指定工序号列表，如 [\"20\", \"60\", \"120\"]"},
                "template_keyword": {"type": "string", "description": "可选：仅作用于模板名/卡片名含该关键字的卡片，如 \"指导卡\""},
                "match_field": {"type": "string", "description": "可选：条件过滤列名，如 \"设备型号\""},
                "match_value": {"type": "string", "description": "可选：仅修改 match_field 当前值包含该字符串的卡片，如 \"MACHINE-A\""},
                "dry_run": {"type": "boolean", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["updates"],
        },
    },
    {
        "name": "capp_batch_update_dimensions",
        "description": (
            "【批量修改/收严/偏置附图尺寸与公差】跨一张或多DEMO序附图批量查找并更新尺寸标注（自动启用 10× 异常字号修复）：\n"
            "1) 批量改值/改圆角：如所有 \"R4(+0.5/0)\" → \"R5(+0.5/0)\"；\n"
            "2) 批量收严公差：如匹配 \"φ10.0\" 统一设 tol_up=0.05, tol_down=-0.05；\n"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_indices": {
                    "type": "array",
                    "items": {"type": "integer"},
                    "description": "目标附图卡片序号列表；留空则自动扫描全书全部工艺附图卡片",
                },
                "match_text": {"type": "string", "description": "按尺寸人类显示文本包含该子串匹配，如 \"R4(+0.5/0)\" 或 \"φ10.0\""},
                "match_regex": {"type": "string", "description": "可选：按正则表达式匹配 human_display"},
                "replace_old": {"type": "string", "description": "替换模式：要被替换的子串（如 \"R4\"）"},
                "replace_new": {"type": "string", "description": "替换模式：替换后的子串（如 \"R5\"）"},
                "new_base_value": {"type": "string", "description": "整值改写模式：新的尺寸文本（支持 φ/±/°/×/(+a/-b)）"},
                "delta_mm": {"type": "number", "description": "数值偏置模式：对尺寸主数值加减的毫米量（如 -0.2 表示减 0.2mm 偏置）"},
                "tol_up": {"type": "number", "description": "可选：批量设置新上偏差"},
                "tol_down": {"type": "number", "description": "可选：批量设置新下偏差"},
                "clear_tol": {"type": "boolean", "default": False},
                "auto_fix_scale": {"type": "boolean", "default": True},
                "dry_run": {"type": "boolean", "description": "true 仅返回命中的所有标注与修改前后预览，不写入（强烈建议先预览！）", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_sync_process_flow",
        "description": (
            "【一键同步工序卡 → 过程流程图】自动扫描全书全部主工序指导卡提取「工序号 / 工序名称 / 设备名称 / 设备型号」，"
            "与前页「过程流程图」逐行比对并同步。默认 mode='update_matching'（按工序号精准匹配更新名称与设备，自动保留流程图中的无单卡行及箭头符号）；"
            "传 mode='rebuild_all' 则按当前卡片树顺序重排全部流程图行。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "flow_card_indices": {
                    "type": "array",
                    "items": {"type": "integer"},
                    "description": "可选：手动指定过程流程图卡片序号列表；留空则自动识别名称含「流程」的卡片",
                },
                "mode": {
                    "type": "string",
                    "enum": ["update_matching", "rebuild_all"],
                    "description": "update_matching(默认，按工序号精准同步，不破坏无卡行) / rebuild_all(按卡片树顺序全量重写)",
                    "default": "update_matching",
                },
                "dry_run": {"type": "boolean", "description": "true 仅检查差异不写入；false 自动写入同步", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_renumber_pages",
        "description": (
            "【一键重编全书页码】新增、删除或调序卡片后，1 秒重算并更新全书每一页表头的「总页数 / 第几页」（自动识别表头字段名），"
            "同时重算每道主工序及其续页/附图的组内「共几页 / 第几页」。支持 dry_run=true 预览。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "start_page": {"type": "integer", "description": "起始页码（默认 1）", "default": 1},
                "include_cover": {"type": "boolean", "description": "封面是否计入总页数（默认 true）", "default": True},
                "dry_run": {"type": "boolean", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_audit_process",
        "description": (
            "只读检查文档一致性。1) 旧图号/旧型号/旧材料残留（传入 forbidden_keywords，覆盖表头/表格/附图）；\n"
            "2) 卡片表头与公共信息不一致；\n"
            "3) 过程流程图与主工序卡脱节；\n"
            "4) 工步号重复及表格超宽候选（工步内容>46半角，工艺装备>24半角），请检查画面；\n"
            "5) 全书页码断号/总页数不符；\n"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "forbidden_keywords": {
                    "type": "array",
                    "items": {"type": "string"},
                    "description": "可选：严禁残留的旧关键词列表，如 [\"DEMO-OLD\", \"MODEL-A\", \"MAT-B\"]",
                },
                "controls": CONTROL_SCHEMA,
                "compact": {"type":"boolean","description":"聚焦审核证据，省略超宽明细及工序余量候选明细，仍保留计数。"},
                "expected_dimensions": {"type":"object", "description":"跨机型改编时按新图核查主轴颈、连杆颈、止推档标注，工序余量偏差须人工复核。", "properties":{k:{"type":"number"} for k in _NOMINAL_KEYS}},
                "expected_tolerances": {
                    "type": "object",
                    "description": "可选，与 expected_dimensions 同名，数组依次为图纸上、下偏差，带符号。仅复核同名义值的附图标注，内控收严也会提示。",
                    "properties": {k:{"type":"array","minItems":2,"maxItems":2,"items":{"type":"number"}} for k in _NOMINAL_KEYS},
                },
                "check_sketches": {"type": "boolean", "description": "是否连带扫描全部工艺附图中的旧关键词残留（默认 true）", "default": True},
                "doc_index": {"type": "integer", "default": -1},
            },
        },
    },
    {
        "name": "capp_delete_card",
        "description": "删除指定的工艺卡片（主工序卡或续页/附图卡），可选删除后自动重编全书页码。至少保留 1 张卡片。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "card_index": {"type": "integer", "description": "要删除的卡片序号（0 开始）"},
                "renumber_pages": {"type": "boolean", "description": "删后是否自动重编全书页码（默认 true）", "default": True},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["card_index"],
        },
    },
    {
        "name": "capp_export_summary",
        "description": "将当前 .cxp 工艺文件的公共信息、全部工序路线表、关键工步（及可选附图尺寸清单）一键导出为结构化 Markdown / JSON / CSV 文件，便于跨工艺对比、评审或归档。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "output_path": {"type": "string", "description": "导出文件的绝对路径（如 C:\\CAXA\\work\\工艺摘要.md 或 .json / .csv）"},
                "format": {"type": "string", "enum": ["markdown", "json", "csv"], "default": "markdown"},
                "include_steps": {"type": "boolean", "description": "是否包含每道工序的正文工步内容（默认 true）", "default": True},
                "include_sketches": {"type": "boolean", "description": "是否包含每张附图的尺寸标注汇总（默认 false）", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["output_path"],
        },
    },
]


# =============================================================================
# Tool Execution Implementations
# =============================================================================

def _run_renumber_pages(args: Dict[str, Any], caxa_to_human: Callable[[str], str]) -> Dict[str, Any]:
    doc_idx = int(args.get("doc_index", -1))
    start_page = int(args.get("start_page", 1))
    include_cover = bool(args.get("include_cover", True))
    dry_run = bool(args.get("dry_run", False))

    tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
    if not tree.get("ok"):
        return tree
    cards = tree.get("cards", [])

    # Build numbered sequence and operation groups (main card + its contiguous continue pages)
    numbered_indices: List[int] = []
    for c in cards:
        if not include_cover and _is_cover_card(c):
            continue
        numbered_indices.append(int(c["card_index"]))
    total_pages = len(numbered_indices)
    page_by_card = {cidx: start_page + i for i, cidx in enumerate(numbered_indices)}

    # Group main cards with contiguous continue pages
    groups: List[List[int]] = []
    for c in cards:
        ci = int(c["card_index"])
        if c.get("is_continue") and groups:
            groups[-1].append(ci)
        else:
            groups.append([ci])
    subpage_by_card: Dict[int, Tuple[int, int]] = {}
    for g in groups:
        g_tot = len(g)
        for j, ci in enumerate(g, 1):
            subpage_by_card[ci] = (g_tot, j)

    updated_cards = 0
    changes: List[Dict[str, Any]] = []
    for ci in numbered_indices:
        raw = call_bridge("get_card_data", {"card_index": ci, "doc_index": doc_idx})
        if not raw.get("ok"):
            continue
        hmap = _extract_head_cells(raw, caxa_to_human)
        edits = []
        tot_str = str(total_pages)
        pg_str = str(page_by_card[ci])
        g_tot, g_pg = subpage_by_card.get(ci, (1, 1))

        has_global_pg_col = any(cn.replace(" ", "") in ("总页码", "第几页") for cn in hmap.keys())
        # Match CAXA / General Chinese page header column names accurately:
        #   总页数 -> total_pages (e.g. 97)
        #   总页码 -> global page index (e.g. 1..97)
        #   页数 / 共几页 -> operation group total pages (e.g. 2)
        #   页码 -> operation group page index (when 总页码 exists) OR global page index (otherwise)
        for col_name, (r, old_val) in hmap.items():
            norm = col_name.replace(" ", "")
            new_val = None
            if norm in ("总页数", "总页"):
                new_val = tot_str
            elif norm in ("总页码", "第几页", "总页次"):
                new_val = pg_str
            elif norm in ("页数", "共几页", "共页", "本序共页", "张数"):
                new_val = str(g_tot)
            elif norm in ("页码", "本序第几页", "工序第几页", "第张"):
                new_val = str(g_pg) if has_global_pg_col else pg_str
            if new_val is not None and old_val.strip() != new_val:
                edits.append({"table_name": "__HEAD__", "column_name": col_name, "row": r, "text": new_val})

        if edits:
            changes.append({"card_index": ci, "edits": edits})
            if not dry_run:
                call_bridge("write_card_cells", {"card_index": ci, "edits": edits, "doc_index": doc_idx})
            updated_cards += 1

    return {
        "ok": True,
        "dry_run": dry_run,
        "total_pages": total_pages,
        "updated_cards": updated_cards,
        "sample_changes": changes[:15],
    }


def _swap_flow_op_rows(
    doc_idx: int,
    op_a: str,
    op_b: str,
    caxa_to_human: Callable[[str], str],
    human_to_caxa: Callable[[str, bool], str],
) -> Dict[str, Any]:
    """Surgically swap two operation rows in the Process Flow card(s) by 工序号, preserving arrows and C/HQ/T/H rows."""
    tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
    if not tree.get("ok"):
        return {"ok": False, "written_cells": 0}
    flow_indices = [int(c["card_index"]) for c in tree.get("cards", []) if _is_flow_card(c)]
    found_a = None
    found_b = None
    for fi in flow_indices:
        raw = call_bridge("get_card_data", {"card_index": fi, "doc_index": doc_idx})
        if not raw.get("ok"):
            continue
        for bt in raw.get("body_tables", []):
            cols = [c.get("column_name", "") for c in bt.get("columns", [])]
            op_col = next((cn for cn in cols if cn.replace(" ", "") in ("工序号", "序号")), "")
            if not op_col:
                continue
            sync_cols = [cn for cn in cols if cn.replace(" ", "") in ("工序号", "序号", "工序名称", "工序内容", "设备名称", "机床名称", "设备型号", "机床型号")]
            tname = bt.get("table_name", "__MAIN__")
            row_vals: Dict[int, Dict[str, str]] = {}
            for cobj in bt.get("columns", []):
                cn = cobj.get("column_name", "")
                for cell in cobj.get("cells", []):
                    row_vals.setdefault(int(cell.get("row", 0)), {})[cn] = caxa_to_human(cell.get("text", ""))
            for r, rv in row_vals.items():
                cur_op = rv.get(op_col, "").strip()
                if cur_op == op_a and found_a is None:
                    found_a = (fi, tname, r, sync_cols, rv)
                elif cur_op == op_b and found_b is None:
                    found_b = (fi, tname, r, sync_cols, rv)
    if not found_a or not found_b:
        return {"ok": True, "swapped_flow_rows": False, "written_cells": 0}

    written = 0
    for (dst_fi, dst_tbl, dst_r, dst_cols, _), (_, _, _, _, src_rv) in ((found_a, found_b), (found_b, found_a)):
        edits = [
            {"table_name": dst_tbl, "column_name": cn, "row": dst_r, "text": human_to_caxa(src_rv.get(cn, ""), False)}
            for cn in dst_cols
        ]
        wr = call_bridge("write_card_cells", {"card_index": dst_fi, "edits": edits, "doc_index": doc_idx})
        if not wr.get("ok") or wr.get("failures") or wr.get("written") != len(edits):
            return {"ok":False, "error":"流程记录写入不完整，请丢弃测试副本后重试。"}
        written += int(wr.get("written", 0))
    return {"ok": True, "swapped_flow_rows": True, "written_cells": written}


def _run_sync_process_flow(args: Dict[str, Any], caxa_to_human: Callable[[str], str], human_to_caxa: Callable[[str, bool], str]) -> Dict[str, Any]:
    doc_idx = int(args.get("doc_index", -1))
    dry_run = bool(args.get("dry_run", False))
    mode = str(args.get("mode", "update_matching"))
    tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
    if not tree.get("ok"):
        return tree
    cards = tree.get("cards", [])

    # 1. Identify flow cards
    flow_indices = args.get("flow_card_indices")
    if not flow_indices:
        flow_indices = [int(c["card_index"]) for c in cards if _is_flow_card(c)]
    if not flow_indices:
        return {"ok": False, "error": "未在当前工艺文件中找到过程流程图卡片，请通过 flow_card_indices 手动指定。"}

    # 2. Extract ordered main operation list from non-cover, non-flow, non-continue cards
    ops: List[Dict[str, str]] = []
    ops_by_no: Dict[str, Dict[str, str]] = {}
    for c in cards:
        if c.get("is_continue") or _is_cover_card(c) or _is_flow_card(c) or _is_sketch_card(c):
            continue
        op_no = caxa_to_human(str(c.get("工序号", "")).strip())
        op_name = caxa_to_human(str(c.get("工序名称", "")).strip())
        if not op_no and not op_name:
            continue
        item = {
            "card_index": c["card_index"],
            "工序号": op_no,
            "工序名称": op_name,
            "设备名称": caxa_to_human(str(c.get("设备名称", "")).strip()),
            "设备型号": caxa_to_human(str(c.get("设备型号", "")).strip()),
        }
        ops.append(item)
        if op_no:
            ops_by_no[op_no] = item

    # 3. Inspect flow card tables & collect writable slots
    slots: List[Tuple[int, str, int, Dict[str, str], Dict[str, str]]] = []
    for fi in flow_indices:
        raw = call_bridge("get_card_data", {"card_index": fi, "doc_index": doc_idx})
        if not raw.get("ok"):
            continue
        for bt in raw.get("body_tables", []):
            cols = [c.get("column_name", "") for c in bt.get("columns", [])]
            alias: Dict[str, str] = {}
            sym_col = ""
            for cn in cols:
                n = cn.replace(" ", "")
                if n in ("工序号", "序号") and "工序号" not in alias:
                    alias["工序号"] = cn
                elif n in ("工序名称", "工序内容") and "工序名称" not in alias:
                    alias["工序名称"] = cn
                elif n in ("设备名称", "机床名称", "设备") and "设备名称" not in alias:
                    alias["设备名称"] = cn
                elif n in ("设备型号", "机床型号") and "设备型号" not in alias:
                    alias["设备型号"] = cn
                elif "流程" in n:
                    sym_col = cn
            if "工序号" not in alias and "工序名称" not in alias:
                continue
            rcnt = int(bt.get("row_count", 0))
            tname = bt.get("table_name", "__MAIN__")
            row_vals: Dict[int, Dict[str, str]] = {}
            for cobj in bt.get("columns", []):
                cn = cobj.get("column_name", "")
                for cell in cobj.get("cells", []):
                    r = int(cell.get("row", 0))
                    row_vals.setdefault(r, {})[cn] = caxa_to_human(cell.get("text", ""))
            has_arrows = any(
                "↓" in row_vals.get(r, {}).get(sym_col, "")
                for r in range(rcnt)
            ) if sym_col else False
            for r in range(rcnt):
                rv = row_vals.get(r, {})
                if has_arrows:
                    if "↓" in rv.get(sym_col, "") or (r % 2 == 1 and not rv.get(alias.get("工序号", ""), "").strip()):
                        continue
                slots.append((fi, tname, r, alias, rv))

    diffs: List[Dict[str, Any]] = []
    writes_by_card: Dict[int, List[Dict[str, Any]]] = {}

    if mode == "update_matching":
        for fi, tname, r, alias, cur_vals in slots:
            op_col = alias.get("工序号", "工序号")
            cur_op = cur_vals.get(op_col, "").strip()
            if not cur_op or cur_op not in ops_by_no:
                continue
            op = ops_by_no[cur_op]
            for std_k in ("工序名称", "设备名称", "设备型号"):
                if std_k not in alias:
                    continue
                col_name = alias[std_k]
                want = op.get(std_k, "")
                have = cur_vals.get(col_name, "").strip()
                if want and have != want:
                    diffs.append({
                        "flow_card": fi, "row": r, "op_no": cur_op, "column": col_name,
                        "old": have, "new": want, "source_op_card": op["card_index"],
                    })
                    writes_by_card.setdefault(fi, []).append({
                        "table_name": tname, "column_name": col_name, "row": r,
                        "text": human_to_caxa(want, False),
                    })
    else:
        for idx in range(len(slots)):
            fi, tname, r, alias, cur_vals = slots[idx]
            if idx < len(ops):
                op = ops[idx]
                for std_k, col_name in alias.items():
                    want = op.get(std_k, "")
                    have = cur_vals.get(col_name, "").strip()
                    if want and have != want:
                        diffs.append({
                            "flow_card": fi, "row": r, "column": col_name,
                            "old": have, "new": want, "source_op_card": op["card_index"],
                        })
                        writes_by_card.setdefault(fi, []).append({
                            "table_name": tname,
                            "column_name": col_name,
                            "row": r,
                            "text": human_to_caxa(want, False),
                        })
            else:
                has_any = any(cur_vals.get(col_name, "").strip() != "" for col_name in alias.values())
                if has_any:
                    for std_k, col_name in alias.items():
                        have = cur_vals.get(col_name, "").strip()
                        if have:
                            diffs.append({"flow_card": fi, "row": r, "column": col_name, "old": have, "new": ""})
                            writes_by_card.setdefault(fi, []).append({
                                "table_name": tname, "column_name": col_name, "row": r, "text": "",
                            })

    written_total = 0
    if not dry_run:
        for fi, edits in writes_by_card.items():
            wr = call_bridge("write_card_cells", {"card_index": fi, "edits": edits, "doc_index": doc_idx})
            written_total += int(wr.get("written", 0))

    return {
        "ok": True,
        "mode": mode,
        "dry_run": dry_run,
        "flow_cards": flow_indices,
        "operation_count": len(ops),
        "flow_slot_count": len(slots),
        "synced_capacity_warning": (
            f"主工序数({len(ops)})超过现有流程图总行数({len(slots)})，请先用 capp_add_table_rows 给流程图增行。"
            if mode == "rebuild_all" and len(ops) > len(slots) else ""
        ),
        "diff_count": len(diffs),
        "written_cells": written_total,
        "diffs": diffs[:40],
    }


def execute_workflow_tool(
    name: str,
    args: Dict[str, Any],
    caxa_to_human: Callable[[str], str],
    human_to_caxa: Callable[[str, bool], str],
    display_width: Callable[[str], int],
) -> Optional[Dict[str, Any]]:
    """Dispatch one of the 10 workflow tools; returns None if not handled here."""

    # 1. 调整大小头方位（附图镜像翻转 + 同步指导卡方位描述）
    if name == "capp_flip_sketch_orientation":
        doc_idx = int(args.get("doc_index", -1))
        mode = str(args.get("mode", "horizontal"))
        dry_run = bool(args.get("dry_run", False))
        sync_instr = bool(args.get("sync_instruction_card", True)) and (mode == "horizontal")
        auto_relayout = bool(args.get("auto_relayout", True)) and (mode in ("horizontal", "vertical", "rotate_180"))

        tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
        all_cards = tree.get("cards", []) if tree.get("ok") else []
        cards_by_idx = {int(c["card_index"]): c for c in all_cards}
        cards_by_id = {c.get("card_id"): c for c in all_cards}

        def _attached_sketches_of(instr_idx: int) -> List[int]:
            sk: List[int] = []
            for j in range(instr_idx + 1, len(all_cards)):
                cj = all_cards[j]
                if not cj.get("is_continue"):
                    break
                if _is_sketch_card(cj):
                    sk.append(int(cj["card_index"]))
            return sk

        card_indices: List[int] = []
        auto_redirected: List[Dict[str, Any]] = []
        if args.get("card_indices"):
            card_indices = [int(x) for x in args["card_indices"]]
        elif "card_index" in args and args["card_index"] is not None:
            ci_in = int(args["card_index"])
            if ci_in in cards_by_idx and not _is_sketch_card(cards_by_idx[ci_in]):
                att = _attached_sketches_of(ci_in)
                if att:
                    card_indices = att
                    auto_redirected.append({"from_instruction_card": ci_in, "to_sketch_cards": att})
                else:
                    card_indices = [ci_in]
            else:
                card_indices = [ci_in]
        elif args.get("op_no") is not None and str(args["op_no"]).strip():
            want_op = str(args["op_no"]).strip()
            for idx_pos, c in enumerate(all_cards):
                if not c.get("is_continue") and str(c.get("工序号", "")).strip() == want_op:
                    att = _attached_sketches_of(idx_pos)
                    if att:
                        card_indices.extend(att)
                    elif _is_sketch_card(c):
                        card_indices.append(int(c["card_index"]))
                    break
        if not card_indices:
            return {"ok": False, "error": "未找到目标附图卡片，请提供 op_no（如 '30'）或 card_index / card_indices。"}

        results = []
        relayout_results = []
        instruction_updates = []
        touched_instr_cards = set()

        for ci in card_indices:
            p: Dict[str, Any] = {
                "card_index": ci,
                "mode": mode,
                "dry_run": dry_run,
                "exclude_notes": bool(args.get("exclude_notes", True)),
                "include_dimensions": bool(args.get("include_dimensions", True)),
                "include_texts": bool(args.get("include_texts", True)),
                "dx": float(args.get("dx", 0.0)),
                "dy": float(args.get("dy", 0.0)),
                "doc_index": doc_idx,
            }
            if args.get("bbox"):
                p["bbox"] = args["bbox"]
            r = call_bridge("transform_sketch", p, timeout=60.0)
            r["card_index"] = ci
            results.append(r)

            # Auto-relayout after flip: match Detail A/B to flipped MainView callouts & eliminate flip overlaps!
            if auto_relayout and r.get("ok") and not dry_run:
                lay = call_bridge(
                    "auto_layout_sketch",
                    {
                        "card_index": ci,
                        "doc_index": doc_idx,
                        "layout_mode": "smart_components",
                        "detail_order": "match_callouts",
                        "auto_resolve_overlaps": True,
                        "fix_dim_styles": True,
                        "fix_text_heights": True,
                        "rehome_stray_dims": True,
                        "auto_fit_scale": True,
                        "scale_up_if_small": True,
                        "auto_center": True,
                    },
                    timeout=45.0,
                )
                relayout_results.append({
                    "card_index": ci,
                    "ok": bool(lay.get("ok")),
                    "callout_positions": lay.get("callout_positions", {}),
                    "overflowed_after": lay.get("overflowed_after"),
                    "components": lay.get("components", []),
                    "overlapping_dim_pairs": lay.get("overlapping_dim_pairs", []),
                })

            # Optionally sync orientation wording in paired instruction card
            if sync_instr and r.get("ok") and ci in cards_by_idx:
                cmeta = cards_by_idx[ci]
                parent_ci = None
                if cmeta.get("is_continue") and cmeta.get("parent_card_id") in cards_by_id:
                    parent_ci = int(cards_by_id[cmeta["parent_card_id"]]["card_index"])
                elif ci > 0 and (ci - 1) in cards_by_idx and not _is_sketch_card(cards_by_idx[ci - 1]):
                    parent_ci = ci - 1

                if parent_ci is not None and parent_ci not in touched_instr_cards:
                    touched_instr_cards.add(parent_ci)
                    raw_p = call_bridge("get_card_data", {"card_index": parent_ci, "doc_index": doc_idx})
                    if raw_p.get("ok"):
                        edits = []
                        hit_log = []
                        for bt in raw_p.get("body_tables", []):
                            tname = bt.get("table_name", "__MAIN__")
                            for col in bt.get("columns", []):
                                cname = col.get("column_name", "")
                                for cell in col.get("cells", []):
                                    old_h = caxa_to_human(cell.get("text", ""))
                                    new_h, swaps = _swap_direction_phrases(old_h)
                                    if swaps and new_h != old_h:
                                        edits.append({
                                            "table_name": tname,
                                            "column_name": cname,
                                            "row": int(cell.get("row", 0)),
                                            "text": human_to_caxa(new_h, False),
                                        })
                                        hit_log.append({"row": cell.get("row", 0), "column": cname, "swaps": swaps, "old": old_h, "new": new_h})
                        if edits:
                            if not dry_run:
                                call_bridge("write_card_cells", {"card_index": parent_ci, "edits": edits, "doc_index": doc_idx})
                            instruction_updates.append({"instruction_card_index": parent_ci, "changes": hit_log})

        all_ok = all(r.get("ok") for r in results)
        out_res: Dict[str, Any] = {
            "ok": all_ok,
            "mode": mode,
            "dry_run": dry_run,
            "sketch_results": results,
            "auto_relayout_results": relayout_results,
            "instruction_text_sync": instruction_updates,
            "next_action": "已完成翻转、放大图对应纠偏与防遮挡重排！可调用 capp_switch_card 切到该附图核对，再调用 caxa_save_document 原位保存。",
        }
        if auto_redirected:
            out_res["auto_redirected"] = auto_redirected
        return out_res

    # 2. 一键更改工艺顺序
    if name == "capp_reorder_operations":
        doc_idx = int(args.get("doc_index", -1))
        action = str(args.get("action", "swap"))
        tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
        if not tree.get("ok"):
            return tree
        cards = tree.get("cards", [])

        def _find_op_card(ci_arg: Optional[int], op_no_arg: Optional[str]) -> Optional[Dict[str, Any]]:
            if ci_arg is not None:
                for c in cards:
                    if int(c["card_index"]) == int(ci_arg):
                        return c
            if op_no_arg:
                want = str(op_no_arg).strip()
                for c in cards:
                    if not c.get("is_continue") and str(c.get("工序号", "")).strip() == want:
                        return c
                for c in cards:
                    if not c.get("is_continue") and want in str(c.get("name", "")):
                        return c
            return None

        src_c = _find_op_card(args.get("card_index"), args.get("op_no"))
        if not src_c:
            return {"ok": False, "error": "未找到要移动的源工序卡片，请检查 card_index 或 op_no。"}

        dst_c = None
        if action in ("swap", "before", "after"):
            dst_c = _find_op_card(args.get("target_card_index"), args.get("target_op_no"))
            if not dst_c:
                return {"ok": False, "error": f"action={action} 必须提供有效的 target_card_index 或 target_op_no。"}

        if action == "swap" and args.get("sync_process_flow", True):
            if any(c.get("is_continue") or "card_record" not in c for c in (src_c, dst_c)):
                return {"ok":False, "error":"需用 v2.8.4 Bridge 并选择两张主卡。"}
            if src_c == dst_c:
                return {"ok":False, "error":"请选择不同工序。"}
            for card in (src_c,dst_c):
                if sum(1 for x in cards if not x.get("is_continue") and x.get("工序号")==card.get("工序号")) != 1:
                    return {"ok":False, "error":"工序号不唯一，不能自动交换流程关联。"}
        card_count_before = len(cards)
        # Safe workaround & belt-and-suspenders: if swapping two top-level cards,
        # avoid calling Bridge's old flat_index+1 anchor if Bridge < 2.8.1 — compute exact top-level moves cleanly!
        top_cards = [c for c in cards if not c.get("is_continue")]
        if action == "swap" and not src_c.get("is_continue") and dst_c and not dst_c.get("is_continue"):
            top_indices = [int(c["card_index"]) for c in top_cards]
            p1 = top_indices.index(int(src_c["card_index"]))
            p2 = top_indices.index(int(dst_c["card_index"]))
            if p1 > p2:
                p1, p2 = p2, p1
            first_ci, second_ci = top_indices[p1], top_indices[p2]
            if p2 == p1 + 1:
                # Adjacent top-level ops (even with multiple continue/sketch pages!): single MoveCardAfter swaps both groups cleanly!
                mv_res = call_bridge("move_card", {"card_index": first_ci, "target_card_index": second_ci, "action": "after", "doc_index": doc_idx}, timeout=20.0)
            else:
                # Non-adjacent top-level ops: remember top-level anchor right after first_ci!
                anchor_ci = top_indices[p1 + 1]
                mv_res = call_bridge("move_card", {"card_index": first_ci, "target_card_index": second_ci, "action": "after", "doc_index": doc_idx}, timeout=20.0)
                if mv_res.get("ok"):
                    # Re-fetch tree to get updated flat indices of second_ci and anchor_ci by card_id!
                    t_mid = call_bridge("get_card_tree", {"doc_index": doc_idx})
                    if t_mid.get("ok"):
                        sec_id = next((c["card_id"] for c in top_cards if int(c["card_index"]) == second_ci), None)
                        anc_id = next((c["card_id"] for c in top_cards if int(c["card_index"]) == anchor_ci), None)
                        sec_now = next((int(c["card_index"]) for c in t_mid["cards"] if c.get("card_id") == sec_id), None)
                        anc_now = next((int(c["card_index"]) for c in t_mid["cards"] if c.get("card_id") == anc_id), None)
                        if sec_now is not None and anc_now is not None:
                            mv_res = call_bridge("move_card", {"card_index": sec_now, "target_card_index": anc_now, "action": "before", "doc_index": doc_idx}, timeout=20.0)
        else:
            move_p: Dict[str, Any] = {
                "card_index": int(src_c["card_index"]),
                "action": action,
                "doc_index": doc_idx,
            }
            if dst_c is not None:
                move_p["target_card_index"] = int(dst_c["card_index"])
            mv_res = call_bridge("move_card", move_p, timeout=20.0)
        if not mv_res.get("ok"):
            return mv_res
        t_verify = call_bridge("get_card_tree", {"doc_index": doc_idx})
        card_count_after = len(t_verify.get("cards", [])) if t_verify.get("ok") else card_count_before

        # Optional op_no remapping (updates 工序号 header + card name prefix)
        op_map = args.get("op_no_mapping") or {}
        remapped = []
        if op_map:
            tree_after = call_bridge("get_card_tree", {"doc_index": doc_idx})
            after_cards = tree_after.get("cards", []) if tree_after.get("ok") else []
            # Map cards first so simultaneous swap (330<->340) doesn't double-rewrite!
            planned: List[Tuple[int, str, str, str]] = []
            for c in after_cards:
                cur_op = str(c.get("工序号", "")).strip()
                if cur_op in op_map:
                    planned.append((int(c["card_index"]), cur_op, str(op_map[cur_op]), str(c.get("name", ""))))
            for ci, old_op, new_op, old_name in planned:
                call_bridge(
                    "write_card_cells",
                    {"card_index": ci, "edits": [{"table_name": "__HEAD__", "column_name": "工序号", "row": 0, "text": new_op}], "doc_index": doc_idx},
                )
                new_name = old_name
                if old_name.startswith(old_op):
                    new_name = new_op + old_name[len(old_op):]
                new_name = new_name.replace(f"({old_op})", f"({new_op})")
                if new_name != old_name:
                    call_bridge("rename_card", {"card_index": ci, "new_name": new_name, "doc_index": doc_idx})
                remapped.append({"card_index": ci, "old_op": old_op, "new_op": new_op, "new_name": new_name})

        flow_res = None
        if args.get("sync_process_flow", True):
            src_op_no = str(src_c.get("工序号", "")).strip()
            dst_op_no = str(dst_c.get("工序号", "")).strip() if dst_c else ""
            if action == "swap" and src_op_no and dst_op_no:
                flow_res = _swap_flow_op_rows(doc_idx, src_op_no, dst_op_no, caxa_to_human, human_to_caxa)
                if not flow_res.get("ok"):
                    return flow_res
                if flow_res.get("swapped_flow_rows"):
                    binding = call_bridge("swap_flow_bindings", {"doc_index":doc_idx,
                        "a":{"card_id":src_c["card_id"]},"b":{"card_id":dst_c["card_id"]}})
                    if not binding.get("ok"):
                        return {"ok":False,"error":"流程关联未更新，禁止保存，请重新打开副本。","detail":binding}
            else:
                flow_res = _run_sync_process_flow({"mode": "update_matching", "dry_run": False, "doc_index": doc_idx}, caxa_to_human, human_to_caxa)

        page_res = None
        if args.get("renumber_pages", True):
            page_res = _run_renumber_pages({"dry_run": False, "doc_index": doc_idx}, caxa_to_human)

        return {
            "ok": True,
            "card_count_before": card_count_before,
            "card_count_after": card_count_after,
            "move_result": mv_res,
            "op_no_remapped": remapped,
            "process_flow_sync": {
                "ok": flow_res.get("ok") if flow_res else False,
                "written_cells": flow_res.get("written_cells", 0) if flow_res else 0,
            } if flow_res else None,
            "page_renumber": {
                "ok": page_res.get("ok") if page_res else False,
                "total_pages": page_res.get("total_pages", 0) if page_res else 0,
                "updated_cards": page_res.get("updated_cards", 0) if page_res else 0,
            } if page_res else None,
            "next_action": "工序顺序、流程图与页码已联动更新！请调用 capp_get_card_tree 核对最新顺序，确认后调 caxa_save_document 保存。",
        }

    # 3. 一键批量修改图号/型号/文件号/材料/毛坯
    if name == "capp_batch_update_drawing_info":
        doc_idx = int(args.get("doc_index", -1))
        dry_run = bool(args.get("dry_run", False))
        include_sketches = bool(args.get("include_sketches", True))

        ci_raw = call_bridge("get_common_info", {"doc_index": doc_idx})
        if not ci_raw.get("ok"):
            return ci_raw
        all_fields = list(ci_raw.get("common_info", {}).keys())

        # Build common_info updates dynamically matching actual field names in this template
        desired_common: List[Tuple[Tuple[str, ...], Optional[str]]] = [
            (("零部件图号", "零件图号", "产品图号", "图号"), args.get("new_part_no")),
            (("产品型号", "机型"), args.get("new_model")),
            (("文件编号", "文件号"), args.get("new_doc_no")),
            (("工艺编号", "规程编号"), args.get("new_process_no")),
            (("零部件名称", "零件名称"), args.get("new_part_name")),
            (("材料牌号", "材料"), args.get("new_material")),
            (("毛坯尺寸", "毛坯外形尺寸"), args.get("new_blank_size")),
        ]
        common_updates: Dict[str, str] = {}
        for aliases, val in desired_common:
            if not val:
                continue
            for f in all_fields:
                if f.replace(" ", "") in aliases:
                    common_updates[f] = human_to_caxa(str(val), False)

        rules: List[Dict[str, str]] = []
        for ok_key, nk_key in [
            ("old_part_no", "new_part_no"),
            ("old_model", "new_model"),
            ("old_doc_no", "new_doc_no"),
            ("old_process_no", "new_process_no"),
        ]:
            ov, nv = args.get(ok_key), args.get(nk_key)
            if ov and nv and ov != nv:
                rules.append({"old": str(ov), "new": str(nv)})
        for r in args.get("extra_replacements") or []:
            if r.get("old") and r.get("new") is not None and r["old"] != r["new"]:
                rules.append({"old": str(r["old"]), "new": str(r["new"])})

        if dry_run:
            return {
                "ok": True,
                "dry_run": True,
                "planned_common_info_updates": common_updates,
                "planned_batch_replace_rules": rules,
                "include_sketches": include_sketches,
            }

        common_res = None
        if common_updates:
            common_res = call_bridge(
                "set_common_info",
                {"updates": common_updates, "sync_cards": True, "doc_index": doc_idx},
                timeout=60.0,
            )

        replace_res = None
        if rules:
            replace_res = call_bridge(
                "batch_replace_all",
                {
                    "rules": rules,
                    "include_common": True,
                    "include_cells": True,
                    "include_entities": include_sketches,
                    "doc_index": doc_idx,
                },
                timeout=120.0,
            )

        return {
            "ok": True,
            "common_info_sync": common_res,
            "batch_replace": replace_res,
            "next_action": "全书图号/公共信息替换完成！建议调用 capp_audit_process(forbidden_keywords=[旧图号]) 确认零残留。",
        }

    # 4. 批量修改全书表头/设备/工装/签审栏
    if name == "capp_batch_update_header_field":
        doc_idx = int(args.get("doc_index", -1))
        updates = args.get("updates") or {}
        if not updates:
            return {"ok": False, "error": "updates 不能为空。"}
        dry_run = bool(args.get("dry_run", False))

        tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
        if not tree.get("ok"):
            return tree
        cards = tree.get("cards", [])

        idx_filter = set(int(x) for x in args["card_indices"]) if args.get("card_indices") else None
        op_filter = set(str(x).strip() for x in args["op_nos"]) if args.get("op_nos") else None
        tmpl_kw = str(args.get("template_keyword") or "").strip()
        match_field = str(args.get("match_field") or "").strip()
        match_val = str(args.get("match_value") or "").strip()

        matched_cards: List[Dict[str, Any]] = []
        written_cells = 0
        for c in cards:
            ci = int(c["card_index"])
            if idx_filter is not None and ci not in idx_filter:
                continue
            if op_filter is not None and str(c.get("工序号", "")).strip() not in op_filter:
                continue
            if tmpl_kw and (tmpl_kw not in str(c.get("name", "")) and tmpl_kw not in str(c.get("template_name", ""))):
                continue

            raw = call_bridge("get_card_data", {"card_index": ci, "doc_index": doc_idx})
            if not raw.get("ok"):
                continue
            hmap = _extract_head_cells(raw, caxa_to_human)

            if match_field:
                cur = hmap.get(match_field, (0, ""))[1]
                if match_val not in cur:
                    continue

            edits = []
            for k, v in updates.items():
                if k in hmap:
                    r, old_v = hmap[k]
                    edits.append({"table_name": "__HEAD__", "column_name": k, "row": r, "text": human_to_caxa(str(v), False)})
            if edits:
                matched_cards.append({"card_index": ci, "card_name": c.get("name", ""), "edits_count": len(edits)})
                if not dry_run:
                    wr = call_bridge("write_card_cells", {"card_index": ci, "edits": edits, "doc_index": doc_idx})
                    written_cells += int(wr.get("written", 0))

        return {
            "ok": True,
            "dry_run": dry_run,
            "matched_card_count": len(matched_cards),
            "written_cells": written_cells,
            "matched_cards": matched_cards[:30],
        }

    # 5. 批量修改/收严/偏置附图尺寸与公差
    if name == "capp_batch_update_dimensions":
        doc_idx = int(args.get("doc_index", -1))
        dry_run = bool(args.get("dry_run", False))
        match_text = str(args.get("match_text") or "")
        match_regex = str(args.get("match_regex") or "")
        rx = re.compile(match_regex) if match_regex else None
        if not match_text and not rx:
            return {"ok": False, "error": "请至少提供 match_text 或 match_regex 来筛选目标尺寸。"}

        card_indices = args.get("card_indices")
        if not card_indices:
            tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
            if not tree.get("ok"):
                return tree
            card_indices = [int(c["card_index"]) for c in tree.get("cards", []) if _is_sketch_card(c)]
        else:
            card_indices = [int(x) for x in card_indices]

        delta_mm = args.get("delta_mm")
        num_re = re.compile(r"([+-]?\d+(?:\.\d+)?)")
        previews: List[Dict[str, Any]] = []
        total_updated = 0

        for ci in card_indices:
            sk = call_bridge("get_card_entities", {"card_index": ci, "max_items": 500, "doc_index": doc_idx})
            if not sk.get("ok"):
                continue
            edits = []
            for d in sk.get("dimensions", []):
                hdisp = caxa_to_human(d.get("display", ""))
                if match_text and match_text not in hdisp:
                    continue
                if rx and not rx.search(hdisp):
                    continue

                ed: Dict[str, Any] = {
                    "pid": d["pid"],
                    "kind": "dimension",
                    "auto_fix_scale": bool(args.get("auto_fix_scale", True)),
                }
                orig_raw = d.get("text") or d.get("base_value") or ""
                new_human_preview = hdisp

                if args.get("new_base_value") is not None:
                    nv = human_to_caxa(str(args["new_base_value"]), True)
                    ed["base_value"] = nv
                    if d.get("text"):
                        ed["text"] = nv
                    new_human_preview = str(args["new_base_value"])
                elif args.get("replace_old"):
                    ro = str(args["replace_old"])
                    rn = str(args.get("replace_new") or "")
                    ro_c = human_to_caxa(ro, True)
                    rn_c = human_to_caxa(rn, True)
                    base_s = d.get("base_value", "")
                    txt_s = d.get("text", "")
                    new_base = base_s.replace(ro_c, rn_c) if ro_c in base_s else base_s.replace(ro, rn_c)
                    ed["base_value"] = new_base
                    if txt_s:
                        ed["text"] = txt_s.replace(ro_c, rn_c) if ro_c in txt_s else txt_s.replace(ro, rn_c)
                    new_human_preview = hdisp.replace(ro, rn)
                elif delta_mm is not None:
                    # Shift the primary nominal number in base_value / text by delta_mm!
                    def _shift_first(s: str) -> str:
                        m = num_re.search(s)
                        if not m:
                            return s
                        old_num = float(m.group(1))
                        dec = len(m.group(1).split(".")[1]) if "." in m.group(1) else 0
                        new_num = old_num + float(delta_mm)
                        dec_out = max(dec, len(str(delta_mm).split(".")[1]) if "." in str(delta_mm) else 0)
                        fmt = f"{new_num:.{dec_out}f}".rstrip("0").rstrip(".") if dec_out > 0 else str(int(round(new_num)))
                        return s[:m.start(1)] + fmt + s[m.end(1):]

                    if d.get("base_value"):
                        ed["base_value"] = _shift_first(d["base_value"])
                    if d.get("text"):
                        ed["text"] = _shift_first(d["text"])
                    new_human_preview = _shift_first(hdisp)

                if args.get("clear_tol"):
                    ed["clear_tol"] = True
                if "tol_up" in args and args["tol_up"] is not None:
                    ed["tol_up"] = float(args["tol_up"])
                if "tol_down" in args and args["tol_down"] is not None:
                    ed["tol_down"] = float(args["tol_down"])

                edits.append(ed)
                previews.append({
                    "card_index": ci,
                    "pid": d["pid"],
                    "old_display": hdisp,
                    "new_preview": new_human_preview,
                    "x": round(float(d.get("x", 0)), 1),
                    "y": round(float(d.get("y", 0)), 1),
                })

            if edits and not dry_run:
                up = call_bridge(
                    "update_card_entities",
                    {"card_index": ci, "edits": edits, "doc_index": doc_idx},
                    timeout=60.0,
                )
                total_updated += int(up.get("updated_count", 0))

        return {
            "ok": True,
            "dry_run": dry_run,
            "scanned_cards": len(card_indices),
            "matched_dimensions": len(previews),
            "updated_dimensions": total_updated,
            "items": previews[:50],
        }

    # 6. 一键同步工序卡 → 过程流程图
    if name == "capp_sync_process_flow":
        return _run_sync_process_flow(args, caxa_to_human, human_to_caxa)

    # 7. 一键重编全书页码
    if name == "capp_renumber_pages":
        return _run_renumber_pages(args, caxa_to_human)

    # 8. 一键全书工艺体检与防错审计
    if name == "capp_audit_process":
        doc_idx = int(args.get("doc_index", -1))
        forbidden = [str(k) for k in (args.get("forbidden_keywords") or []) if str(k).strip()]
        controls = args.get("controls",{})
        try:
            validate(controls)
        except ValueError as error:
            return {"ok":False,"error":str(error)}
        expected = args.get("expected_dimensions",{})
        deviations = args.get("expected_tolerances",{})
        if not isinstance(expected, dict) or not isinstance(deviations, dict):
            return {"ok": False, "error": "尺寸与公差应为对象"}
        if any(k not in _NOMINAL_KEYS or type(v) not in (int, float) or not 0 < v < 1e9 for k, v in expected.items()):
            return {"ok": False, "error": "请使用支持的名义尺寸字段，值须为正数"}
        for k, pair in deviations.items():
            if (k not in expected or not isinstance(pair, list) or len(pair) != 2 or
                    any(type(x) not in (float, int) or not -1e9 < x < 1e9 for x in pair) or pair[0] < pair[1]):
                return {"ok": False, "error": "请同时填写名义值和[上偏差,下偏差]", "field": k}
        if "radial_stock_mm" in controls and "main_dia_nom" not in expected:
            return {"ok":False,"error":"单边余量需要 main_dia_nom"}
        matches = {k: [] for k in expected}
        check_sketches = bool(expected) or bool(controls.keys() & {"thrust_journal","offset_mm"}) or bool(args.get("check_sketches", True))

        ci_raw = call_bridge("get_common_info", {"doc_index": doc_idx})
        tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
        if not tree.get("ok"):
            return tree
        cards = tree.get("cards", [])
        common = {k: caxa_to_human(v) for k, v in (ci_raw.get("common_info") or {}).items()}

        residue_hits: List[Dict[str, Any]] = []
        header_mismatches: List[Dict[str, Any]] = []
        overflow_cells: List[Dict[str, Any]] = []
        page_issues: List[Dict[str, Any]] = []
        rule_warnings: List[Dict[str, Any]] = []

        review = Review(controls,cards,rule_warnings)
        if not cards:
            return {"ok":False,"error":"无可审卡片"}
        if not ci_raw.get("ok"):
            review.unread.append("公共信息")
        if not check_sketches:
            review.unread.append("附图未启用")
        # Common info residue check
        for fk in forbidden:
            for k, v in common.items():
                if fk in v:
                    residue_hits.append({"scope": "common_info", "field": k, "keyword": fk, "text": v})

        # Sync check keys
        sync_keys = [k for k in ("产品型号", "零部件图号", "材料牌号", "文件编号") if common.get(k)]

        step_diameters = {}
        for seq_i, c in enumerate(cards):
            ci = int(c["card_index"])
            cname = str(c.get("name", ""))
            op_name = str(c.get("工序名称", ""))
            raw = call_bridge("get_card_data", {"card_index": ci, "doc_index": doc_idx})
            if not raw.get("ok"):
                review.unread.append({"card_index":ci,"scope":"整卡"})
                step_diameters.clear()
                continue
            hmap = _extract_head_cells(raw, caxa_to_human)
            review.card(ci,hmap,raw,caxa_to_human)

            tag = re.match(r"^\s*(\d+)(?=[^0-9])", cname)
            if tag and not c.get("is_continue") and c.get("工序号") and tag.group(1) != str(c["工序号"]).strip():
                header_mismatches.append({"card_index":ci,"card_name":cname,"field":"工序号",
                    "card_value":c["工序号"],"expected_from_title":tag.group(1)})
            # Header vs common_info consistency
            for sk in sync_keys:
                if sk in hmap and hmap[sk][1].strip() and hmap[sk][1].strip() != common[sk].strip():
                    header_mismatches.append({
                        "card_index": ci, "card_name": cname, "field": sk,
                        "card_value": hmap[sk][1], "common_value": common[sk],
                    })

            # Page check
            for col_n, (_, val) in hmap.items():
                if col_n.replace(" ", "") in ("总页数", "总页") and val.strip().isdigit():
                    if int(val.strip()) != len(cards):
                        page_issues.append({"card_index": ci, "field": col_n, "value": val, "expected_total": len(cards)})

            if c.get("工序号") and not c.get("is_continue"):
                step_diameters.clear()
            # Scan header & body cells
            for col_n, (_, val) in hmap.items():
                for fk in forbidden:
                    if fk in val:
                        residue_hits.append({"scope": "header", "card_index": ci, "field": col_n, "keyword": fk, "text": val})

            for bt in raw.get("body_tables", []):
                step_rows = {}
                for col in bt.get("columns", []):
                    col_n = col.get("column_name", "")
                    for cell in col.get("cells", []):
                        txt = caxa_to_human(cell.get("text", ""))
                        if not txt:
                            continue
                        if check_sketches and col_n == "工步内容":
                            for match in re.finditer(r"[φΦØ]\s*(\d+(?:\.\d+)?)", txt):
                                tol = _read_deviations(txt[match.end():])
                                if tol is not None:
                                    step_diameters.setdefault(float(match.group(1)), []).append((ci, txt, tol))
                        if col_n == "工步号" and txt.strip().isdigit():
                            row = cell.get("row", 0)
                            first = step_rows.setdefault(txt.strip(), row)
                            if first != row:
                                rule_warnings.append({"rule":"STEP-DUPLICATE","level":"冲突","card_index":ci,
                                    "rows":[first,row],"text":txt,"message":"同一表内工步号重复，复核续行、编号和装备是否对齐。"})
                        if col_n in ("工步内容", "工艺装备"):
                            dw = display_width(txt)
                            limit = 46 if col_n == "工步内容" else 24
                            if dw > limit:
                                overflow_cells.append({
                                    "card_index": ci, "card_name": cname, "column": col_n, "limit": limit,
                                    "row": cell.get("row", 0), "width": dw, "text": txt[:60],
                                })
                        for fk in forbidden:
                            if fk in txt:
                                residue_hits.append({
                                    "scope": "cell", "card_index": ci, "column": col_n,
                                    "row": cell.get("row", 0), "keyword": fk, "text": txt[:60],
                                })

            # Sketch scan
            if check_sketches and _is_sketch_card(c):
                sk = call_bridge("get_card_entities", {"card_index": ci, "max_items": 300, "doc_index": doc_idx})
                if not sk.get("ok"):
                    review.unread.append({"card_index":ci,"scope":"附图"})
                    rule_warnings.append({"rule":"SKETCH-UNREAD","card_index":ci,
                                          "message":"附图读取失败，未完成核查。"})
                else:
                    review.sketches += 1
                    if any(sk.get("summary",{}).get(k,0)>len(sk.get(k,[])) for k in ("dimensions","texts")):
                        review.unread.append({"card_index":ci,"scope":"尺寸或文字返回数少于实体数"})
                    for d in sk.get("dimensions", []):
                        hd = caxa_to_human(d.get("display", ""))
                        review.dimension(d,hd,sk.get("texts",[]))
                        note = caxa_to_human(d.get("note_text","")).strip()
                        base_label = caxa_to_human(d.get("base_value") or "")
                        nominal = re.search(r"\d+(?:\.\d+)?", base_label)
                        double_tol = d.get("tol") and nominal and _read_deviations(base_label[nominal.end():]) is not None
                        if double_tol:
                            double_warning = {"rule":"DIM-DOUBLE-TOL","level":"冲突","card_index":ci,"text":hd,
                                "message":"两层偏差均不能直接作为合并结果。以批准图纸为基准，逐层比较上下限，未核准前不放行。"}
                            rule_warnings.append(double_warning)
                        if "φφ" in hd or (note and hd.count(note)>1):
                            rule_warnings.append({"rule":"DIM-DUPLICATE","card_index":ci,"text":hd,"message":"复查前缀和旁注重复"})
                        kind = ("thrust_width_nom" if "止推档" in hd else
                                "main_dia_nom" if "主轴颈" in hd and "φ" in hd else
                                "pin_dia_nom" if re.search("连杆轴?颈",hd) and "φ" in hd else "")
                        label = _dimension_label(hd, note)
                        n = re.search(r"\d+(?:\.\d+)?", label)
                        if n and not double_tol and "φ" in hd.removesuffix(note):
                            tol = _read_deviations(label[n.end():])
                            for source, line, step_tol in step_diameters.get(float(n.group()), []):
                                if tol is not None and step_tol != tol:
                                    rule_warnings.append({"rule":"STEP-SKETCH-TOLERANCE","card_index":ci,
                                        "step_card_index":source,"step_page":review.pages.get(source),"text":hd,"step_text":line,
                                        "if_sketch_controls":interval(n.group(),tol,step_tol),
                                        "message":"同一工序相同直径的正文与附图公差不一致，复核是否同一特征。"})
                        if kind in expected and n:
                            review.allowance(kind,n.group(),expected[kind],hd)
                        if kind in expected:
                            if n and abs(float(n.group())-float(expected[kind]))>0.0001:
                                rule_warnings.append({"rule":"DIM-REVIEW","card_index":ci,"text":hd,
                                    "expected":expected[kind],"message":"与成品尺寸不同，核对工序余量或旧图残留，勿直接全局替换。"})
                            elif n:
                                matches[kind].append(ci)
                                if kind in deviations and double_tol:
                                    approved = deviations[kind]
                                    inline = _read_deviations(base_label[nominal.end():])
                                    independent = _read_deviations(caxa_to_human(d["tol"]))
                                    double_warning["approved_deviations"] = approved
                                    double_warning["inline_vs_drawing"] = interval(n.group(),approved,inline)
                                    double_warning["attribute_vs_drawing"] = (interval(n.group(),approved,independent)
                                        if independent else None)
                                if kind in deviations and not double_tol:
                                    actual = _read_deviations(label[n.end():])
                                    if actual != tuple(deviations[kind]):
                                        rule_warnings.append({"rule":"DIM-TOLERANCE","card_index":ci,"text":hd,
                                            "expected":deviations[kind],"observed":actual,
                                            "limits":interval(n.group(),deviations[kind],actual) if actual else None,
                                            "message":"公差未读出或与图纸偏差不同，请区分工序内控和图纸成品公差。"})
                        for fk in forbidden:
                            if fk in hd:
                                residue_hits.append({"scope": "sketch_dim", "card_index": ci, "pid": d["pid"], "keyword": fk, "text": hd})
                    for t in sk.get("texts", []):
                        ht = caxa_to_human(t.get("text", ""))
                        review.annotations.append((review.page,ht))
                        for fk in forbidden:
                            if fk in ht:
                                residue_hits.append({"scope": "sketch_text", "card_index": ci, "pid": t["pid"], "keyword": fk, "text": ht[:60]})

        # Process-flow consistency audit (dry_run)
        flow_audit = _run_sync_process_flow({"dry_run": True, "doc_index": doc_idx}, caxa_to_human, human_to_caxa)

        if not flow_audit.get("ok"):
            review.unread.append("工艺流程对照")
        for k, indices in matches.items():
            if not indices:
                rule_warnings.append({"rule":"DIM-MISSING","field":k,"expected":expected[k],
                    "message":"未从带对应旁注的附图识别出成品名义值。核查缺项、旁注及旧尺寸，不能视为合格。"})
        if args.get("expected_path"):
            end = call_bridge("list_documents",{})
            if not any(d["index"]==doc_idx and os.path.normcase(os.path.abspath(d.get("path") or "."))==
                       os.path.normcase(os.path.abspath(args["expected_path"])) for d in end.get("documents",[])):
                return {"ok":False,"error":"审核期间文档索引变化，本次结果作废，请重新定位"}
        coverage = review.finish()
        compact = args.get("compact",False)
        total_issues = (
            len(residue_hits)
            + len(header_mismatches)
            + len(overflow_cells)
            + len(page_issues)
            + (flow_audit.get("diff_count", 0) if flow_audit.get("ok") else 0)
            + len(rule_warnings)
        )
        return {
            "ok": True,
            "total_cards": len(cards),
            "total_issues": total_issues,
            "audit_version":"2.8.5",
            "coverage":coverage,
            "compact_omissions": {"DIM-REVIEW":sum(w["rule"]=="DIM-REVIEW" for w in rule_warnings),
                                  "overflow_cells":len(overflow_cells)} if compact else {},
            "matched_dimension_cards": {k:sorted(set(v)) for k,v in matches.items()},
            "summary": {
                "forbidden_residue_count": len(residue_hits),
                "header_mismatch_count": len(header_mismatches),
                "cell_overflow_count": len(overflow_cells),
                "page_number_issue_count": len(page_issues),
                "process_flow_diff_count": flow_audit.get("diff_count", 0) if flow_audit.get("ok") else -1,
                "process_rule_warning_count": len(rule_warnings),
            },
            "process_rule_warnings": [w for w in rule_warnings if not compact or w["rule"]!="DIM-REVIEW"],
            "forbidden_residues": residue_hits[:40],
            "header_mismatches": header_mismatches[:30],
            "overflow_cells": [] if compact else overflow_cells[:30],
            "page_issues": page_issues[:20],
            "process_flow_diffs": (flow_audit.get("diffs", [])[:20] if flow_audit.get("ok") else []),
        }

    # 9. 删除指定工艺卡片
    if name == "capp_delete_card":
        doc_idx = int(args.get("doc_index", -1))
        del_res = call_bridge("delete_card", {"card_index": int(args["card_index"]), "doc_index": doc_idx}, timeout=20.0)
        if not del_res.get("ok"):
            return del_res
        if args.get("renumber_pages", True):
            del_res["page_renumber"] = _run_renumber_pages({"dry_run": False, "doc_index": doc_idx}, caxa_to_human)
        return del_res

    # 10. 一键导出全书工艺摘要（Markdown / JSON / CSV）
    if name == "capp_export_summary":
        doc_idx = int(args.get("doc_index", -1))
        out_path = os.path.abspath(str(args["output_path"]))
        fmt = str(args.get("format", "markdown")).lower()
        include_steps = bool(args.get("include_steps", True))
        include_sketches = bool(args.get("include_sketches", False))

        ci_raw = call_bridge("get_common_info", {"doc_index": doc_idx})
        tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
        if not tree.get("ok"):
            return tree
        common = {k: caxa_to_human(v) for k, v in (ci_raw.get("common_info") or {}).items() if v}
        cards_out: List[Dict[str, Any]] = []

        for c in tree.get("cards", []):
            ci = int(c["card_index"])
            entry: Dict[str, Any] = {
                "card_index": ci,
                "name": c.get("name", ""),
                "template_name": c.get("template_name", ""),
                "is_continue": c.get("is_continue", False),
                "工序号": caxa_to_human(str(c.get("工序号", ""))),
                "工序名称": caxa_to_human(str(c.get("工序名称", ""))),
                "设备名称": caxa_to_human(str(c.get("设备名称", ""))),
                "设备型号": caxa_to_human(str(c.get("设备型号", ""))),
            }
            if include_steps and not _is_sketch_card(c) and not _is_cover_card(c):
                raw = call_bridge("get_card_data", {"card_index": ci, "doc_index": doc_idx})
                steps = []
                if raw.get("ok"):
                    for bt in raw.get("body_tables", []):
                        row_map: Dict[int, Dict[str, str]] = {}
                        for col in bt.get("columns", []):
                            cn = col.get("column_name", "")
                            for cell in col.get("cells", []):
                                t = caxa_to_human(cell.get("text", "")).strip()
                                if t:
                                    row_map.setdefault(int(cell.get("row", 0)), {})[cn] = t
                        for r in sorted(row_map.keys()):
                            steps.append({"row": r, **row_map[r]})
                entry["steps"] = steps
            if include_sketches and _is_sketch_card(c):
                sk = call_bridge("get_card_entities", {"card_index": ci, "max_items": 200, "doc_index": doc_idx})
                if sk.get("ok"):
                    entry["dimensions"] = [caxa_to_human(d.get("display", "")) for d in sk.get("dimensions", [])]
            cards_out.append(entry)

        os.makedirs(os.path.dirname(out_path), exist_ok=True)
        if fmt == "json":
            with open(out_path, "w", encoding="utf-8") as f:
                json.dump({"common_info": common, "total_cards": len(cards_out), "cards": cards_out}, f, ensure_ascii=False, indent=2)
        elif fmt == "csv":
            with open(out_path, "w", encoding="utf-8-sig", newline="") as f:
                w = csv.writer(f)
                w.writerow(["card_index", "is_continue", "工序号", "工序名称", "设备名称", "设备型号", "卡片名", "模板名", "工步摘要"])
                for e in cards_out:
                    st_summary = " | ".join(
                        s.get("工步内容", "") or " ".join(v for k, v in s.items() if k != "row")
                        for s in e.get("steps", [])
                    )[:200]
                    w.writerow([
                        e["card_index"], e["is_continue"], e["工序号"], e["工序名称"],
                        e["设备名称"], e["设备型号"], e["name"], e["template_name"], st_summary,
                    ])
        else:
            lines = ["# CAXA CAPP 工艺文件摘要\n", "## 一、公共信息\n"]
            for k, v in common.items():
                lines.append(f"- **{k}**：{v}")
            lines.append("\n## 二、工序与卡片目录\n")
            lines.append("| 卡片号 | 续页 | 工序号 | 工序名称 | 设备名称 | 设备型号 | 卡片名称 |")
            lines.append("|---:|:---:|---|---|---|---|---|")
            for e in cards_out:
                lines.append(
                    f"| {e['card_index']} | {'是' if e['is_continue'] else ''} | {e['工序号']} | "
                    f"{e['工序名称']} | {e['设备名称']} | {e['设备型号']} | {e['name']} |"
                )
            if include_steps or include_sketches:
                lines.append("\n## 三、详细工步与附图尺寸\n")
                for e in cards_out:
                    if not e.get("steps") and not e.get("dimensions"):
                        continue
                    lines.append(f"### [{e['card_index']}] {e['工序号']} {e['工序名称']} ({e['name']})")
                    for s in e.get("steps", []):
                        body = " | ".join(f"{k}:{v}" for k, v in s.items() if k != "row")
                        lines.append(f"- Row {s['row']}: {body}")
                    if e.get("dimensions"):
                        lines.append("- **附图尺寸**：" + "、".join(e["dimensions"][:40]))
            with open(out_path, "w", encoding="utf-8") as f:
                f.write("\n".join(lines) + "\n")

        return {
            "ok": True,
            "output_path": out_path,
            "format": fmt,
            "total_cards": len(cards_out),
            "bytes": os.path.getsize(out_path),
        }

    return None
