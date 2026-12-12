"""Read-only engineering checks on reviewed, normalized shaft evidence. No geometry edits."""
import json
import math
import hashlib
from pathlib import Path
from decimal import Decimal
from collections import Counter, defaultdict

TOOL = {
    "name": "capp_audit_engineering",
    "description": ("只读几何与尺寸链复核。对 shaft-review/1 工艺资料包验算带符号尺寸链及公差、"
        "有限孔轴和指定目标孔贯通、引导接续、STEP轴线、轴颈支承与刀具可达性。"
        "包须先按同一装夹坐标整理，不能直接传 PDF 或 CXP。不需要激活 CAXA。"
        "返回疑点和缺证，绝不自动签发。"),
    "inputSchema":{"type":"object","required":["case_path"],"additionalProperties":False,"properties":{
        "case_path":{"type":"string","description":"本地 shaft-review/1 JSON 文件绝对路径"},
        "expected_sha256":{"type":"string","description":"可选，核验所选资料包哈希"},
        "detail":{"type":"boolean","description":"返回全部链与孔的数值，仅排查用，默认摘要"},
        "include_excerpts":{"type":"boolean","description":"附工艺摘录供判断页码、工序和范围，默认关闭"}
    }}
}


def number(x):
    if type(x) not in (float,int) or not -1e8 < x < 1e8:
        raise ValueError("数值须为有限实数，空值不可替代零")
    return float(x)


def positive(x):
    v=number(x)
    if v<=0:
        raise ValueError("长度、宽度和直径须为正")
    return v


def pair(values):
    lo,hi=map(number,values)
    if lo>hi:
        raise ValueError("区间下限大于上限")
    return lo,hi


def dec(x):
    number(x)
    return Decimal(str(x))


def chain(variables, item):
    """Merge repeated variables before worst-case propagation to retain common datums."""
    coeff=defaultdict(Decimal)
    if not item["terms"]:
        raise ValueError("尺寸链缺项")
    for key,k in item["terms"]:
        coeff[key]+=dec(k)
    nom=lo=hi=Decimal(0)
    rows=[]
    exact=True
    for key,k in coeff.items():
        if not k:
            continue
        v=variables[key]
        n=dec(v["value"])
        if "dev" not in v:
            exact=False
        a,b=v.get("dev",[0,0])
        pair((a,b))
        nominal=k*n
        bounds=[nominal+k*dec(t) for t in (a,b)]
        lo+=min(bounds)
        hi+=max(bounds)
        nom+=nominal
        rows.append(v.get("row"))
    pair(item["band"])
    lower,upper=map(dec,item["band"])
    status=("OUT" if not lower<=nom<=upper else "RANGE" if lo<lower or hi>upper
            else "CONTAINED" if exact else "NOMINAL")
    return dict(id=item["id"],page=item.get("page"),rows=rows,value=float(nom),limits=[float(lo),float(hi)],
                band=item["band"],mode="极值" if exact else "名义或部分公差",status=status,
                scope=item.get("scope",""))


def add(a,b):return tuple(x+y for x,y in zip(a,b))
def sub(a,b):return tuple(x-y for x,y in zip(a,b))
def mul(v,s):return tuple(x*s for x in v)
def dot(a,b):return sum(x*y for x,y in zip(a,b))
def norm(a):return math.sqrt(dot(a,a))
def point(p,u,t):return add(p,mul(u,t))
def clip(x,l):return max(0.,min(x,l))


def pose(values):
    """X axial; B tilts toward +X. C about +X from radial +Y toward +Z."""
    x,y,z,b,c=map(number,values)
    if y!=0:
        raise ValueError("非零横向偏置需显式坐标转换，禁止忽略")
    b,c=math.radians(b), math.radians(c)
    return (x,z*math.cos(c),z*math.sin(c)),(math.sin(b),-math.cos(b)*math.cos(c),-math.cos(b)*math.sin(c))


def closest(a,b):
    """Minimize distance on two closed finite segments. Directions are unit vectors."""
    p,u,l=a
    q,v,h=b
    w=sub(p,q)
    k=dot(u,v)
    e,f=dot(u,w),dot(v,w)
    candidates=[(s,clip(f+k*s,h)) for s in (0.,l)]
    candidates.extend((clip(k*t-e,l),t) for t in (0.,h))
    denom=1-k*k
    if denom>1e-14:
        s=(k*f-e)/denom
        t=f+k*s
        if 0<=s<=l and 0<=t<=h:
            candidates.append((s,t))
    return min((norm(sub(point(p,u,s),point(q,v,t))),s,t) for s,t in candidates)


