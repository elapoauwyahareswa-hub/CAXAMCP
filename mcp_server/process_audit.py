"""Read-only document review. Rules operate on evidence, never on sample/file names."""
import math
import re
from decimal import Decimal

CONTROL_FIELDS = {
    "part_numbers": ("array", "批准的零件号列表，不含检具号、文件编号"),
    "equipment": ("object", "工序号字符串到设备型号，例如 {\"30\":\"MACHINE-A\"}"),
    "journal_count": ("integer", "主轴颈总数，与 thrust_journal 成对提供"),
    "thrust_journal": ("integer", "止推所在主轴颈编号，按同视图编号与尺寸界线核实"),
    "offset_mm": ("number", "偏心距，核对带中心距旁注的候选，须另核特征"),
    "radial_stock_mm": ("object", "工序号到指定主轴颈外圆图示单边余量 mm，需同时提供 main_dia_nom，同序多种规格须人工区分"),
}
CONTROL_SCHEMA = {"type":"object","additionalProperties":False,
                  "description":"按本机型批准要求填写。未知项省略，勿套用其他机型。",
                  "properties":{k:{"type":t,"description":d} for k,(t,d) in CONTROL_FIELDS.items()}}
CONTROL_SCHEMA["properties"]["part_numbers"]["items"] = {"type":"string"}
for field, t in (("equipment","string"),("radial_stock_mm","number")):
    CONTROL_SCHEMA["properties"][field]["additionalProperties"] = {"type":t}


def validate(controls):
    if not isinstance(controls, dict):
        raise ValueError("controls 应为对象")
    if ("thrust_journal" in controls) != ("journal_count" in controls):
        raise ValueError("请同时给出主轴颈总数和止推轴颈号")
    for key, v in controls.items():
        ok = False
        if key == "part_numbers":
            ok = isinstance(v,list) and v and all(isinstance(x,str) and x.strip() for x in v)
        elif key == "equipment":
            ok = isinstance(v,dict) and v and all(isinstance(k,str) and k.strip() and
                 isinstance(a,str) and a.strip()
                 for k,a in v.items())
        elif key == "radial_stock_mm":
            ok = isinstance(v,dict) and v and all(isinstance(k,str) and k.strip() and
                type(a) in (int,float) and 0<=a<1e5 for k,a in v.items())
        elif key == "offset_mm":
            ok = type(v) in (float,int) and 0<v<1e7
        elif key in ("journal_count","thrust_journal"):
            ok = type(v) is int and (3 if key=="journal_count" else 1)<=v<=99
        if not ok:
            raise ValueError("未知或无效的审核基准 controls."+key)
    if controls.get("thrust_journal",0)>controls.get("journal_count",0):
        raise ValueError("止推编号超出主轴颈总数")


def interval(nominal, approved, observed):
    """Exact decimal limits. A witness is an inclusive boundary in just one interval."""
    def limits(t):
        high, low = (Decimal(str(x)) for x in t)
        n = Decimal(str(nominal))
        return n+low, n+high
    a,b = limits(approved)
    x,y = limits(observed)
    if x>y:
        return {"relation":"上偏差小于下偏差，不能判定"}
    changes = []
    if x!=a:
        changes.append("下限"+("放宽" if x<a else "收紧")+str(abs(x-a)))
    if y!=b:
        changes.append("上限"+("放宽" if y>b else "收紧")+str(abs(y-b)))
    result = {"approved_mm":list(map(str,(a,b,b-a))),"observed_mm":list(map(str,(x,y,y-x))),
              "relation":"，".join(changes) or "一致"}
    if y<a or b<x:
        result["relation"] += "，无交集"
    if x<a or y>b:
        result["false_accept_mm"] = str(x if x<a else y)
    if a<x or b>y:
        result["false_reject_mm"] = str(a if a<x else b)
    return result


