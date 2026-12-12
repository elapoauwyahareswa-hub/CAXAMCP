"""Layout, editing, comparison and search tools."""
import math
import os
import re
from typing import Any, Callable, Dict, List, Optional, Tuple

from caxa_client import call_bridge

def _is_sketch_card(c: Dict[str, Any]) -> bool:
    nm = f"{c.get('name', '')} {c.get('template_name', '')}"
    return ("附图" in nm) or ("简图" in nm)


def _is_instruction_card(c: Dict[str, Any]) -> bool:
    nm = f"{c.get('name', '')} {c.get('template_name', '')}"
    if ("封皮" in nm) or ("封面" in nm) or ("流程" in nm) or _is_sketch_card(c):
        return False
    return ("工序" in nm) or ("指导" in nm) or bool(str(c.get("工序号", "")).strip())


def _is_flow_card(c: Dict[str, Any]) -> bool:
    nm = f"{c.get('name', '')} {c.get('template_name', '')}"
    return ("流程" in nm) or ("过程卡" in nm and "工序" not in nm)


def _resolve_op_cards(all_cards: List[Dict[str, Any]], op_no: str) -> Tuple[List[int], List[int]]:
    """Given an operation number (e.g. '30'), return (instruction_card_indices, sketch_card_indices)."""
    want = str(op_no).strip()
    instr_ids: List[int] = []
    sketch_ids: List[int] = []
    for i, c in enumerate(all_cards):
        if not c.get("is_continue") and str(c.get("工序号", "")).strip() == want:
            if _is_sketch_card(c):
                sketch_ids.append(int(c["card_index"]))
            elif _is_instruction_card(c):
                instr_ids.append(int(c["card_index"]))
            for j in range(i + 1, len(all_cards)):
                cj = all_cards[j]
                if not cj.get("is_continue"):
                    break
                if _is_sketch_card(cj):
                    sketch_ids.append(int(cj["card_index"]))
                elif _is_instruction_card(cj):
                    instr_ids.append(int(cj["card_index"]))
            break
    return instr_ids, sketch_ids


def _table_rows_map(tbl: Optional[Dict[str, Any]], caxa_to_human: Callable[[str], str]) -> Tuple[int, List[str], Dict[int, Dict[str, str]]]:
    if not tbl:
        return 0, [], {}
    cols = [c.get("column_name", "") for c in tbl.get("columns", []) if c.get("column_name")]
    rmap: Dict[int, Dict[str, str]] = {}
    for c in tbl.get("columns", []):
        cn = c.get("column_name", "")
        if not cn:
            continue
        for cell in c.get("cells", []):
            r = int(cell.get("row", 0))
            txt = caxa_to_human(cell.get("text", ""))
            if txt != "":
                rmap.setdefault(r, {})[cn] = txt
    return int(tbl.get("row_count", 0)), cols, rmap


# =============================================================================
# Tool Definitions (Layout and editing tools)
# =============================================================================