def connection(a,b,r1,r2):
    dist,s,t=closest(a,b)
    # Swept balls contain both finite cylinders. Disjoint outer bounds prove separation.
    # Moving a small distance from end planes permits a strictly interior witness.
    if dist>=r1+r2:
        kind="分离或仅相切"
    elif dist+r1 < r2 and min(t,b[2]-t)>r1:
        kind="目标孔包住一处完整法截面"
    else:
        kind="需复核"
        for p,u,l,x,q,v,h,r in [(*a,s,*b,r2),(*b,t,*a,r1)]:
            z=sub(point(p,u,x),q)
            y=dot(z,v)
            if 0<y<h and norm(sub(z,mul(v,y)))<r:
                kind="存在相交通道"
    return dict(distance=round(dist,5),at=round(s,5),target_at=round(t,5),result=kind)


def unique(rows):
    result={}
    for row in rows:
        k=row["id"]
        if not isinstance(k,str) or not k.strip() or k in result:
            raise ValueError("缺少或重复复合编号 "+str(k))
        result[k]=row
    return result


def run(data,detail=False):
    if data.get("schema")!="shaft-review/1" or data.get("unit")!="mm" or not data.get("frame"):
        raise ValueError("需 shaft-review/1、毫米与明确装夹坐标")
    chains=unique(data.get("chains",[]))
    bores=unique(data.get("bores",[]))
    if not (chains or bores or data.get("setups")):
        raise ValueError("没有可审数据")
    if len(chains)>4000 or len(bores)>1500 or len(data.get("setups",[]))>100:
        raise ValueError("资料包过大，请分工序")
    issues=[]
    coverage=set()
    def flag(code,ref,note,level="差异",**kw):
        issues.append(dict(rule=code,ref=ref,level=level,note=note,**kw))
    results=[]
    for id,item in chains.items():
        v=chain(data["variables"],item)
        results.append(v)
        if v["status"] in ("OUT","RANGE"):
            flag("CHAIN-"+v["status"],id,"名义值超界" if v["status"]=="OUT" else "极值可能超界",
                 "待核" if v["scope"] or v["status"]=="RANGE" else "差异",evidence=v)
    if any(v["mode"]!="极值" for v in results):
        coverage.add("部分组成环未给公差，仅验程序名义值或已知范围，不能证明工序能力")
    if not results:
        coverage.add("未提供尺寸链")
    if not bores:
        coverage.add("未提供孔系")
    if not data.get("setups"):
        coverage.add("未提供装夹方案")
    if bores and not data.get("bore_op") and any("op" not in v for v in bores.values()):
        coverage.add("孔所属工序缺失，无法关联支撑")
    counts=Counter(r["kind"] for r in bores.values())
    for kind,count in data.get("counts",{}).items():
        if count!=counts[kind]:
            flag("COUNT",kind,"孔数与基准不同",actual=counts[kind],expected=count)
    tol=positive(data.get("alignment_mm",0.05))
    axes={}
    computed={}
    spans=[pair(s) for s in data.get("journal_spans",[])]
    jobs=defaultdict(list)
    offsets=defaultdict(list)
    depths=defaultdict(list)
    for id,row in bores.items():
        p,u=pose(row["pose"])
        depth=positive(row["depth"])
        dia=positive(row["diameter"])
        extra=row.get("compensation")
        if extra is None:
            coverage.add("缺少刀尖补偿，未判有限相交 "+id)
        else:
            over=number(extra)
            if not 0<=over<depth:
                raise ValueError(id+" 刀尖补偿越界")
            axes[id]=(p,u,depth-over)
        jobs[str(row["tool"])].append((depth,id,dia))
        evidence=computed[id]=dict(row=row.get("row"),depth=depth)
        if row.get("cad"):
            ends=[tuple(map(number,x)) for x in row["cad"]]
            if len(ends)!=2 or any(len(x)!=3 for x in ends) or norm(sub(*ends))<1e-7:
                raise ValueError("模型端点无效 "+id)
            errors=[]
            for q in ends:
                z=sub(q,p)
                errors.append(norm(sub(z,mul(u,dot(z,u)))))
            err=max(errors)
            evidence["axis_error"]=round(err,6)
            if err>tol:
                flag("CAD-AXIS",id,"模型轴端到程序轴线偏差超过筛查值","待核",max_mm=round(err,4),threshold=tol,pose=row["pose"],guide=row.get("guide"))
        else:
            coverage.add("有孔未提供对应模型孔轴")
        if row.get("guide") is not None:
            g,w=pose(row["guide"])
            length=positive(row["guide_depth"])
            jobs[str(row["guide_tool"])].append((length,id+"/引导",dia))
            dev=max(norm(sub(g,p)),norm(sub(point(g,w,length),point(p,u,length))))
            evidence["guide_error"]=round(dev,5)
            if dev>tol or length>=depth:
                flag("GUIDE",id,"引导与深钻起点、方向或深度接续异常","待核",
                     error_mm=round(dev,4),guide=row["guide"],pose=row["pose"],rows=[row.get("guide_row"),row.get("row")])
        elif row["kind"] in ("through","oblique"):
            coverage.add("部分深孔未给引导孔")
        if "offset_band" in row:
            val=abs(p[0]-number(row["edge"]))
            lo,hi=pair(row["offset_band"])
            evidence["offset"]=round(val,6)
            if not lo-1e-8<=val<=hi+1e-8:
                offsets[(round(val,5),lo,hi)].append(id)
        if "drawing_depth" in row:
            nominal=positive(row["drawing_depth"])
            depths[(nominal,depth,round(depth-extra,5) if extra is not None else None)].append(id)
    for (value,lo,hi),ids in offsets.items():
        flag("EDGE-X",ids[0],"模型端面至程序入口X与工艺限值不一致，先核实余量和坐标基准","待核",
             value=value,band=[lo,hi],count=len(ids))
    connections=[]
    for id,row in bores.items():
        if row["kind"]!="oblique":
            continue
        target=row.get("target")
        if target not in bores or bores[target]["kind"]!="through":
            flag("PAIR-MISSING",id,"未给出有效的目标主通孔","未核实")
            continue
        if id not in axes or target not in axes:
            continue
        a,b=axes[id],axes[target]
        r=row["diameter"]/2
        info=connection(a,b,r,bores[target]["diameter"]/2)
        info.update(id=id,target=target)
        if info["result"]=="分离或仅相切":
            nearest=min(((closest(a,axes[k])[0],k) for k,v in bores.items()
                         if v["kind"]=="through" and k in axes),default=None)
            flag("OIL-MISS",id,"有效有限孔段与指定主孔无正面积通道",target=target,
                 distance=info["distance"],radius_sum=r+bores[target]["diameter"]/2,
                 nearest=nearest[1] if nearest else None,nearest_distance=round(nearest[0],5) if nearest else None,
                 depth=row["depth"],effective=a[2],pose=row["pose"])
        elif info["result"]=="需复核":
            flag("OIL-UNCERTAIN",id,"近端、偏置或相切，未证明连通","待核",target=target)
        connections.append(info)
    if connections:
        if depths:
            coverage.add("图示钻深与刀尖/有效深度分开列示，起算面及刀尖补偿未经确认")
        coverage.add("仅验理想有限圆柱，几何通道不替代相交面积比例、毛刺及通规验收")
    for tool,op in jobs.items():
        spec=data.get("tools",{}).get(tool,{})
        for name in ("stick","flute","diameter"):
            if spec.get(name) is None:
                coverage.add("T"+tool+" 未提供 "+name)
                continue
            lim=positive(spec[name])
            failures=[j for j in op if (abs(j[2]-lim)>1e-6 if name=="diameter" else j[0]>lim)]
            if failures:
                worst=max(failures)
                flag("TOOL-"+name.upper(),"T"+tool,"核对刀径" if name=="diameter" else
                     "进深大于伸出量" if name=="stick" else "进深大于刃长，核对接续与排屑",
                     "待核" if name=="flute" else "差异",limit=lim,count=len(failures),
                     required=worst[2] if name=="diameter" else worst[0],example=worst[1])
    for s in data.get("setups",[]):
        ref="OP"+str(s["op"])
        if not s.get("tail") or not s.get("end"):
            coverage.add(ref+" 顶尖或夹持端未知")
        elif s["tail"]==s["end"]:
            flag("TAIL-END",ref,"顶尖与卡盘标在同一端，复查装夹形式",end=s["end"])
        if s.get("clamp_range") is None or s.get("grip_diameter") is None:
            coverage.add(ref+" 缺夹持直径或卡爪范围")
        else:
            low,high=pair(s["clamp_range"])
            if not low<=positive(s["grip_diameter"])<=high:
                flag("CLAMP",ref,"夹持直径超出卡爪范围",diameter=s["grip_diameter"],limits=[low,high])
        seen=set()
        for support in s.get("supports",[]):
            n=support["journal"]
            if type(n) is not int or not 1<=n<=len(spans):
                flag("REST-ID",ref,"中心架所指主轴颈不存在或缺坐标",journal=n,count=len(spans))
                continue
            if n in seen:
                flag("REST-DUP",ref,"重复支撑同一主轴颈","待核",journal=n)
            seen.add(n)
            left,right=spans[n-1]
            if support.get("width") is None:
                coverage.add(ref+" 缺托瓦接触宽度")
            else:
                width=positive(support["width"])
                if width>right-left:
                    flag("REST-WIDTH",ref,"支承接触宽度超过整档宽度",journal=n,width=width,available=right-left)
                elif support.get("x") is None:
                    coverage.add(ref+" 托瓦轴向中心待核")
                else:
                    x=number(support["x"])
                    if x-width/2<left or x+width/2>right:
                        flag("REST-EDGE",ref,"支承带越出指定轴颈",journal=n,x=x,width=width,span=[left,right])
            overlap=[k for k,v in bores.items() if v["kind"]=="through" and v.get("journal")==n and
                     str(v.get("op",data.get("bore_op","")))==str(s["op"])]
            if overlap:
                flag("REST-ACCESS",ref,"钻孔与支承同档，核对托瓦避空、退让及转位，不能据此认定碰撞","待核",
                     journal=n,bores=overlap)
        if not s.get("supports"):
            coverage.add(ref+" 支撑方案未给")
    if data.get("setups"):
        coverage.add("未验证动态行程、夹紧力、变形、刀柄和夹具实体干涉，不自动签发")
    ans=dict(ok=True,version="2.8.6",part=data.get("part"),frame=data["frame"],
        scope=data.get("notes",[]),setups=data.get("setups",[]),sources=list(data.get("sources",{})),
        coverage=dict(chains=len(results),chain_states=dict(Counter(v["status"] for v in results)),
            bores=dict(counts),paired=len(connections),axis_checks=sum('axis_error' in e for e in computed.values()),
            guide_checks=sum('guide_error' in e for e in computed.values()),setups=len(data.get("setups",[])),
            connection_states=dict(Counter(t["result"] for t in connections)),unverified=sorted(coverage)),
        depth_groups=[dict(drawing=key[0],tip=key[1],net=key[2],count=len(items),example=items[0]) for key,items in depths.items()],
        findings=issues)
    if detail:
        ans.update(chains=results,bores=computed,connections=connections)
    return ans


def execute(args):
    try:
        path=Path(args["case_path"])
        if not path.is_absolute() or path.suffix.lower()!=".json" or str(path).startswith(("\\\\","//")):
            raise ValueError("请指定本地 JSON 绝对路径")
        with path.open("rb") as f:
            raw=f.read(4_000_001)
        if len(raw)>4_000_000:
            raise ValueError("超过4 MB，请按工序拆分")
        digest=hashlib.sha256(raw).hexdigest()
        if "expected_sha256" in args and digest!=args["expected_sha256"].lower():
            raise ValueError("资料包哈希不一致，请核实版本")
        data=json.loads(raw.decode("utf-8-sig"))
        result=run(data,args.get("detail",False))
        result["sha256"]=digest
        if args.get("include_excerpts"):
            result["excerpts"]=data.get("excerpts",{})
        return result
    except (ValueError,TypeError,KeyError,IndexError,AttributeError,OSError,OverflowError,RecursionError) as exc:
        return {"ok":False,"error":"审核资料无效或不完整，未完成核查。"+str(exc)[:220]}