def locate_journal(dim, texts, count):
    """Only an unambiguous, complete horizontal number row in the same block qualifies."""
    anchor = dim.get("linear_anchors")
    if not anchor or abs(math.sin(anchor["angle_rad"])) > .05:
        return None
    left,right = sorted((anchor["x1"],anchor["x2"]))
    candidates = {}
    for t in texts:
        label = t.get("text","").strip()
        if (t.get("block_path") == dim.get("block_path") and re.fullmatch(r"[1-9]\d?",label)
                and int(label)<=count and abs(math.sin(t.get("rotation",0)))<.05):
            candidates.setdefault(int(label),[]).append(t)
    if len(candidates)!=count:
        return None
    rows = []
    for first in candidates[1]:
        tol = max(.2,first.get("height",0)*.6)
        row = [[t["x"] for t in candidates[i] if abs(t["y"]-first["y"])<=tol]
               for i in range(1,count+1)]
        if any(len(col)!=1 for col in row):
            continue
        xs = [col[0] for col in row]
        gaps = [b-a for a,b in zip(xs,xs[1:])]
        pitch = min(map(abs,gaps))
        if not (all(g>0 for g in gaps) or all(g<0 for g in gaps)):
            continue
        if max(map(abs,gaps))>1.8*pitch or not 0<right-left<.9*pitch:
            continue
        rows.append(xs)
    if len(rows)!=1:
        return None
    xs = rows[0]
    hits = [i for i,x in enumerate(xs,1) if left<x<right]
    if len(hits)!=1:
        return None
    return {"journal":hits[0],"bounds_x":[round(left,3),round(right,3)],
            "journal_x":[round(x,3) for x in xs],"pid":dim.get("pid")}