LAYOUT_TOOLS: List[Dict[str, Any]] = [
    {
        "name": "capp_optimize_sketch_layout",
        "description": (
            "【工序附图一键智能排版神器 — 直接传 card_index 即可！】"
            "自动识别 A4/A3 卡片图框与安全绘图区（绝不破坏表框和标题栏），一次自动完成 5 大排版动作：\n"
            "1) 部件自动聚类：把主视图、局部放大图（A/B 等）、技术要求文字块自动拆分为独立部件；\n"
            "2) 外飘尺寸自动归位：把被拖出图框或拖远的线性尺寸（如总长/轴向长）按阶梯分层自动拉回主视图下方并居中文字；\n"
            "3) 异常字高与标注修复：自动把超大（如 33.5mm/14mm/10mm）或过小（<1.5mm）的尺寸标注与图面文字恢复到国标 3.35~3.5mm；\n"
            "4) 部件尺寸比例均衡与分区零重叠排布：主视图居中放入上半区，局部放大图（含被拖到图框外的放大图！）按统一视觉比例拉回下半区左右两侧，技术说明块居中排入下半区空位，确保全部在图框安全区内且互不遮挡；\n"
            "5) 支持单张（card_index）、多张（card_indices）或全书全部附图（都不传即扫描全书附图），支持 dry_run=true 预览！"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "op_no": {"type": "string", "description": "推荐直接传工序号，如 '30'（自动定位该工序全部附图，无需手查 card_index）"},
                "card_index": {"type": "integer", "description": "单张目标附图卡片序号（若误传指导卡序号会自动跳转到配对附图；都不传则自动优化全书所有附图卡片）"},
                "card_indices": {
                    "type": "array",
                    "items": {"type": "integer"},
                    "description": "可选：批量优化多张附图卡片序号列表，如 [9, 13, 18]",
                },
                "layout_mode": {
                    "type": "string",
                    "enum": ["smart_components", "whole_sketch"],
                    "description": "排版模式：smart_components（默认推荐，部件级聚类+外飘尺寸归位+主视图放大圈匹配+分区重排）或 whole_sketch（整图作为整体缩放居中）",
                    "default": "smart_components",
                },
                "detail_order": {
                    "type": "string",
                    "enum": ["match_callouts", "current_x", "alphabetical"],
                    "description": "局部放大图左右排序规则：match_callouts（默认推荐，按主视图放大圈A/B/C真实左右位置自动对应，若A/B放反会自动纠正！）、current_x（保留当前左右序）、alphabetical（按A→B字母序）",
                    "default": "match_callouts",
                },
                "dry_run": {"type": "boolean", "description": "是否仅诊断预览不实际修改（默认 false）", "default": False},
                "fix_dim_styles": {"type": "boolean", "description": "是否自动修复异常尺寸字高/箭头（默认 true）", "default": True},
                "fix_text_heights": {"type": "boolean", "description": "是否自动修复异常图面文字字高（如 >6mm 或 <1.7mm 恢复为 3.5mm，默认 true）", "default": True},
                "rehome_stray_dims": {"type": "boolean", "description": "是否把拖出图框/偏离过远的线性尺寸拉回阶梯尺寸轨道（默认 true）", "default": True},
                "auto_fit_scale": {"type": "boolean", "description": "超框或比例失调时是否自动等比缩放（默认 true；能1:1放下绝不误缩，缩放时自动锁护标注位置）", "default": True},
                "scale_up_if_small": {"type": "boolean", "description": "部件过小时是否自动放大到合适视觉比例（默认 true）", "default": True},
                "auto_center": {"type": "boolean", "description": "是否自动居中对齐（默认 true）", "default": True},
                "auto_resolve_overlaps": {"type": "boolean", "description": "是否开启锚点安全型自动避让（默认 true：仅调整尺寸线/文字位置，严禁脱锚移离工件，严格限位在图框安全区内）", "default": True},
                "target_dim_height": {"type": "number", "description": "可选：强制指定统一尺寸字高（mm，默认 0 表示自动遵循卡片国标样式约 3.35mm）", "default": 0},
                "target_text_height": {"type": "number", "description": "异常文字恢复的目标字高（mm，默认 3.5）", "default": 3.5},
                "fill_ratio": {"type": "number", "description": "主视图在安全区内的目标占比（默认 0.92）", "default": 0.92},
                "margin_left": {"type": "number", "description": "图框左边距（含装订边，默认 24.5mm）", "default": 24.5},
                "margin_right": {"type": "number", "description": "图框右边距（默认 5.5mm）", "default": 5.5},
                "margin_top": {"type": "number", "description": "图框上边距（含表头区，默认 27mm）", "default": 27.0},
                "margin_bottom": {"type": "number", "description": "图框下边距（含签审栏，默认 18mm）", "default": 18.0},
                "doc_index": {"type": "integer", "default": -1},
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "capp_optimize_table_layout",
        "description": (
            "【工艺卡片表格防文字重叠一键排版】专治 CAXA 工艺卡单元格单行文字过长（>42半角字符 ≈ 21汉字）或「工艺装备」列超宽（>20半角）及含换行符导致文字挤压覆盖的问题！"
            "自动扫描单张、多张或全书所有工序指导卡的「工步内容」列与「工艺装备」列，按安全单行宽度自动拆行重排，首行完整保留「工步号」，"
            "行数紧张时在固定版面内自适应放宽至 44~46 半角，超固定页容量则安全跳过提示拆续页（绝不强行插行破坏表结构）。建议写完表格或最终出图前必调。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "op_no": {"type": "string", "description": "可选：直接传工序号（如 '30'）自动定位该工序指导卡"},
                "card_index": {"type": "integer", "description": "单张卡片序号（不传且 op_no / card_indices 均为空则扫描全书所有工序指导卡）"},
                "card_indices": {"type": "array", "items": {"type": "integer"}, "description": "可选：指定多张卡片序号"},
                "column_name": {"type": "string", "description": "待优化防溢出的主内容列名（默认「工步内容」）", "default": "工步内容"},
                "max_halfwidth": {"type": "integer", "description": "主内容列单行最大半角字符宽度（1汉字=2，推荐 42，默认 42；行数紧张时会自动尝试 44~46 自适应适配固定版面行数）", "default": 42},
                "equip_max_halfwidth": {"type": "integer", "description": "「工艺装备」列单行最大半角宽度（默认 20 ≈ 10 汉字，自动跨行防溢出）", "default": 20},
                "wrap_equipment": {"type": "boolean", "description": "是否同步对超宽的「工艺装备」列自动分行防横向溢出（默认 true）", "default": True},
                "dry_run": {"type": "boolean", "description": "是否仅检查哪些卡片存在超宽溢出而不修改（默认 false）", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "capp_batch_fill_process_table",
        "description": (
            "【整表填卡神器】一次 JSON 调用写完一整DEMO序指导卡的全部工步！"
            "你只需要传入自然语言工步列表 steps=[{\"step_no\":\"1\", \"content\":\"...\", \"equipment\":\"...\"}]，"
            "工具自动清空旧行（clear_existing=true）、自动转换工程符号（φ/±/°/×）、自动对「工步内容」(≤40半角)与「工艺装备」(≤20半角)同步安全拆行杜绝重叠与横向溢出！"
            "若总行数超出固定版面容量会安全拦截并给出超出提示（绝不破坏表结构）。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "op_no": {"type": "string", "description": "可选：直接传工序号（如 '30'），自动定位该工序指导卡，与 card_index 二选一"},
                "card_index": {"type": "integer", "description": "目标工序指导卡序号（与 op_no 二选一；若误传附图序号会自动跳回配对指导卡）"},
                "steps": {
                    "type": "array",
                    "description": "工步数组（按顺序填入正文表）",
                    "items": {
                        "type": "object",
                        "properties": {
                            "step_no": {"type": "string", "description": "工步号，如 '1'、'2'、'3'"},
                            "content": {"type": "string", "description": "工步内容（可任意长，工具会自动安全分行！）"},
                            "equipment": {"type": "string", "description": "可选：工艺装备/刀量夹具名称（过长时也会自动跨行防溢出！）"},
                        },
                        "required": ["content"],
                    },
                },
                "table_name": {"type": "string", "description": "正文表名（默认 '__MAIN__'）", "default": "__MAIN__"},
                "clear_existing": {"type": "boolean", "description": "写入前是否清空原表已有行内容（默认 true）", "default": True},
                "start_row": {"type": "integer", "description": "起始写入行号（默认 0）", "default": 0},
                "max_halfwidth": {"type": "integer", "description": "「工步内容」每行最大半角显示宽度（默认 40）", "default": 40},
                "equip_max_halfwidth": {"type": "integer", "description": "「工艺装备」每行最大半角显示宽度（默认 20 ≈ 10 汉字）", "default": 20},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["steps"],
            "additionalProperties": False,
        },
    },
    {
        "name": "capp_compare_processes",
        "description": (
            "【双工艺文件一键差异对比】对比 CAXA 中已打开的两个工艺文件标签页（doc_index_a vs doc_index_b），"
            "自动列出：1) 公共信息字段差异；2) 工序路线增删改与设备型号变化；3) 可选输出格式化 Markdown 对比报告文件。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "doc_index_a": {"type": "integer", "description": "基准工艺文档索引（来自 caxa_status，如 0 或 1）"},
                "doc_index_b": {"type": "integer", "description": "对比工艺文档索引（来自 caxa_status，如 1 或 2）"},
                "output_md_path": {"type": "string", "description": "可选：把 Markdown 差异报告保存到指定路径"},
            },
            "required": ["doc_index_a", "doc_index_b"],
            "additionalProperties": False,
        },
    },
    {
        "name": "capp_standardize_formatting",
        "description": (
            "【全书格式与工程符号一键规范化】一键清扫全书常见低级格式瑕疵："
            "1) 统一混乱符号（Φ/Ø/ø → %c，+/- → %p，清理首尾及多余连续空格）；"
            "2) 可选全书同步修复附图中的超大/过小异常尺寸样式与图面文字字高（fix_sketches=true）。支持 dry_run=true 预览！"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "fix_cells": {"type": "boolean", "description": "是否清理表头与正文单元格中的不规范符号与多余空格（默认 true）", "default": True},
                "fix_sketches": {"type": "boolean", "description": "是否修复所有附图中的异常尺寸标注样式与异常文字字高（默认 true）", "default": True},
                "dry_run": {"type": "boolean", "description": "是否仅预览不写入（默认 false）", "default": False},
                "doc_index": {"type": "integer", "default": -1},
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "capp_find_and_locate",
        "description": (
            "【全书精准检索定位 — 找卡片/找尺寸零猜测！】"
            "输入任意关键字（如 'DEMO-OLD'），瞬间定位它在公共信息、哪张卡片的哪个表格/列名/行号、"
            "或哪张附图的哪个实体 pid 及坐标，返回可直接喂给写接口的精确坐标！"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "keyword": {"type": "string", "description": "要查找的关键字（区分或忽略大小写由 case_sensitive 控制）"},
                "scope": {
                    "type": "string",
                    "enum": ["all", "common", "headers", "cells", "sketches"],
                    "description": "搜索范围：all（全书，默认）/ common（公共信息）/ headers（表头）/ cells（正文表格）/ sketches（附图尺寸与文字）",
                    "default": "all",
                },
                "case_sensitive": {"type": "boolean", "description": "是否区分大小写（默认 false）", "default": False},
                "max_hits": {"type": "integer", "description": "最多返回命中条数（默认 80）", "default": 80},
                "doc_index": {"type": "integer", "default": -1},
            },
            "required": ["keyword"],
            "additionalProperties": False,
        },
    },
]


# =============================================================================
# Implementations
# =============================================================================

def _impl_optimize_sketch_layout(args: Dict[str, Any]) -> Dict[str, Any]:
    doc_idx = int(args.get("doc_index", -1))
    dry_run = bool(args.get("dry_run", False))

    tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
    all_cards = tree.get("cards", []) if tree.get("ok") else []
    cards_by_idx = {int(c["card_index"]): c for c in all_cards}

    target_indices: List[int] = []
    auto_redirected: List[Dict[str, Any]] = []
    if "card_index" in args and args["card_index"] is not None:
        cid_in = int(args["card_index"])
        if cid_in in cards_by_idx and not _is_sketch_card(cards_by_idx[cid_in]):
            # Smart redirect if caller passed an instruction card index instead of its sketch card!
            att: List[int] = []
            for j in range(cid_in + 1, len(all_cards)):
                cj = all_cards[j]
                if not cj.get("is_continue"):
                    break
                if _is_sketch_card(cj):
                    att.append(int(cj["card_index"]))
            if att:
                target_indices = att
                auto_redirected.append({"from_instruction_card": cid_in, "to_sketch_cards": att})
            else:
                target_indices = [cid_in]
        else:
            target_indices = [cid_in]
    elif args.get("card_indices"):
        target_indices = [int(i) for i in args["card_indices"]]
    elif args.get("op_no") is not None and str(args["op_no"]).strip():
        _, sk = _resolve_op_cards(all_cards, str(args["op_no"]))
        target_indices = sk
    else:
        if not tree.get("ok"):
            return tree
        target_indices = [int(c["card_index"]) for c in all_cards if _is_sketch_card(c)]

    if not target_indices:
        return {"ok": False, "error": "未找到可排版的工艺附图卡片，请检查 card_index 或确认文档包含附图卡。"}

    results = []
    total_fixed_dims = 0
    total_fixed_texts = 0
    total_rehomed = 0
    total_still_overflow = 0

    for cid in target_indices:
        payload = {
            "card_index": cid,
            "doc_index": doc_idx,
            "dry_run": dry_run,
            "layout_mode": str(args.get("layout_mode", "smart_components")),
            "detail_order": str(args.get("detail_order", "match_callouts")),
            "fix_dim_styles": bool(args.get("fix_dim_styles", True)),
            "fix_text_heights": bool(args.get("fix_text_heights", True)),
            "rehome_stray_dims": bool(args.get("rehome_stray_dims", True)),
            "auto_fit_scale": bool(args.get("auto_fit_scale", True)),
            "scale_up_if_small": bool(args.get("scale_up_if_small", True)),
            "auto_center": bool(args.get("auto_center", True)),
            "auto_resolve_overlaps": bool(args.get("auto_resolve_overlaps", True)),
            "target_dim_height": float(args.get("target_dim_height", 0.0)),
            "target_text_height": float(args.get("target_text_height", 3.5)),
            "fill_ratio": float(args.get("fill_ratio", 0.92)),
            "margin_left": float(args.get("margin_left", 24.5)),
            "margin_right": float(args.get("margin_right", 5.5)),
            "margin_top": float(args.get("margin_top", 27.0)),
            "margin_bottom": float(args.get("margin_bottom", 18.0)),
        }
        r = call_bridge("auto_layout_sketch", payload, timeout=45.0)
        entry = {"card_index": cid, "ok": bool(r.get("ok"))}
        if r.get("ok"):
            total_fixed_dims += int(r.get("fixed_dim_styles", 0))
            total_fixed_texts += int(r.get("fixed_text_heights", 0))
            total_rehomed += len(r.get("rehomed_stray_dims", []))
            if r.get("overflowed_after"):
                total_still_overflow += 1
            entry.update({
                "layout_mode": r.get("layout_mode"),
                "detail_order": r.get("detail_order"),
                "callout_positions": r.get("callout_positions", {}),
                "entity_count": r.get("entity_count"),
                "overflowed_before": r.get("overflowed_safe_area"),
                "overflowed_after": r.get("overflowed_after"),
                "fixed_dim_styles": r.get("fixed_dim_styles"),
                "legacy_giant_dims_found": r.get("legacy_giant_dims_found"),
                "fixed_text_heights": r.get("fixed_text_heights"),
                "abnormal_texts_found": r.get("abnormal_texts_found"),
                "rehomed_stray_dims": r.get("rehomed_stray_dims", []),
                "components": r.get("components", []),
                "overlapping_dim_pairs": r.get("overlapping_dim_pairs", []),
                "nudged_overlaps": r.get("nudged_overlaps", 0),
                "safe_canvas_bbox": r.get("safe_canvas_bbox"),
                "sketch_bbox_before": r.get("sketch_bbox_before"),
                "sketch_bbox_after": r.get("sketch_bbox_after"),
            })
        else:
            entry["error"] = r.get("error", "auto_layout_sketch failed")
        results.append(entry)

    return {
        "ok": True,
        "dry_run": dry_run,
        "cards_processed": len(results),
        "summary": {
            "total_fixed_dim_styles": total_fixed_dims,
            "total_fixed_text_heights": total_fixed_texts,
            "total_rehomed_stray_dims": total_rehomed,
            "cards_still_overflowing": total_still_overflow,
        },
        "results": results if len(results) <= 15 else results[:15],
        "next_action": (
            "预览完成；确认无误后将 dry_run 设为 false 正式执行排版。"
            if dry_run else
            "附图智能排版已完成并刷新视图！可调用 capp_switch_card 切到对应附图核对效果，再调用 caxa_save_document 保存。"
        ),
    }


def _impl_optimize_table_layout(
    args: Dict[str, Any],
    caxa_to_human: Callable[[str], str],
    human_to_caxa: Callable[[str, bool], str],
    wrap_caxa_lines: Callable[[str, int], List[str]],
    display_width: Callable[[str], int],
) -> Dict[str, Any]:
    doc_idx = int(args.get("doc_index", -1))
    col_name = str(args.get("column_name", "工步内容"))
    max_hw = int(args.get("max_halfwidth", 42))
    equip_max_hw = int(args.get("equip_max_halfwidth", 20))
    wrap_equip = bool(args.get("wrap_equipment", True))
    dry_run = bool(args.get("dry_run", False))

    tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
    if not tree.get("ok"):
        return tree
    all_cards = tree.get("cards", [])

    if "card_index" in args and args["card_index"] is not None:
        target_indices = [int(args["card_index"])]
    elif args.get("card_indices"):
        target_indices = [int(i) for i in args["card_indices"]]
    elif args.get("op_no") is not None and str(args["op_no"]).strip():
        instr, _ = _resolve_op_cards(all_cards, str(args["op_no"]))
        target_indices = instr
    else:
        target_indices = [int(c["card_index"]) for c in all_cards if _is_instruction_card(c)]

    optimized_cards = []
    needs_continuation_cards = []
    scanned = 0

    for cid in target_indices:
        scanned += 1
        raw = call_bridge("get_card_data", {"card_index": cid, "include_empty": False, "doc_index": doc_idx})
        if not raw.get("ok"):
            continue
        body_tables = raw.get("body_tables", [])
        if not body_tables:
            continue
        main_tbl = body_tables[0]
        for bt in body_tables:
            if bt.get("is_main_table"):
                main_tbl = bt
                break
        tbl_name = main_tbl.get("table_name") or "__MAIN__"
        row_count, cols, rmap = _table_rows_map(main_tbl, caxa_to_human)
        if col_name not in cols or not rmap:
            continue

        # Check if any cell in col_name (or 工艺装备 when wrap_equip=True) overflows or has embedded newline
        has_equip_col = wrap_equip and ("工艺装备" in cols) and (col_name != "工艺装备")
        overflow_rows = []
        for r in sorted(rmap.keys()):
            txt = rmap[r].get(col_name, "")
            if txt and (display_width(txt) > max_hw or "\n" in txt or "\r" in txt):
                overflow_rows.append({"row": r, "col": col_name, "width": display_width(txt), "preview": txt[:30]})
            if has_equip_col:
                eq_txt = rmap[r].get("工艺装备", "")
                if eq_txt and (display_width(eq_txt) > equip_max_hw or "\n" in eq_txt or "\r" in eq_txt):
                    overflow_rows.append({"row": r, "col": "工艺装备", "width": display_width(eq_txt), "preview": eq_txt[:30]})
        if not overflow_rows:
            continue

        # Adaptive wrapping within the fixed A4/A3 card row_count (NEVER call unsafe InsertTableRow!)
        other_cols = [c for c in cols if c != col_name and not (has_equip_col and c == "工艺装备")]
        max_old_row = max(rmap.keys())

        def build_reflow(hw: int, eq_hw: int) -> List[Dict[str, str]]:
            out_rows: List[Dict[str, str]] = []
            for r in range(0, max_old_row + 1):
                row_vals = rmap.get(r)
                if not row_vals:
                    continue
                main_txt = row_vals.get(col_name, "")
                eq_txt = row_vals.get("工艺装备", "") if has_equip_col else ""
                wrapped_main = wrap_caxa_lines(main_txt, hw) if main_txt else []
                wrapped_eq = wrap_caxa_lines(eq_txt, eq_hw) if eq_txt else []
                n_lines = max(len(wrapped_main), len(wrapped_eq), 1)
                for idx in range(n_lines):
                    nr: Dict[str, str] = {}
                    if idx < len(wrapped_main):
                        nr[col_name] = wrapped_main[idx]
                    if has_equip_col and idx < len(wrapped_eq):
                        nr["工艺装备"] = wrapped_eq[idx]
                    if idx == 0:
                        for oc in other_cols:
                            if oc in row_vals and row_vals[oc] != "":
                                nr[oc] = row_vals[oc]
                    out_rows.append(nr)
            return out_rows

        chosen_hw = max_hw
        chosen_eq_hw = equip_max_hw
        new_rows = build_reflow(max_hw, equip_max_hw)
        if row_count > 0 and len(new_rows) > row_count:
            for try_hw, try_eq in ((max(max_hw, 44), max(equip_max_hw, 22)), (max(max_hw, 46), max(equip_max_hw, 24))):
                cand = build_reflow(try_hw, try_eq)
                if len(cand) <= row_count:
                    new_rows = cand
                    chosen_hw = try_hw
                    chosen_eq_hw = try_eq
                    break

        if row_count > 0 and len(new_rows) > row_count:
            needs_continuation_cards.append({
                "card_index": cid,
                "table_name": tbl_name,
                "max_card_rows": row_count,
                "needed_rows": len(new_rows),
                "overflow_rows_found": len(overflow_rows),
                "reason": f"固定版面卡片仅 {row_count} 行，拆行后需 {len(new_rows)} 行；已安全跳过（绝不强行插行破坏表结构），建议将多余工步拆分至续页或精简文字。",
            })
            continue

        card_rec: Dict[str, Any] = {
            "card_index": cid,
            "table_name": tbl_name,
            "overflow_rows_found": len(overflow_rows),
            "used_halfwidth": chosen_hw,
            "used_equip_halfwidth": chosen_eq_hw,
            "old_used_rows": max_old_row + 1,
            "new_used_rows": len(new_rows),
            "max_card_rows": row_count,
            "sample_overflows": overflow_rows[:5],
        }

        if not dry_run:
            total_clear_rows = row_count or max(max_old_row + 1, len(new_rows))
            edits: List[Dict[str, Any]] = []
            for r in range(total_clear_rows):
                nr = new_rows[r] if r < len(new_rows) else {}
                for cn in cols:
                    val = nr.get(cn, "")
                    edits.append({
                        "table_name": tbl_name,
                        "column_name": cn,
                        "row": r, "record": r,
                        "text": human_to_caxa(val, False) if val else "",
                    })
            wres = call_bridge("write_card_cells", {"card_index": cid, "edits": edits, "doc_index": doc_idx}, timeout=45.0)
            card_rec["written_ok"] = bool(wres.get("ok") and not wres.get("failures"))
            card_rec["cells_written"] = wres.get("written", len(edits))

        optimized_cards.append(card_rec)

    return {
        "ok": True,
        "dry_run": dry_run,
        "cards_scanned": scanned,
        "cards_needing_optimization": len(optimized_cards),
        "cards_needing_continuation": len(needs_continuation_cards),
        "max_halfwidth": max_hw,
        "details": optimized_cards,
        "needs_continuation_cards": needs_continuation_cards,
        "next_action": (
            "预览完成；如需正式自动重排消重叠，请设置 dry_run=false 重新调用。"
            if dry_run else
            (f"已安全重排 {len(optimized_cards)} DEMO艺卡（零插行破坏风险）；另有 {len(needs_continuation_cards)} 张内容超固定页容量需拆分续页。"
             if (optimized_cards or needs_continuation_cards) else "全书表格排版良好，未发现超宽重叠单元格！")
        ),
    }


def _impl_batch_fill_process_table(
    args: Dict[str, Any],
    caxa_to_human: Callable[[str], str],
    human_to_caxa: Callable[[str, bool], str],
    wrap_caxa_lines: Callable[[str, int], List[str]],
) -> Dict[str, Any]:
    doc_idx = int(args.get("doc_index", -1))
    cid_arg = args.get("card_index")
    op_no_arg = args.get("op_no")
    if cid_arg is None and (op_no_arg is None or not str(op_no_arg).strip()):
        return {"ok": False, "error": "请提供 card_index 或 op_no（如 '30'）指定目标工序指导卡。"}
    tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
    all_cards = tree.get("cards", []) if tree.get("ok") else []
    if cid_arg is not None:
        cid = int(cid_arg)
        # Smart redirect if caller passed a sketch card index instead of its parent instruction card
        cmeta = next((c for c in all_cards if int(c["card_index"]) == cid), None)
        if cmeta and _is_sketch_card(cmeta):
            pid = cmeta.get("parent_card_id")
            parent = next((c for c in all_cards if c.get("card_id") == pid and _is_instruction_card(c)), None)
            if parent:
                cid = int(parent["card_index"])
    else:
        instr, _ = _resolve_op_cards(all_cards, str(op_no_arg))
        if not instr:
            return {"ok": False, "error": f"未找到工序号为 '{op_no_arg}' 的工序指导卡。"}
        cid = instr[0]
    steps = args.get("steps") or []
    if not steps or int(args.get("start_row",0)) < 0:
        return {"ok":False, "error":"工步不能为空，起始行必须非负。"}
    tbl_name = str(args.get("table_name", "__MAIN__"))
    clear_existing = bool(args.get("clear_existing", True))
    start_row = int(args.get("start_row", 0))
    max_hw = int(args.get("max_halfwidth", 40))
    equip_max_hw = int(args.get("equip_max_halfwidth", 20))

    raw = call_bridge("get_card_data", {"card_index": cid, "include_empty": False, "doc_index": doc_idx})
    if not raw.get("ok"):
        return raw
    body_tables = raw.get("body_tables", [])
    if not body_tables:
        return {"ok": False, "error": f"卡片 {cid} 没有正文表格。"}

    main_tbl = body_tables[0]
    for bt in body_tables:
        if tbl_name == "__MAIN__" and bt.get("is_main_table"):
            main_tbl = bt
            break
        if bt.get("table_name") == tbl_name:
            main_tbl = bt
            break
    real_tbl_name = main_tbl.get("table_name") or "__MAIN__"
    row_count, cols, rmap = _table_rows_map(main_tbl, caxa_to_human)
    col_step = "工步号" if "工步号" in cols else None
    col_content = "工步内容" if "工步内容" in cols else (cols[1] if len(cols) > 1 else cols[0])
    col_equip = "工艺装备" if "工艺装备" in cols else None

    def expand_steps(hw: int, eq_hw: int) -> List[Dict[str, str]]:
        out: List[Dict[str, str]] = []
        for s_idx, st in enumerate(steps):
            sno = str(st.get("step_no") if st.get("step_no") is not None else (s_idx + 1))
            content = str(st.get("content", ""))
            equip = str(st.get("equipment", "") or "")
            c_lines = wrap_caxa_lines(content, hw) if content else [""]
            e_lines = wrap_caxa_lines(equip, eq_hw) if (equip and col_equip) else []
            n_lines = max(len(c_lines), len(e_lines), 1)
            for li in range(n_lines):
                row_obj: Dict[str, str] = {col_content: c_lines[li] if li < len(c_lines) else ""}
                if col_step:
                    row_obj[col_step] = sno if li == 0 else ""
                if col_equip:
                    row_obj[col_equip] = e_lines[li] if li < len(e_lines) else ""
                out.append(row_obj)
        return out

    chosen_hw = max_hw
    chosen_eq_hw = equip_max_hw
    expanded_rows = expand_steps(max_hw, equip_max_hw)
    if row_count > 0 and start_row + len(expanded_rows) > row_count:
        for try_hw, try_eq in ((max(max_hw, 44), max(equip_max_hw, 22)), (max(max_hw, 46), max(equip_max_hw, 24))):
            cand = expand_steps(try_hw, try_eq)
            if start_row + len(cand) <= row_count:
                expanded_rows = cand
                chosen_hw = try_hw
                chosen_eq_hw = try_eq
                break

    end_row = start_row + len(expanded_rows)
    if row_count > 0 and end_row > row_count:
        return {
            "ok": False,
            "error": f"卡片 {cid} 固定版面容量为 {row_count} 行，当前工步安全拆行后需要 {end_row} 行（超出 {end_row - row_count} 行）。请精简文字或拆分至续页卡片。",
            "max_card_rows": row_count,
            "needed_rows": end_row,
        }

    max_existing_row = max(rmap.keys()) if rmap else -1
    clear_until = min(row_count if row_count > 0 else 999, max(end_row, (max_existing_row + 1) if clear_existing else end_row))
    edits: List[Dict[str, Any]] = []

    target_cols = [c for c in (col_step, col_content, col_equip) if c]
    if clear_existing:
        target_cols = cols

    # A previous merged record can compact blank lines on reload. Assign
    # a separate record to each row when replacing the entire table.
    full_write = clear_existing and start_row == 0
    if full_write and row_count:
        clear_until = row_count
    for r in range(start_row, clear_until):
        idx = r - start_row
        row_obj = expanded_rows[idx] if 0 <= idx < len(expanded_rows) else {}
        for cn in target_cols:
            val = row_obj.get(cn, "")
            edits.append({
                "table_name": real_tbl_name,
                "column_name": cn,
                "row": r, **({"record": r} if full_write else {}),
                "text": human_to_caxa(val, False) if val else "",
            })

    wres = call_bridge("write_card_cells", {"card_index": cid, "edits": edits, "doc_index": doc_idx}, timeout=45.0)
    return {
        "ok": bool(wres.get("ok") and not wres.get("failures")),
        "card_index": cid,
        "table_name": real_tbl_name,
        "steps_input": len(steps),
        "rows_written": len(expanded_rows),
        "max_card_rows": row_count,
        "used_halfwidth": chosen_hw,
        "used_equip_halfwidth": chosen_eq_hw,
        "preview_lines": [r.get(col_content, "") for r in expanded_rows[:20]],
        "preview_equip_lines": [r.get(col_equip, "") for r in expanded_rows[:20]] if col_equip else [],
        "bridge_result": {"written": wres.get("written"), "failures": wres.get("failures", [])},
    }


def _impl_compare_processes(args: Dict[str, Any], caxa_to_human: Callable[[str], str]) -> Dict[str, Any]:
    doc_a = int(args["doc_index_a"])
    doc_b = int(args["doc_index_b"])
    out_md = str(args.get("output_md_path") or "").strip()

    docs = call_bridge("list_documents", {})
    doc_map = {int(d["index"]): d.get("path") or d.get("title") or f"doc_{d['index']}" for d in docs.get("documents", [])}

    ci_a = call_bridge("get_common_info", {"doc_index": doc_a})
    ci_b = call_bridge("get_common_info", {"doc_index": doc_b})
    if not ci_a.get("ok"):
        return {"ok": False, "error": f"读取文档 A (doc_index={doc_a}) 公共信息失败: {ci_a.get('error')}"}
    if not ci_b.get("ok"):
        return {"ok": False, "error": f"读取文档 B (doc_index={doc_b}) 公共信息失败: {ci_b.get('error')}"}

    info_a = {k: caxa_to_human(v) for k, v in ci_a.get("common_info", {}).items() if v != ""}
    info_b = {k: caxa_to_human(v) for k, v in ci_b.get("common_info", {}).items() if v != ""}
    common_diffs = []
    for k in sorted(set(info_a.keys()) | set(info_b.keys())):
        va, vb = info_a.get(k, ""), info_b.get(k, "")
        if va != vb:
            common_diffs.append({"field": k, "doc_a": va, "doc_b": vb})

    ta = call_bridge("get_card_tree", {"doc_index": doc_a})
    tb = call_bridge("get_card_tree", {"doc_index": doc_b})
    if not ta.get("ok") or not tb.get("ok"):
        return {"ok": False, "error": "读取卡片树失败"}

    def extract_ops(cards: List[Dict[str, Any]]) -> Tuple[Dict[str, Dict[str, str]], List[str]]:
        ops: Dict[str, Dict[str, str]] = {}
        seq: List[str] = []
        for c in cards:
            if not _is_instruction_card(c) or c.get("is_continue"):
                continue
            opno = str(c.get("工序号", "")).strip()
            if not opno:
                continue
            if opno not in ops:
                seq.append(opno)
            ops[opno] = {
                "op_no": opno,
                "name": str(c.get("工序名称", "")).strip() or str(c.get("name", "")),
                "equip_name": str(c.get("设备名称", "")).strip(),
                "equip_model": str(c.get("设备型号", "")).strip(),
            }
        return ops, seq

    ops_a, seq_a = extract_ops(ta.get("cards", []))
    ops_b, seq_b = extract_ops(tb.get("cards", []))
    keys_a, keys_b = set(ops_a.keys()), set(ops_b.keys())

    only_in_a = [ops_a[k] for k in sorted(keys_a - keys_b, key=lambda x: (int(x) if x.isdigit() else 9999, x))]
    only_in_b = [ops_b[k] for k in sorted(keys_b - keys_a, key=lambda x: (int(x) if x.isdigit() else 9999, x))]
    modified_ops = []
    for k in sorted(keys_a & keys_b, key=lambda x: (int(x) if x.isdigit() else 9999, x)):
        oa, ob = ops_a[k], ops_b[k]
        if oa["name"] != ob["name"] or oa["equip_model"] != ob["equip_model"]:
            modified_ops.append({"op_no": k, "doc_a": oa, "doc_b": ob})

    common_seq_a = [k for k in seq_a if k in keys_b]
    common_seq_b = [k for k in seq_b if k in keys_a]
    reordered_ops = []
    if common_seq_a != common_seq_b:
        pos_a = {k: i for i, k in enumerate(common_seq_a)}
        pos_b = {k: i for i, k in enumerate(common_seq_b)}
        for k in common_seq_a:
            if pos_a[k] != pos_b[k]:
                reordered_ops.append({
                    "op_no": k,
                    "name": ops_b[k]["name"],
                    "pos_in_a": pos_a[k] + 1,
                    "pos_in_b": pos_b[k] + 1,
                })

    # Compare physical content by stable card ID for copies of a common
    # template. Page order or a duplicated operation number is not an ID.
    def contents(index, cards):
        records, inconsistencies, unreadable = {}, [], []
        for card in cards:
            ci = card["card_index"]
            tag = re.match(r"^\s*(\d+)(?=\D)",card.get("name",""))
            op = str(card.get("工序号","")).strip()
            if tag and op and not card.get("is_continue") and tag.group(1) != op:
                inconsistencies.append({"doc":index,"card_index":ci,"title":card["name"],"op_no":op})
            data = call_bridge("get_card_data", {"doc_index":index,"card_index":ci})
            if not data.get("ok"):
                unreadable.append(ci)
                continue
            cells = [(table.get("table_name",""), col.get("column_name"), cell.get("row"), cell["text"])
                     for table in data.get("body_tables",[]) for col in table.get("columns",[])
                     for cell in col.get("cells",[]) if cell.get("text")]
            sketch = []
            if _is_sketch_card(card):
                sk = call_bridge("get_card_entities", {"doc_index":index,"card_index":ci,"max_items":2000})
                if not sk.get("ok"):
                    unreadable.append(ci)
                sketch = sorted([d.get("display","") for d in sk.get("dimensions",[])] +
                                [v.get("text","") for v in sk.get("texts",[])])
            records[card["card_id"]] = (ci,cells,sketch)
        return records, inconsistencies, unreadable

    ra, ma, ua = contents(doc_a,ta["cards"])
    rb, mb, ub = contents(doc_b,tb["cards"])
    changed = []
    for k in sorted(ra.keys() & rb.keys()):
        ia, a_body, a_sk = ra[k]
        ib, b_body, b_sk = rb[k]
        if a_body != b_body or a_sk != b_sk:
            changed.append({"card_id": k,"index_a":ia,"index_b":ib,"body":a_body!=b_body,"labels":a_sk!=b_sk})
    unmatched = len(ra.keys() ^ rb.keys())
    md_written = ""
    if out_md:
        lines = [
            f"# 工艺文件差异对比报告",
            f"- 基准文档 A (`doc_index={doc_a}`): `{doc_map.get(doc_a, doc_a)}`（共 {len(ta.get('cards', []))} 页）",
            f"- 对比文档 B (`doc_index={doc_b}`): `{doc_map.get(doc_b, doc_b)}`（共 {len(tb.get('cards', []))} 页）",
            "",
            "## 1. 公共信息差异",
            "| 字段 | 文档 A | 文档 B |",
            "|---|---|---|",
        ]
        for d in common_diffs:
            lines.append(f"| {d['field']} | {d['doc_a']} | {d['doc_b']} |")
        lines += [
            "",
            f"## 2. 工序路线差异（仅A有 {len(only_in_a)} 项 / 仅B有 {len(only_in_b)} 项 / 名称或设备变化 {len(modified_ops)} 项 / 顺序调整 {len(reordered_ops)} 项）",
        ]
        if only_in_a:
            lines.append("\n### 仅文档 A 存在")
            for o in only_in_a:
                lines.append(f"- Op {o['op_no']}: {o['name']} ({o['equip_model']})")
        if only_in_b:
            lines.append("\n### 仅文档 B 存在")
            for o in only_in_b:
                lines.append(f"- Op {o['op_no']}: {o['name']} ({o['equip_model']})")
        if modified_ops:
            lines.append("\n### 工序名称或设备变化")
            lines.append("| 工序号 | 文档 A | 文档 B |")
            lines.append("|---|---|---|")
            for m in modified_ops:
                lines.append(f"| {m['op_no']} | {m['doc_a']['name']} ({m['doc_a']['equip_model']}) | {m['doc_b']['name']} ({m['doc_b']['equip_model']}) |")
        if reordered_ops:
            lines.append("\n### 工序顺序调整")
            lines.append("| 工序号 | 工序名称 | 文档 A 位序 | 文档 B 位序 |")
            lines.append("|---|---|---|---|")
            for ro in reordered_ops:
                lines.append(f"| {ro['op_no']} | {ro['name']} | #{ro['pos_in_a']} | #{ro['pos_in_b']} |")
        lines += ["", "## 3. 同源卡片复核", f"正文或标注变化 {len(changed)} 张，标题与工序号冲突 {len(ma+mb)} 张，未匹配 ID {unmatched} 个，读取失败 {len(ua)+len(ub)} 张。",
                  "按卡片 ID 比较正文和附图标注文字。不同来源的文件请核实 ID 是否同源。几何位置需另行目视核实。"]
        for v in ma+mb:
            lines.append(f"- 文档 {v['doc']} 第 {v['card_index']+1} 页，标题 {v['title']} 与表头 {v['op_no']} 不符")
        for v in changed:
            lines.append(f"- A 第 {v['index_a']+1} 页，B 第 {v['index_b']+1} 页，变化项 " +
                         "、".join(k for k,x in (("正文",v["body"]),("附图标注",v["labels"])) if x))
        os.makedirs(os.path.dirname(os.path.abspath(out_md)), exist_ok=True)
        with open(out_md, "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
        md_written = out_md

    return {
        "ok": True,
        "doc_a": {"index": doc_a, "path": doc_map.get(doc_a, ""), "card_count": len(ta.get("cards", []))},
        "doc_b": {"index": doc_b, "path": doc_map.get(doc_b, ""), "card_count": len(tb.get("cards", []))},
        "common_info_diffs": common_diffs,
        "only_in_a": only_in_a,
        "only_in_b": only_in_b,
        "modified_ops": modified_ops,
        "reordered_ops": reordered_ops,
        "sequence_changed": bool(reordered_ops),
        "changed_card_contents": changed, "header_conflicts":ma+mb,
        "unmatched_card_ids":unmatched,"unreadable":{"a":ua,"b":ub},
        "output_md_path": md_written,
    }


def _impl_standardize_formatting(
    args: Dict[str, Any],
    caxa_to_human: Callable[[str], str],
    human_to_caxa: Callable[[str, bool], str],
) -> Dict[str, Any]:
    doc_idx = int(args.get("doc_index", -1))
    fix_cells = bool(args.get("fix_cells", True))
    fix_sketches = bool(args.get("fix_sketches", True))
    dry_run = bool(args.get("dry_run", False))

    tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
    if not tree.get("ok"):
        return tree
    all_cards = tree.get("cards", [])

    def clean_text(raw_caxa: str) -> Tuple[str, bool]:
        if not raw_caxa:
            return raw_caxa, False
        s = raw_caxa
        s = s.replace("Φ", "%c").replace("Ø", "%c").replace("ø", "%c").replace("φ", "%c")
        s = s.replace("+/-", "%p").replace("+-", "%p").replace("±", "%p")
        # Trim leading/trailing whitespace and collapse 3+ consecutive spaces
        s2 = re.sub(r"[ \t]{3,}", "  ", s.strip())
        return s2, (s2 != raw_caxa)

    cell_fixes = 0
    cell_samples = []
    if fix_cells:
        for c in all_cards:
            cid = int(c["card_index"])
            raw = call_bridge("get_card_data", {"card_index": cid, "include_empty": False, "doc_index": doc_idx})
            if not raw.get("ok"):
                continue
            edits = []
            for tkey, tbl in [("__HEAD__", raw.get("header_table"))] + [(bt.get("table_name") or "__MAIN__", bt) for bt in raw.get("body_tables", [])]:
                if not tbl:
                    continue
                for col in tbl.get("columns", []):
                    cn = col.get("column_name", "")
                    for cell in col.get("cells", []):
                        orig = cell.get("text", "")
                        cleaned, changed = clean_text(orig)
                        if changed:
                            cell_fixes += 1
                            edits.append({"table_name": tkey, "column_name": cn, "row": int(cell.get("row", 0)), "text": cleaned})
                            if len(cell_samples) < 25:
                                cell_samples.append({"card_index": cid, "col": cn, "old": orig, "new": cleaned})
            if edits and not dry_run:
                call_bridge("write_card_cells", {"card_index": cid, "edits": edits, "doc_index": doc_idx})

    sketch_dims_fixed = 0
    sketch_texts_fixed = 0
    sketches_checked = 0
    if fix_sketches:
        for c in all_cards:
            if not _is_sketch_card(c):
                continue
            sketches_checked += 1
            cid = int(c["card_index"])
            r = call_bridge(
                "auto_layout_sketch",
                {
                    "card_index": cid,
                    "doc_index": doc_idx,
                    "dry_run": dry_run,
                    "layout_mode": "whole_sketch",
                    "fix_dim_styles": True,
                    "fix_text_heights": True,
                    "rehome_stray_dims": False,
                    "auto_fit_scale": False,
                    "auto_center": False,
                },
                timeout=30.0,
            )
            if r.get("ok"):
                sketch_dims_fixed += int(r.get("fixed_dim_styles" if not dry_run else "legacy_giant_dims_found", 0))
                sketch_texts_fixed += int(r.get("fixed_text_heights" if not dry_run else "abnormal_texts_found", 0))

    return {
        "ok": True,
        "dry_run": dry_run,
        "cell_format_fixes": cell_fixes,
        "cell_fix_samples": cell_samples,
        "sketches_checked": sketches_checked,
        "sketch_dim_styles_fixed": sketch_dims_fixed,
        "sketch_text_heights_fixed": sketch_texts_fixed,
    }


def _impl_find_and_locate(args: Dict[str, Any], caxa_to_human: Callable[[str], str]) -> Dict[str, Any]:
    kw = str(args["keyword"])
    if not kw:
        return {"ok": False, "error": "keyword 不能为空"}
    scope = str(args.get("scope", "all"))
    cs = bool(args.get("case_sensitive", False))
    max_hits = int(args.get("max_hits", 80))
    doc_idx = int(args.get("doc_index", -1))

    kw_cmp = kw if cs else kw.lower()

    def matched(s: str) -> bool:
        if not s:
            return False
        return (kw_cmp in s) if cs else (kw_cmp in s.lower())

    hits: List[Dict[str, Any]] = []

    if scope in ("all", "common"):
        ci = call_bridge("get_common_info", {"doc_index": doc_idx})
        if ci.get("ok"):
            for k, v in ci.get("common_info", {}).items():
                hv = caxa_to_human(v)
                if matched(hv):
                    hits.append({"scope": "common", "field": k, "text": hv})
                    if len(hits) >= max_hits:
                        return {"ok": True, "keyword": kw, "total_hits": len(hits), "truncated": True, "hits": hits}

    tree = call_bridge("get_card_tree", {"doc_index": doc_idx})
    if not tree.get("ok"):
        return tree
    all_cards = tree.get("cards", [])

    for c in all_cards:
        cid = int(c["card_index"])
        cname = str(c.get("name", ""))
        if scope in ("all", "headers", "cells"):
            raw = call_bridge("get_card_data", {"card_index": cid, "include_empty": False, "doc_index": doc_idx})
            if raw.get("ok"):
                if scope in ("all", "headers") and raw.get("header_table"):
                    for col in raw["header_table"].get("columns", []):
                        cn = col.get("column_name", "")
                        for cell in col.get("cells", []):
                            hv = caxa_to_human(cell.get("text", ""))
                            if matched(hv):
                                hits.append({"scope": "header", "card_index": cid, "card_name": cname, "table_name": "__HEAD__", "column_name": cn, "row": int(cell.get("row", 0)), "text": hv})
                                if len(hits) >= max_hits:
                                    return {"ok": True, "keyword": kw, "total_hits": len(hits), "truncated": True, "hits": hits}
                if scope in ("all", "cells"):
                    for bt in raw.get("body_tables", []):
                        tn = bt.get("table_name") or "__MAIN__"
                        for col in bt.get("columns", []):
                            cn = col.get("column_name", "")
                            for cell in col.get("cells", []):
                                hv = caxa_to_human(cell.get("text", ""))
                                if matched(hv):
                                    hits.append({"scope": "cell", "card_index": cid, "card_name": cname, "table_name": tn, "column_name": cn, "row": int(cell.get("row", 0)), "text": hv})
                                    if len(hits) >= max_hits:
                                        return {"ok": True, "keyword": kw, "total_hits": len(hits), "truncated": True, "hits": hits}

        if scope in ("all", "sketches") and _is_sketch_card(c):
            ents = call_bridge("get_card_entities", {"card_index": cid, "max_items": 500, "doc_index": doc_idx})
            if ents.get("ok"):
                for d in ents.get("dimensions", []):
                    hd = caxa_to_human(d.get("display", ""))
                    if matched(hd) or matched(d.get("base_value", "")):
                        hits.append({"scope": "sketch_dim", "card_index": cid, "card_name": cname, "pid": d.get("pid"), "display": hd, "x": d.get("x"), "y": d.get("y")})
                        if len(hits) >= max_hits:
                            return {"ok": True, "keyword": kw, "total_hits": len(hits), "truncated": True, "hits": hits}
                for t in ents.get("texts", []):
                    ht = caxa_to_human(t.get("text", ""))
                    if matched(ht):
                        hits.append({"scope": "sketch_text", "card_index": cid, "card_name": cname, "pid": t.get("pid"), "text": ht, "x": t.get("x"), "y": t.get("y")})
                        if len(hits) >= max_hits:
                            return {"ok": True, "keyword": kw, "total_hits": len(hits), "truncated": True, "hits": hits}

    return {"ok": True, "keyword": kw, "total_hits": len(hits), "truncated": False, "hits": hits}


def execute_layout_tool(
    name: str,
    args: Dict[str, Any],
    caxa_to_human: Callable[[str], str],
    human_to_caxa: Callable[[str, bool], str],
    wrap_caxa_lines: Callable[[str, int], List[str]],
    display_width: Callable[[str], int],
) -> Optional[Dict[str, Any]]:
    if name == "capp_optimize_sketch_layout":
        return _impl_optimize_sketch_layout(args)
    if name == "capp_optimize_table_layout":
        return _impl_optimize_table_layout(args, caxa_to_human, human_to_caxa, wrap_caxa_lines, display_width)
    if name == "capp_batch_fill_process_table":
        return _impl_batch_fill_process_table(args, caxa_to_human, human_to_caxa, wrap_caxa_lines)
    if name == "capp_compare_processes":
        return _impl_compare_processes(args, caxa_to_human)
    if name == "capp_standardize_formatting":
        return _impl_standardize_formatting(args, caxa_to_human, human_to_caxa)
    if name == "capp_find_and_locate":
        return _impl_find_and_locate(args, caxa_to_human)
    return None