class Review:
    def __init__(self, controls, cards, warnings):
        self.c, self.warnings = controls, warnings
        self.stages = {str(x["工序号"]).strip():int(x["card_index"]) for x in cards
                       if x.get("工序号") and not x.get("is_continue")}
        self.seen = set()
        self.needed = set(controls)-{"equipment","journal_count","radial_stock_mm"}
        for k in ("equipment","radial_stock_mm"):
            self.needed.update(k+"."+op for op in controls.get(k,{}))
        self.geometry = []
        self.stock = []
        self.references = []
        self.annotations = []
        self.unread = []
        self.pages = {}
        self.sketches = 0

    def add(self,rule,text,expected=None,level="冲突",**extra):
        item = dict(rule=rule,card_index=self.ci,page=self.page,op=self.op,
                    level=level,text=text,**extra)
        if expected is not None:
            item["expected"] = expected
        self.warnings.append(item)

    def card(self,ci,head,raw,convert):
        h = {k:v[1].strip() for k,v in head.items()}
        self.ci,self.op = ci,h.get("工序号") or h.get("序号","")
        self.page = int(h["总页码"]) if h.get("总页码","").isdigit() else ci+1
        self.pages[ci] = self.page
        c = self.c
        wanted = c.get("equipment",{}).get(self.op)
        if wanted and "设备型号" in h:
            self.seen.add("equipment."+self.op)
            if h["设备型号"].upper()!=wanted.strip().upper():
                self.add("EQUIPMENT",h["设备型号"],wanted)
        self.parts = {s.strip().upper() for s in c.get("part_numbers",[])}
        if h.get("零部件图号"):
            current = {s.upper() for s in re.split(r"[&＆、,，\s]+",h["零部件图号"]) if s}
            if self.parts:
                self.seen.add("part_numbers")
                if current-self.parts:
                    self.add("PART-HEADER",h["零部件图号"],sorted(self.parts))
            else:
                self.parts = current
        for bt in raw.get("body_tables",[]):
            rows = {}
            for col in bt.get("columns",[]):
                for cell in col.get("cells",[]):
                    txt = convert(cell.get("text","")).strip()
                    if txt:
                        rows.setdefault(cell.get("row",0),{})[col.get("column_name","")] = txt
            ordered = [rows[r] for r in sorted(rows)]
            if not ordered:
                continue
            text = re.sub(r"\s+","","".join(r.get("工步内容","") for r in ordered))
            self.steps(text)

    def steps(self,text):
        c = self.c
        for m in re.finditer(r"(旧件号|零件号|零部件图号|件号|图号)[：:]?([A-Za-z0-9][A-Za-z0-9_.-]{2,})",text):
            if re.fullmatch(r"\d+(?:\.\d+){2,}",m[2]) and "旧" not in m[1]:
                continue  # e.g. 总成零件号： followed by section 3.1.1 on its own row
            if self.parts and m[2].upper() not in self.parts:
                self.references.append(m[2])
                self.add("PART-REFERENCE",m[0],sorted(self.parts),
                         "待核" if re.search("禁止|不得|严禁|作废",text[max(0,m.start()-8):m.start()]) else "冲突")
        for m in re.finditer(r"未(?:打|完成|经|按)(\d+)序[^。，；]{0,28}?(?:禁|不得|不准|不允许)转序",text):
            if self.stages.get(m[1],-1)>self.ci:
                self.add("FORWARD-RELEASE",m[0],level="待核",target_card=self.stages[m[1]],
                         message="放行前提引用后续工序，核对转序条件")

    def allowance(self,kind,nominal,finish,hd):
        stock = self.c.get("radial_stock_mm",{})
        if kind!="main_dia_nom" or self.op not in stock:
            return
        self.seen.add("radial_stock_mm."+self.op)
        actual = (Decimal(nominal)-Decimal(str(finish)))/2
        self.stock.append({"page":self.page,"nominal":nominal,"finish":finish,"radial_mm":str(actual)})
        if actual!=Decimal(str(stock[self.op])):
            self.add("RADIAL-STOCK",hd,stock[self.op],"待核",observed_mm=str(actual),
                     message="单边余量=(工序外径−成品外径)/2，须确认同轴颈及同状态")

    def dimension(self,dim,hd,texts):
        c = self.c
        if "thrust_journal" in c and re.search(r"止推[档挡]",hd) and "除止推" not in hd:
            evidence = locate_journal(dim,texts,c["journal_count"])
            if not evidence:
                self.add("THRUST-UNVERIFIED",hd,c["thrust_journal"],"未核实",
                         message="缺少唯一同视图完整编号行或水平界线，须看图")
            else:
                self.seen.add("thrust_journal")
                self.geometry.append(dict(page=self.page,**evidence))
                if evidence["journal"]!=c["thrust_journal"]:
                    self.add("THRUST-LOCATION",hd,c["thrust_journal"],"几何疑点",
                             observed=evidence["journal"],message="界线内主轴颈编号不符，请对照图纸确认")
        if "offset_mm" in c and "中心距" in hd:
            m = re.match(r"\s*(?:\d+\s*[Xx×]\s*)?(\d+(?:\.\d+)?)",hd)
            if m:
                self.seen.add("offset_mm")
                if float(m[1])!=c["offset_mm"]:
                    self.add("OFFSET-CANDIDATE",hd,c["offset_mm"],"待核",message="先核对是否同一偏心特征和工序状态")

    def finish(self):
        for part in sorted(set(self.references)):
            hits = sorted({page for page,txt in self.annotations if part in txt})
            if hits:
                self.warnings.append(dict(rule="PART-SKETCH",text=part,pages=hits,
                    message="正文出现的异号在附图复现，须核对标识用途及受控对应关系"))
        for w in self.warnings:
            if w.get("card_index") in self.pages:
                w.setdefault("page",self.pages[w["card_index"]])
            w.setdefault("level","待核")
        return {"cards_read":len(self.pages),"sketches_read":self.sketches,
                "unread":self.unread,"controls_not_seen":sorted(self.needed-self.seen),
                "geometry":self.geometry,"stock":self.stock,"limits_order":"下限、上限、带宽 (mm)，反例以同一特征同状态为前提",
                "scope":"只核对提供的基准及可识别的语句。未命中不代表合格。几何按编号和界线推定，须复图，禁止自动签发。"}
