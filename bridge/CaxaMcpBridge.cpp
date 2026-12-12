#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <oleauto.h>
#include <comdef.h>
#include <atomic>
#include <string>
#include <vector>
#include <set>
#include <map>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <mutex>
#include <algorithm>
#include <cmath>
#include "mini_json.hpp"

#import "CappService.dll" raw_interfaces_only rename_namespace("CxSvc") no_auto_exclude
#import "DbCAPPCard.dll" raw_interfaces_only rename_namespace("CxCard") no_auto_exclude
#import "DbCappText.dll" raw_interfaces_only rename_namespace("CxCTxt") no_auto_exclude
#import "DbAnnotate.dll" raw_interfaces_only rename_namespace("CxAnn") no_auto_exclude
#import "DbText.dll" raw_interfaces_only rename_namespace("CxTxt") no_auto_exclude

// {A7B8C9D0-1234-4F56-9A7B-8C9D0E1F2026}
static const GUID CLSID_CaxaMcpBridge =
    { 0xa7b8c9d0, 0x1234, 0x4f56, { 0x9a, 0x7b, 0x8c, 0x9d, 0x0e, 0x1f, 0x20, 0x26 } };

extern "C" bool mfc_open_document_file(const wchar_t* path);
extern "C" void crx_regen_active_view();
extern "C" bool crx_target_document(const wchar_t* path, int action);

static const wchar_t* kPipeName = L"\\\\.\\pipe\\caxa_capp_2026_mcp";
static const UINT WM_MCP_EXEC   = WM_APP + 0x101;

static HMODULE g_hModule = nullptr;
static std::atomic<long> g_cObjects{0};
static std::atomic<bool> g_started{false};
static std::atomic<bool> g_stopPipe{false};

static CxSvc::ICxDraftModuleAPI* g_pApi = nullptr;
static CxSvc::ICxServer* g_pServer = nullptr;
static HWND g_hDispatchWnd = nullptr;
static HANDLE g_hPipeThread = nullptr;
static std::atomic<bool> g_autoDismissDialogs{false};
static std::mutex g_logMtx;

static BOOL CALLBACK DismissDialogEnumProc(HWND hwnd, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    wchar_t title[256]{};
    GetWindowTextW(hwnd, title, 255);
    std::wstring wt(title);
    if (wt.find(L"指定形文件") != std::wstring::npos || wt.find(L"形文件") != std::wstring::npos) {
        // Button 2654 = "全部取消", 2 = "取消"
        HWND btnAll = GetDlgItem(hwnd, 2654);
        if (btnAll) {
            PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(2654, BN_CLICKED), reinterpret_cast<LPARAM>(btnAll));
        } else {
            PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
        }
        return TRUE;
    }
    // Also auto-dismiss unexpected modal alert boxes from CAXA (excluding Trial Prompt!) so save/open never hangs
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 63);
    if (wcscmp(cls, L"#32770") == 0 && wt.find(L"试用") == std::wstring::npos &&
        (wt.find(L"CAXA") != std::wstring::npos || wt.find(L"提示") != std::wstring::npos || wt.find(L"警告") != std::wstring::npos)) {
        HWND bOk = GetDlgItem(hwnd, IDOK);
        HWND bCancel = GetDlgItem(hwnd, IDCANCEL);
        if (bOk) PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), reinterpret_cast<LPARAM>(bOk));
        else if (bCancel) PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), reinterpret_cast<LPARAM>(bCancel));
        else PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    return TRUE;
}

static DWORD WINAPI DialogWatcherThread(LPVOID) {
    while (!g_stopPipe.load()) {
        if (g_autoDismissDialogs.load()) {
            EnumWindows(DismissDialogEnumProc, 0);
            Sleep(120);
        } else {
            Sleep(250);
        }
    }
    return 0;
}

// ---------- String & Logging Utilities ----------
static std::string wide_to_utf8(const wchar_t* ws, int len = -1) {
    if (!ws) return "";
    if (len == 0) return "";
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string out(needed, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, len, &out[0], needed, nullptr, nullptr);
    if (len == -1 && !out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

static std::string bstr_to_utf8(BSTR b) {
    if (!b) return "";
    UINT rawLen = SysStringLen(b);
    size_t actualLen = wcsnlen(b, rawLen);
    return wide_to_utf8(b, static_cast<int>(actualLen));
}

static std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return L"";
    std::wstring out(needed, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], needed);
    return out;
}

static BSTR utf8_to_bstr(const std::string& s) {
    std::wstring w = utf8_to_wide(s);
    return SysAllocStringLen(w.data(), static_cast<UINT>(w.size()));
}

static std::string guid_to_str(const GUID& g) {
    wchar_t buf[64];
    StringFromGUID2(g, buf, 64);
    return wide_to_utf8(buf);
}

static void log_msg(const std::string& msg) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    wchar_t path[MAX_PATH]{};
    DWORD size = GetModuleFileNameW(g_hModule, path, MAX_PATH);
    if (!size || size >= MAX_PATH) return;
    std::wstring file(path);
    file.resize(file.find_last_of(L"\\/") + 1);
    file += L"bridge.log";
    std::ofstream ofs(file.c_str(), std::ios::app | std::ios::binary);
    if (!ofs) {
        // Installed builds normally live in a read-only Program Files directory.
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
        if (!n || n >= MAX_PATH) return;
        std::wstring dir = std::wstring(path) + L"\\CAXAMCP";
        if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return;
        ofs.clear();
        ofs.open((dir + L"\\bridge.log").c_str(), std::ios::app | std::ios::binary);
        if (!ofs) return;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    char ts[64];
    snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    ofs << ts << msg << "\r\n";
}

struct BstrGuard {
    BSTR b = nullptr;
    BstrGuard() = default;
    explicit BstrGuard(BSTR v) : b(v) {}
    ~BstrGuard() { if (b) SysFreeString(b); }
    BSTR* operator&() { if (b) { SysFreeString(b); b = nullptr; } return &b; }
    std::string str() const { return bstr_to_utf8(b); }
};

template<typename T>
struct ComPtr {
    T* p = nullptr;
    ComPtr() = default;
    explicit ComPtr(T* raw, bool addref = false) : p(raw) { if (p && addref) p->AddRef(); }
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept : p(o.p) { o.p = nullptr; }
    ComPtr& operator=(ComPtr&& o) noexcept { if (this != std::addressof(o)) { reset(); p = o.p; o.p = nullptr; } return *this; }
    void reset() { if (p) { p->Release(); p = nullptr; } }
    T** operator&() { reset(); return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

// ---------- CAXA Object Helpers ----------
static bool get_active_doc_and_draft(ComPtr<CxSvc::ICxDocument>& doc, ComPtr<CxCard::ICxDbDraft>& draft, std::string& err, int doc_index = -1) {
    if (!g_pServer) { err = "CAXA ICxServer is not initialized"; return false; }
    if (doc_index >= 0) {
        ComPtr<CxSvc::ICxDocumentColl> coll;
        if (FAILED(g_pServer->GetDocumentColl(&coll)) || !coll) { err = "GetDocumentColl failed"; return false; }
        LONG_PTR pos = 0;
        coll->GetHeadPosition(&pos);
        int idx = 0;
        while (pos) {
            ComPtr<CxSvc::ICxDocument> cur;
            coll->GetNext(&pos, &cur);
            if (idx == doc_index) { doc = std::move(cur); break; }
            ++idx;
        }
        if (!doc) { err = "Document index out of range"; return false; }
    } else {
        if (FAILED(g_pServer->GetActiveDocument(&doc)) || !doc) {
            err = "No active document in CAXA. Please open or create a document first.";
            return false;
        }
    }
    ComPtr<CxSvc::ICxDataBase> db;
    if (FAILED(doc->GetDataBase(&db)) || !db) { err = "Document has no database"; return false; }
    if (FAILED(db->QueryInterface(__uuidof(CxCard::ICxDbDraft), (void**)&draft)) || !draft) {
        err = "Database does not implement ICxDbDraft";
        return false;
    }
    return true;
}

template<typename T>
static bool find_in_global_dict(CxCard::ICxDbDraft* draft, ComPtr<T>& out) {
    ComPtr<CxCard::ICxDbDictionary> dict;
    if (FAILED(draft->GetGlobalDictionary(&dict)) || !dict) return false;
    ComPtr<CxCard::ICxDbObjMgr> mgr;
    if (SUCCEEDED(dict->QueryInterface(__uuidof(CxCard::ICxDbObjMgr), (void**)&mgr)) && mgr) {
        LONG_PTR pos = 0;
        mgr->GetHeadPosition(&pos);
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj;
            mgr->GetNext(&pos, &obj);
            if (!obj) continue;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(T), (void**)&out)) && out) {
                return true;
            }
        }
    }
    ComPtr<CxCard::ICxDbObjColl> coll;
    if (SUCCEEDED(dict->QueryInterface(__uuidof(CxCard::ICxDbObjColl), (void**)&coll)) && coll) {
        LONG_PTR pos = 0;
        coll->GetHeadPosition(&pos);
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj;
            coll->GetNext(&pos, &obj);
            if (!obj) continue;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(T), (void**)&out)) && out) {
                return true;
            }
        }
    }
    return false;
}

// Collect all cards (including main cards + continue pages in reading order)
struct CardEntry {
    int flat_index = 0;
    bool is_continue = false;
    double parent_card_id = 0;
    double card_id = 0;
    std::string name;
    std::string type_str;
    int type_int = 0;
    std::string template_name;
    int page = 0;
    std::string version;
    CxCard::ICxCappCard* raw = nullptr; // AddRef'd
};

static void release_cards(std::vector<CardEntry>& cards) {
    for (auto& c : cards) { if (c.raw) { c.raw->Release(); c.raw = nullptr; } }
    cards.clear();
}

static void fill_card_meta(CxCard::ICxCappCard* card, CardEntry& e) {
    e.raw = card;
    card->AddRef();
    card->GetCardID(&e.card_id);
    BstrGuard bn, bt, btmp, bv;
    card->GetCardName(&bn); e.name = bn.str();
    card->GetCardType(&bt); e.type_str = bt.str();
    card->GetCardTypeINT(&e.type_int);
    card->GetCardTemplateName(&btmp); e.template_name = btmp.str();
    card->GetCardPage(&e.page);
    card->GetCardVersion(&bv); e.version = bv.str();
}

static bool collect_all_cards(CxCard::ICxDbDraft* draft, std::vector<CardEntry>& out, std::string& err) {
    ComPtr<CxCard::ICxCappCardColl> cardColl;
    if (!find_in_global_dict(draft, cardColl)) {
        err = "ICxCappCardColl not found in document dictionary (is this a CAPP .cxp document?)";
        return false;
    }

    std::set<uintptr_t> seenPtrs;
    std::set<double> seenIds;

    auto add_card_if_new = [&](CxCard::ICxCappCard* card, bool isCont, double parentId) -> double {
        if (!card) return -1;
        ComPtr<IUnknown> unk;
        card->QueryInterface(IID_IUnknown, (void**)&unk);
        uintptr_t ptrKey = reinterpret_cast<uintptr_t>(unk.p);
        double cid = 0;
        card->GetCardID(&cid);
        if (seenPtrs.count(ptrKey)) return cid;
        if (cid > 0 && seenIds.count(cid)) return cid;
        seenPtrs.insert(ptrKey);
        if (cid > 0) seenIds.insert(cid);

        CardEntry ce;
        ce.flat_index = static_cast<int>(out.size());
        ce.is_continue = isCont;
        ce.parent_card_id = parentId;
        fill_card_meta(card, ce);
        out.push_back(ce);
        return cid;
    };

    auto collect_cont_coll = [&](CxCard::ICxDbObjColl* contList, double parentId) {
        if (!contList) return;
        LONG_PTR cpos = 0;
        contList->GetHeadPosition(&cpos);
        while (cpos) {
            ComPtr<CxCard::ICxDbObject> cobj;
            contList->GetNext(&cpos, &cobj);
            if (!cobj) continue;
            ComPtr<CxCard::ICxCappCard> ccard;
            ComPtr<CxCard::ICxCappCardRef> ccref;
            if (SUCCEEDED(cobj->QueryInterface(__uuidof(CxCard::ICxCappCardRef), (void**)&ccref)) && ccref) {
                ccref->GetCard(&ccard);
            } else {
                cobj->QueryInterface(__uuidof(CxCard::ICxCappCard), (void**)&ccard);
            }
            if (ccard) {
                add_card_if_new(ccard.p, true, parentId);
            }
        }
    };

    ComPtr<CxCard::ICxDbObjColl> refList;
    if (SUCCEEDED(cardColl->GetCardRefList(&refList)) && refList) {
        LONG_PTR pos = 0;
        refList->GetHeadPosition(&pos);
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj;
            refList->GetNext(&pos, &obj);
            if (!obj) continue;
            ComPtr<CxCard::ICxCappCardRef> cref;
            ComPtr<CxCard::ICxCappCard> card;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCardRef), (void**)&cref)) && cref) {
                cref->GetCard(&card);
            } else {
                obj->QueryInterface(__uuidof(CxCard::ICxCappCard), (void**)&card);
            }
            if (!card) continue;
            double mainId = add_card_if_new(card.p, false, 0);

            // 1. Continue pages on CardRef
            if (cref) {
                ComPtr<CxCard::ICxDbObjColl> contList;
                if (SUCCEEDED(cref->GetContinuePageList(&contList)) && contList) {
                    collect_cont_coll(contList.p, mainId);
                }
            }
            // 2. Continue pages via CardColl::GetContinuePageList(card)
            ComPtr<CxCard::ICxDbObjColl> contList2;
            if (SUCCEEDED(cardColl->GetContinuePageList(card.p, &contList2)) && contList2) {
                collect_cont_coll(contList2.p, mainId);
            }
        }
    }

    // 3. Sweep PaperMgr to catch ANY remaining ICxCappCard pages (e.g., 工序附图 / attached pages)
    ComPtr<CxCard::ICxDbObjMgr> paperMgr;
    if (SUCCEEDED(draft->GetPaperMgr(&paperMgr)) && paperMgr) {
        LONG_PTR ppos = 0;
        paperMgr->GetHeadPosition(&ppos);
        while (ppos) {
            ComPtr<CxCard::ICxDbObject> pobj;
            paperMgr->GetNext(&ppos, &pobj);
            if (!pobj) continue;
            ComPtr<CxCard::ICxCappCard> pcard;
            if (SUCCEEDED(pobj->QueryInterface(__uuidof(CxCard::ICxCappCard), (void**)&pcard)) && pcard) {
                double parentId = 0;
                ComPtr<CxCard::ICxDbPaper> parentPaper;
                if (SUCCEEDED(pcard->GetParentCard(&parentPaper)) && parentPaper) {
                    ComPtr<CxCard::ICxCappCard> parCard;
                    if (SUCCEEDED(parentPaper->QueryInterface(__uuidof(CxCard::ICxCappCard), (void**)&parCard)) && parCard) {
                        parCard->GetCardID(&parentId);
                    }
                }
                add_card_if_new(pcard.p, parentId > 0, parentId);
            }
        }
    }

    // Fallback via GetFirstCard/GetNextCard if still empty
    if (out.empty()) {
        ComPtr<CxCard::ICxCappCard> cur;
        cardColl->GetFirstCard(&cur);
        while (cur) {
            double before = static_cast<double>(out.size());
            add_card_if_new(cur.p, false, 0);
            if (out.size() == before) break;
            ComPtr<CxCard::ICxCappCard> nxt;
            if (FAILED(cardColl->GetNextCard(cur.p, &nxt)) || !nxt) break;
            cur = std::move(nxt);
        }
    }
    return true;
}

static bool resolve_card(const std::vector<CardEntry>& cards, const mjson::Value& params, const CardEntry*& out, std::string& err) {
    if (params.has("card_index")) {
        int idx = params.get("card_index")->as_int(-1);
        if (idx >= 0 && idx < static_cast<int>(cards.size())) { out = &cards[idx]; return true; }
        err = "card_index out of range (0.." + std::to_string(cards.empty() ? 0 : (int)cards.size() - 1) + ")";
        return false;
    }
    if (params.has("card_id")) {
        double cid = params.get("card_id")->as_double(-1);
        for (const auto& c : cards) {
            if (std::fabs(c.card_id - cid) < 1e-6) { out = &c; return true; }
        }
        err = "card_id not found: " + std::to_string(cid);
        return false;
    }
    if (params.has("card_name")) {
        std::string nm = params.get("card_name")->as_string();
        for (const auto& c : cards) {
            if (c.name == nm) { out = &c; return true; }
        }
        err = "card_name not found: " + nm;
        return false;
    }
    if (!cards.empty()) { out = &cards[0]; return true; }
    err = "No cards found in document";
    return false;
}

static bool safe_read_cell_info(CxCard::ICxCappCell* cell, BSTR* outTxt, int* outRow, int* outRec) {
    if (!cell) return false;
    __try {
        cell->GetCellContentText(outTxt);
        cell->GetCellRow(outRow);
        cell->GetCellRecord(outRec);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static mjson::Value read_table_json(CxCard::ICxCappTable* tbl, bool include_empty = false, bool include_format = false) {
    mjson::Value tj = mjson::Value::object();
    BstrGuard tname; tbl->GetTableName(&tname);
    long tid = 0, isMain = 0;
    int rowNum = 0;
    tbl->GetTableID(&tid);
    tbl->GetMainTable(&isMain);
    tbl->GetTableRowNum(&rowNum);
    // NOTE: Do NOT call tbl->GetTableRecordNum() - DbCAPPCard.dll has a NULL-deref bug when sparse cells exist!
    tj["table_name"] = tname.str();
    tj["table_id"] = tid;
    tj["is_main_table"] = (isMain != 0);
    tj["row_count"] = rowNum;

    mjson::Value colsArr = mjson::Value::array();
    ComPtr<CxCard::ICxDbObjColl> colColl;
    if (SUCCEEDED(tbl->GetTableAllColumn(&colColl)) && colColl) {
        LONG_PTR pos = 0;
        colColl->GetHeadPosition(&pos);
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj;
            colColl->GetNext(&pos, &obj);
            if (!obj) continue;
            ComPtr<CxCard::ICxCappColumn> col;
            if (FAILED(obj->QueryInterface(__uuidof(CxCard::ICxCappColumn), (void**)&col)) || !col) continue;
            BstrGuard cname; col->GetColumnName(&cname);
            long colId = 0; int cRows = 0;
            col->GetColumnID(&colId);
            col->GetColumnRowNum(&cRows);

            mjson::Value cj = mjson::Value::object();
            cj["column_name"] = cname.str();
            cj["column_id"] = colId;
            cj["row_count"] = cRows;

            mjson::Value cellsArr = mjson::Value::array();
            ComPtr<CxCard::ICxDbObjColl> cellColl;
            if (SUCCEEDED(col->GetColumnAllCell(&cellColl)) && cellColl) {
                LONG_PTR cpos = 0;
                cellColl->GetHeadPosition(&cpos);
                int idx = 0;
                while (cpos) {
                    ComPtr<CxCard::ICxDbObject> cobj;
                    cellColl->GetNext(&cpos, &cobj);
                    if (!cobj) { ++idx; continue; }
                    ComPtr<CxCard::ICxCappCell> cell;
                    if (FAILED(cobj->QueryInterface(__uuidof(CxCard::ICxCappCell), (void**)&cell)) || !cell) { ++idx; continue; }
                    BstrGuard ctxt;
                    int row = 0, rec = 0;
                    if (!safe_read_cell_info(cell.p, &ctxt.b, &row, &rec)) { ++idx; continue; }
                    std::string text = ctxt.str();
                    if (include_empty || !text.empty()) {
                        mjson::Value item = mjson::Value::object();
                        item["index"] = idx;
                        item["row"] = row;
                        item["record"] = rec;
                        item["text"] = text;
                        if (include_format) {
                            ComPtr<CxCard::ICxDbText> pTxtCard;
                            if (SUCCEEDED(cell->GetCellContent(&pTxtCard)) && pTxtCard) {
                                ComPtr<CxTxt::ICxDbText> pTxt;
                                if (SUCCEEDED(pTxtCard->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&pTxt)) && pTxt) {
                                    BstrGuard fmt;
                                    if (SUCCEEDED(pTxt->GetCaxaFormatStr(&fmt))) {
                                        std::string fs = fmt.str();
                                        if (!fs.empty() && fs != text) item["format_str"] = fs;
                                    }
                                }
                            }
                        }
                        cellsArr.push_back(std::move(item));
                    }
                    ++idx;
                }
            }
            cj["cells"] = std::move(cellsArr);
            colsArr.push_back(std::move(cj));
        }
    }
    tj["columns"] = std::move(colsArr);
    return tj;
}

static bool write_cell_text(CxCard::ICxCappCell* cell, const std::string& text, bool use_format) {
    BstrGuard b(utf8_to_bstr(text));
    bool ok = false;
    if (use_format) {
        ComPtr<CxCard::ICxDbText> pTxtCard;
        if (SUCCEEDED(cell->GetCellContent(&pTxtCard)) && pTxtCard) {
            ComPtr<CxTxt::ICxDbText> pTxt;
            if (SUCCEEDED(pTxtCard->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&pTxt)) && pTxt) {
                if (SUCCEEDED(pTxt->GenFromCaxaFormatStr(b.b, 1))) {
                    cell->SetCellContent(pTxtCard.p, 1);
                    ok = true;
                }
            }
        }
    }
    if (!ok) {
        ok = SUCCEEDED(cell->SetCellContentText(b.b));
    }
    if (ok) {
        // Invalidate & rebuild live display geometry so CAXA GUI viewport reflects edits immediately
        cell->SetGenerateFlag(VARIANT_TRUE);
        ComPtr<CxCard::ICxDbText> pTxt;
        if (SUCCEEDED(cell->GetCellContent(&pTxt)) && pTxt) {
            pTxt->ClearDispData();
            ComPtr<CxCard::ICxDbEntity> pTxtEnt;
            if (SUCCEEDED(pTxt->QueryInterface(__uuidof(CxCard::ICxDbEntity), (void**)&pTxtEnt)) && pTxtEnt) {
                pTxtEnt->ClearDispData();
                pTxtEnt->Generate();
            }
        }
        ComPtr<CxCard::ICxDbEntity> pCellEnt;
        if (SUCCEEDED(cell->QueryInterface(__uuidof(CxCard::ICxDbEntity), (void**)&pCellEnt)) && pCellEnt) {
            pCellEnt->ClearDispData();
            pCellEnt->Generate();
        }
    }
    return ok;
}

static bool find_cell_in_column(CxCard::ICxCappColumn* col, int row, ComPtr<CxCard::ICxCappCell>& outCell) {
    // First try GetColumnCell(row)
    if (SUCCEEDED(col->GetColumnCell(row, &outCell)) && outCell) return true;
    // Fallback: iterate GetColumnAllCell and match cell->GetCellRow() == row or index == row
    ComPtr<CxCard::ICxDbObjColl> cellColl;
    if (SUCCEEDED(col->GetColumnAllCell(&cellColl)) && cellColl) {
        LONG_PTR cpos = 0;
        cellColl->GetHeadPosition(&cpos);
        int idx = 0;
        ComPtr<CxCard::ICxCappCell> byIdx;
        while (cpos) {
            ComPtr<CxCard::ICxDbObject> cobj;
            cellColl->GetNext(&cpos, &cobj);
            if (!cobj) { ++idx; continue; }
            ComPtr<CxCard::ICxCappCell> cell;
            if (SUCCEEDED(cobj->QueryInterface(__uuidof(CxCard::ICxCappCell), (void**)&cell)) && cell) {
                int r = -1;
                cell->GetCellRow(&r);
                if (r == row) { outCell = std::move(cell); return true; }
                if (idx == row && !byIdx) { byIdx = std::move(cell); }
            }
            ++idx;
        }
        if (byIdx) { outCell = std::move(byIdx); return true; }
    }
    return false;
}

static bool get_card_paper_block(CxCard::ICxDbDraft* draft, const CardEntry& ce, ComPtr<CxCard::ICxDbBlock>& outBlk, CxCard::ICxDbPaper** outPaper = nullptr) {
    // 1. CAXA CAPP architecture: ICxCappCard's parent is the ICxDbPaper holding *SpaceBlock_xxxx (actual 工序附图 CAD entities)!
    ComPtr<CxCard::ICxDbPaper> paper;
    if (SUCCEEDED(ce.raw->GetParentCard(&paper)) && paper) {
        if (SUCCEEDED(paper->GetRefBlk(&outBlk)) && outBlk) {
            if (outPaper) { *outPaper = paper.p; paper.p->AddRef(); }
            return true;
        }
    }
    // 2. Reliable PaperMgr alignment: paper 0 is 'model', papers 1..N correspond 1:1 to cards 0..N-1
    ComPtr<CxCard::ICxDbObjMgr> pmgr;
    if (draft && SUCCEEDED(draft->GetPaperMgr(&pmgr)) && pmgr) {
        int targetPaperIdx = ce.flat_index + 1;
        LONG_PTR pos = 0; pmgr->GetHeadPosition(&pos);
        int idx = 0;
        while (pos) {
            ComPtr<CxCard::ICxDbObject> o; pmgr->GetNext(&pos, &o);
            if (idx == targetPaperIdx && o) {
                ComPtr<CxCard::ICxDbPaper> pp;
                if (SUCCEEDED(o->QueryInterface(__uuidof(CxCard::ICxDbPaper), (void**)&pp)) && pp) {
                    if (SUCCEEDED(pp->GetRefBlk(&outBlk)) && outBlk) {
                        if (outPaper) { *outPaper = pp.p; pp.p->AddRef(); }
                        return true;
                    }
                }
                break;
            }
            ++idx;
        }
    }
    // 3. Final fallback: card template RefBlk
    return SUCCEEDED(ce.raw->GetRefBlk(&outBlk)) && outBlk;
}

// ---------- Recursive Block Entity Traversal (Dimensions, Texts, Roughness, GeoTols, Blocks) ----------
struct TraverseOpts {
    std::string filter_text;
    int max_items = 2000;
    int max_depth = 5;
    int count_dims = 0;
    int count_texts = 0;
    int count_rough = 0;
    int count_geotol = 0;
    int count_blocks = 0;
    int count_other = 0;
};

static std::string get_dim_tol_str(CxAnn::ICxDbDimension* dim, bool* hasDevTol = nullptr, double* outUp = nullptr, double* outDown = nullptr) {
    if (hasDevTol) *hasDevTol = false;
    ComPtr<CxAnn::ICxDbDimTol> tol;
    if (FAILED(dim->get_Tolerance(&tol)) || !tol) return "";
    ComPtr<CxAnn::ICxDbDimDevTolBase> dev;
    if (SUCCEEDED(tol->QueryInterface(__uuidof(CxAnn::ICxDbDimDevTolBase), (void**)&dev)) && dev) {
        double up = 0, dn = 0;
        if (SUCCEEDED(dev->get_UpTol(&up)) && SUCCEEDED(dev->get_DownTol(&dn))) {
            if (hasDevTol) *hasDevTol = true;
            if (outUp) *outUp = up;
            if (outDown) *outDown = dn;
        }
    }
    ComPtr<CxAnn::ICxDimStyle> sty;
    dim->get_SelfDimStyle(&sty);
    if (!sty) dim->get_RefDimStyle(&sty);
    if (!sty) return "";
    BstrGuard ts;
    if (SUCCEEDED(tol->GetTolString(sty.p, &ts, VARIANT_FALSE))) {
        return ts.str();
    }
    return "";
}

static void walk_block_entities(
    IUnknown* blkUnk,
    const std::string& blockPath,
    int depth,
    TraverseOpts& opts,
    mjson::Value& dimsArr,
    mjson::Value& textsArr,
    mjson::Value& roughArr,
    mjson::Value& geotolsArr,
    mjson::Value& blocksArr)
{
    if (!blkUnk || depth > opts.max_depth) return;

    ComPtr<CxCard::ICxDbBlock> blk;
    if (SUCCEEDED(blkUnk->QueryInterface(__uuidof(CxCard::ICxDbBlock), (void**)&blk)) && blk) {
        blk->CheckLoaded();
    }

    ComPtr<CxCard::ICxDbObjMgr> mgr;
    if (FAILED(blkUnk->QueryInterface(__uuidof(CxCard::ICxDbObjMgr), (void**)&mgr)) || !mgr) {
        return;
    }

    LONG_PTR pos = 0;
    mgr->GetHeadPosition(&pos);
    while (pos) {
        ComPtr<CxCard::ICxDbObject> obj;
        mgr->GetNext(&pos, &obj);
        if (!obj) continue;

        ULONG_PTR pid = 0;
        obj->GetPID(&pid);

        // 1. Dimension
        ComPtr<CxAnn::ICxDbDimension> dim;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
            ++opts.count_dims;
            double val = 0.0;
            dim->get_Value(&val);
            BstrGuard baseVal, txt, pre, post, note;
            dim->get_BaseValue(&baseVal);
            dim->get_Text(&txt);
            dim->get_Prefix(&pre);
            dim->get_Postfix(&post);
            dim->get_NoteText(&note);
            VARIANT_BOOL isUser = VARIANT_FALSE;
            dim->get_IsUserText(&isUser);
            long dtype = 0;
            dim->GetType(&dtype);
            bool hasDev = false; double tolUp = 0, tolDn = 0;
            std::string tolStr = get_dim_tol_str(dim.p, &hasDev, &tolUp, &tolDn);

            double x = 0, y = 0, z = 0;
            ComPtr<CxAnn::IXYZ> locPt;
            if (SUCCEEDED(dim->get_LocPt(&locPt)) && locPt) {
                locPt->GetXYZ(&x, &y, &z);
            }

            double paperScale = 0.0, annScale = 0.0, selfH = 0.0, selfSc = 0.0, refH = 0.0, refSc = 0.0;
            VARIANT_BOOL hasVS = VARIANT_FALSE;
            std::string refStyName;
            dim->get_PaperScale(&paperScale);
            dim->GetAnnotateScale(&annScale);
            dim->HasViewScale(&hasVS);
            ComPtr<CxAnn::ICxDimStyle> selfSty, refSty;
            if (SUCCEEDED(dim->get_SelfDimStyle(&selfSty)) && selfSty) {
                selfSty->GetTxtHeight(&selfH, 0);
                selfSty->GetScale(&selfSc);
            }
            if (SUCCEEDED(dim->get_RefDimStyle(&refSty)) && refSty) {
                BstrGuard rsn; refSty->get_Name(&rsn); refStyName = rsn.str();
                refSty->GetTxtHeight(&refH, 0);
                refSty->GetScale(&refSc);
            }

            std::string sBase = baseVal.str(), sTxt = txt.str(), sPre = pre.str(), sPost = post.str(), sNote = note.str();
            std::string core = !sTxt.empty() ? sTxt : sBase;
            std::string fullDesc = sPre + core + sPost + (tolStr.empty() ? "" : (" " + tolStr)) + (sNote.empty() ? "" : (" " + sNote));
            bool match = opts.filter_text.empty() ||
                         (fullDesc.find(opts.filter_text) != std::string::npos) ||
                         (sBase.find(opts.filter_text) != std::string::npos);
            if (match && static_cast<int>(dimsArr.arr.size()) < opts.max_items) {
                mjson::Value dj = mjson::Value::object();
                dj["pid"] = static_cast<unsigned long long>(pid);
                dj["block_path"] = blockPath;
                dj["dim_type"] = dtype;
                dj["value"] = val;
                dj["base_value"] = sBase;
                dj["text"] = sTxt;
                dj["is_user_text"] = (isUser != VARIANT_FALSE);
                dj["prefix"] = sPre;
                dj["postfix"] = sPost;
                dj["note_text"] = sNote;
                dj["tol"] = tolStr;
                if (hasDev) {
                    dj["tol_up"] = tolUp;
                    dj["tol_down"] = tolDn;
                }
                dj["paper_scale"] = paperScale;
                dj["ann_scale"] = annScale;
                dj["has_view_scale"] = (hasVS != VARIANT_FALSE);
                dj["self_h"] = selfH;
                dj["self_scale"] = selfSc;
                dj["ref_style"] = refStyName;
                dj["ref_h"] = refH;
                dj["ref_scale"] = refSc;
                dj["display"] = fullDesc;
                dj["x"] = x;
                dj["y"] = y;
                // Keep anchors separate from the movable dimension label. Coordinates
                // are in the same local frame as text in this block_path.
                ComPtr<CxAnn::ICxDbDimLinearBase> linear;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase), (void**)&linear)) && linear) {
                    ComPtr<CxAnn::IXYZ> left, right;
                    double ax=0, ay=0, bx=0, by=0, z=0, angle=0;
                    if (SUCCEEDED(linear->get_IntLPt(&left)) && left &&
                        SUCCEEDED(linear->get_IntRPt(&right)) && right &&
                        SUCCEEDED(left->GetXYZ(&ax, &ay, &z)) && SUCCEEDED(right->GetXYZ(&bx, &by, &z)) &&
                        SUCCEEDED(linear->get_DimLnAngle(&angle)) &&
                        fabs(ax)<1e7 && fabs(ay)<1e7 && fabs(bx)<1e7 && fabs(by)<1e7 && fabs(angle)<1e5) {
                        mjson::Value anchors = mjson::Value::object();
                        anchors["x1"]=ax; anchors["y1"]=ay;
                        anchors["x2"]=bx; anchors["y2"]=by;
                        anchors["angle_rad"]=angle;
                        dj["linear_anchors"]=std::move(anchors);
                    }
                }
                dimsArr.push_back(std::move(dj));
            }
            continue;
        }

        // 2. Text
        ComPtr<CxTxt::ICxDbText> txt;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&txt)) && txt) {
            ++opts.count_texts;
            BstrGuard content, fmt;
            txt->GetContents(&content);
            txt->GetCaxaFormatStr(&fmt);
            double x = 0, y = 0, z = 0, h = 0, rot = 0;
            ComPtr<CxTxt::IXYZ> pt;
            if (SUCCEEDED(txt->GetInsertPt(&pt)) && pt) pt->GetXYZ(&x, &y, &z);
            txt->GetTextHeight(&h);
            txt->GetRotation(&rot);

            std::string cstr = content.str();
            std::string fstr = fmt.str();
            bool match = opts.filter_text.empty() ||
                         (cstr.find(opts.filter_text) != std::string::npos) ||
                         (fstr.find(opts.filter_text) != std::string::npos);
            if (match && (!cstr.empty() || !fstr.empty()) && static_cast<int>(textsArr.arr.size()) < opts.max_items) {
                mjson::Value tj = mjson::Value::object();
                tj["pid"] = static_cast<unsigned long long>(pid);
                tj["block_path"] = blockPath;
                tj["text"] = cstr;
                if (fstr != cstr) tj["caxa_format"] = fstr;
                tj["x"] = x;
                tj["y"] = y;
                tj["height"] = h;
                tj["rotation"] = rot;
                textsArr.push_back(std::move(tj));
            }
            continue;
        }

        // 3. Roughness
        ComPtr<CxAnn::ICxDbDimRough> rough;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimRough), (void**)&rough)) && rough) {
            ++opts.count_rough;
            BstrGuard uv, dv, uc, dc, minr, maxr;
            rough->get_UpVal(&uv);
            rough->get_DownVal(&dv);
            rough->get_UpCaption(&uc);
            rough->get_DownCaption(&dc);
            rough->get_MinRough(&minr);
            rough->get_MaxRough(&maxr);
            std::string allR = uv.str() + " " + dv.str() + " " + minr.str() + " " + maxr.str();
            bool match = opts.filter_text.empty() || (allR.find(opts.filter_text) != std::string::npos);
            if (match && static_cast<int>(roughArr.arr.size()) < opts.max_items) {
                mjson::Value rj = mjson::Value::object();
                rj["pid"] = static_cast<unsigned long long>(pid);
                rj["block_path"] = blockPath;
                rj["up_val"] = uv.str();
                rj["down_val"] = dv.str();
                rj["up_caption"] = uc.str();
                rj["down_caption"] = dc.str();
                rj["min_rough"] = minr.str();
                rj["max_rough"] = maxr.str();
                roughArr.push_back(std::move(rj));
            }
            continue;
        }

        // 4. Geometric Tolerance (GD&T)
        ComPtr<CxAnn::ICxDbDimGeoTol> gtol;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimGeoTol), (void**)&gtol)) && gtol) {
            ++opts.count_geotol;
            BstrGuard tn, bn;
            gtol->get_TopNote(&tn);
            gtol->get_BottomNote(&bn);
            mjson::Value rowsArr = mjson::Value::array();
            std::string allG = tn.str() + " " + bn.str();
            ComPtr<CxAnn::ICxGeoTolColl> gcoll;
            if (SUCCEEDED(gtol->get_GeoTols(&gcoll)) && gcoll) {
                LONG_PTR gp = 0; gcoll->GetHeadPosition(&gp);
                int rIdx = 0;
                while (gp) {
                    ComPtr<CxAnn::ICxGeoTol> item; gcoll->GetNext(&gp, &item);
                    if (!item) continue;
                    long sym = 0; item->get_Symbol(&sym);
                    BstrGuard v1, p1, q1, d1, d2, d3, v2;
                    item->get_ToleVal1(&v1); item->get_TolePrefix1(&p1); item->get_TolePostfix1(&q1);
                    item->get_Datum1(&d1); item->get_Datum2(&d2); item->get_Datum3(&d3);
                    item->get_ToleVal2(&v2);
                    mjson::Value row = mjson::Value::object();
                    row["row"] = rIdx++;
                    row["symbol"] = sym;
                    row["prefix1"] = p1.str();
                    row["val1"] = v1.str();
                    row["postfix1"] = q1.str();
                    row["datum1"] = d1.str();
                    row["datum2"] = d2.str();
                    row["datum3"] = d3.str();
                    if (!v2.str().empty()) row["val2"] = v2.str();
                    allG += " " + p1.str() + v1.str() + q1.str() + " " + d1.str() + d2.str() + d3.str();
                    rowsArr.push_back(std::move(row));
                }
            }
            bool match = opts.filter_text.empty() || (allG.find(opts.filter_text) != std::string::npos);
            if (match && static_cast<int>(geotolsArr.arr.size()) < opts.max_items) {
                mjson::Value gj = mjson::Value::object();
                gj["pid"] = static_cast<unsigned long long>(pid);
                gj["block_path"] = blockPath;
                gj["top_note"] = tn.str();
                gj["bottom_note"] = bn.str();
                gj["rows"] = std::move(rowsArr);
                geotolsArr.push_back(std::move(gj));
            }
            continue;
        }

        // 5. Nested Block Reference
        ComPtr<CxCard::ICxDbBlkReference> bref;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxDbBlkReference), (void**)&bref)) && bref) {
            ++opts.count_blocks;
            ComPtr<CxCard::ICxDbBlock> subBlk;
            if (SUCCEEDED(bref->GetRefBlk(&subBlk)) && subBlk) {
                BstrGuard bname;
                subBlk->get_Name(&bname);
                double x = 0, y = 0, z = 0, sx = 1, sy = 1, rot = 0;
                ComPtr<CxCard::IXYZ> ipt;
                if (SUCCEEDED(bref->GetInsertPt(&ipt)) && ipt) ipt->GetXYZ(&x, &y, &z);
                bref->GetXScale(&sx);
                bref->GetYScale(&sy);
                bref->GetRotAng(&rot);
                std::string bn = bname.str();
                if (static_cast<int>(blocksArr.arr.size()) < opts.max_items) {
                    mjson::Value bj = mjson::Value::object();
                    bj["pid"] = static_cast<unsigned long long>(pid);
                    bj["block_path"] = blockPath;
                    bj["block_name"] = bn;
                    bj["x"] = x;
                    bj["y"] = y;
                    bj["scale_x"] = sx;
                    bj["scale_y"] = sy;
                    bj["rotation"] = rot;
                    blocksArr.push_back(std::move(bj));
                }
                std::string childPath = blockPath.empty() ? bn : (blockPath + "/" + bn);
                walk_block_entities(subBlk.p, childPath, depth + 1, opts, dimsArr, textsArr, roughArr, geotolsArr, blocksArr);
            }
            continue;
        }

        ++opts.count_other;
    }
}

// Recursive entity updater inside block
struct EntityEditSpec {
    bool has_pid = false;
    unsigned long long pid = 0;
    std::string match_text;     // exact or substring match
    bool substring = false;
    std::string target_kind;    // "dimension" | "text" | "roughness" | "geotol" | "any"
    // dimension fields
    bool set_base_value = false; std::string base_value;
    bool set_text = false;       std::string text;
    bool set_is_user = false;    bool is_user = true;
    bool set_prefix = false;     std::string prefix;
    bool set_postfix = false;    std::string postfix;
    bool set_note = false;       std::string note;
    bool set_value = false;      double value = 0.0;
    bool clear_tol = false;
    bool set_tol_up = false;     double tol_up = 0.0;
    bool set_tol_down = false;   double tol_down = 0.0;
    bool set_txt_height = false; double txt_height = 0.0;
    bool auto_fix_scale = true;
    // text fields
    bool set_caxa_format = false; std::string caxa_format;
    // roughness fields
    bool set_up_val = false;     std::string up_val;
    bool set_down_val = false;   std::string down_val;
    bool set_min_rough = false;  std::string min_rough;
    bool set_max_rough = false;  std::string max_rough;
    // geotol fields
    int geotol_row = 0;
    bool set_gt_val1 = false;    std::string gt_val1;
    bool set_gt_datum1 = false;  std::string gt_datum1;
    bool set_gt_datum2 = false;  std::string gt_datum2;
    bool set_gt_top_note = false; std::string gt_top_note;
    bool set_gt_bot_note = false; std::string gt_bot_note;
    // replace mode
    bool replace_mode = false;
    std::string old_str;
    std::string new_str;
};

static std::string replace_all_str(std::string s, const std::string& from, const std::string& to, bool& changed) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
        changed = true;
    }
    return s;
}

static void normalize_dim_style_if_needed(CxAnn::ICxDbDimension* dim, bool autoFixScale, bool setTxtH, double targetTxtH, std::string& scaleNote) {
    ComPtr<CxAnn::ICxDimStyle> selfSty, refSty;
    dim->get_SelfDimStyle(&selfSty);
    dim->get_RefDimStyle(&refSty);
    if (!selfSty || !refSty) return;

    double selfH = 0, refH = 0, selfArr = 0, refArr = 0, selfGap = 0, refGap = 0, selfBL = 0, refBL = 0, selfDL = 0, refDL = 0;
    selfSty->GetTxtHeight(&selfH, 0);
    refSty->GetTxtHeight(&refH, 0);
    selfSty->GetArrowSize(&selfArr);
    refSty->GetArrowSize(&refArr);
    selfSty->GetGapToDL(&selfGap);
    refSty->GetGapToDL(&refGap);
    selfSty->GetBLOutLen(&selfBL);
    refSty->GetBLOutLen(&refBL);
    selfSty->GetDLExtLen(&selfDL);
    refSty->GetDLExtLen(&refDL);

    bool needReset = false;
    // Detect abnormal SelfDimStyle: legacy 10x huge (e.g. 33.53 vs 3.35), user-enlarged (>6.5mm),
    // microscopic (<1.3mm), or wildly mismatched arrow size
    if (autoFixScale && refH > 0.5 && refH <= 6.0 &&
        (selfH > refH * 1.65 || selfH > 6.5 || selfH < 1.3 ||
         (refArr > 0.3 && (selfArr > refArr * 1.8 || selfArr < refArr * 0.4)))) {
        needReset = true;
    }
    if (needReset) {
        // Reset corrupt/abnormal style overrides back to the card's RefDimStyle
        dim->SetOverridDatas(refSty.p, refSty.p);
        dim->ClearCopyOfSelfDimStyle();
        dim->put_RefDimStyle(refSty.p);
        dim->UpdateCopyOfSelfDimStyle();

        // Double-check SelfDimStyle after reset; if still off, explicitly align metrics to refSty
        ComPtr<CxAnn::ICxDimStyle> chkSty;
        if (SUCCEEDED(dim->get_SelfDimStyle(&chkSty)) && chkSty) {
            double newH = 0, newArr = 0;
            chkSty->GetTxtHeight(&newH, 0);
            chkSty->GetArrowSize(&newArr);
            if (fabs(newH - refH) > refH * 0.25 || (refArr > 0.3 && fabs(newArr - refArr) > refArr * 0.35)) {
                chkSty->SetTxtHeight(refH);
                if (refArr > 0.3) chkSty->SetArrowSize(refArr);
                if (refGap > 0) chkSty->SetGapToDL(refGap);
                if (refBL > 0) chkSty->SetBLOutLen(refBL);
                if (refDL > 0) chkSty->SetDLExtLen(refDL);
                dim->SetOverridDatas(refSty.p, chkSty.p);
                dim->UpdateCopyOfSelfDimStyle();
            }
        }
        scaleNote = "normalized_style:" + std::to_string(selfH) + "->" + std::to_string(refH);
    }

    if (setTxtH && targetTxtH > 0.3 && targetTxtH <= 20.0) {
        ComPtr<CxAnn::ICxDimStyle> curSty;
        if (SUCCEEDED(dim->get_SelfDimStyle(&curSty)) && curSty) {
            curSty->SetTxtHeight(targetTxtH);
            dim->SetOverridDatas(refSty.p, curSty.p);
            dim->UpdateCopyOfSelfDimStyle();
            scaleNote += (scaleNote.empty() ? "" : ";") + std::string("set_txt_h:") + std::to_string(targetTxtH);
        }
    }
}

static void apply_edits_in_block(
    IUnknown* blkUnk,
    int depth,
    const std::vector<EntityEditSpec>& edits,
    int& updatedCount,
    mjson::Value& auditArr)
{
    if (!blkUnk || depth > 5) return;
    ComPtr<CxCard::ICxDbBlock> blk;
    if (SUCCEEDED(blkUnk->QueryInterface(__uuidof(CxCard::ICxDbBlock), (void**)&blk)) && blk) {
        blk->CheckLoaded();
    }
    ComPtr<CxCard::ICxDbObjMgr> mgr;
    if (FAILED(blkUnk->QueryInterface(__uuidof(CxCard::ICxDbObjMgr), (void**)&mgr)) || !mgr) return;

    bool blockDirty = false;
    LONG_PTR pos = 0;
    mgr->GetHeadPosition(&pos);
    while (pos) {
        ComPtr<CxCard::ICxDbObject> obj;
        mgr->GetNext(&pos, &obj);
        if (!obj) continue;

        ULONG_PTR pid = 0;
        obj->GetPID(&pid);

        // 1. Dimension
        ComPtr<CxAnn::ICxDbDimension> dim;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
            for (const auto& ed : edits) {
                if (ed.target_kind != "any" && ed.target_kind != "dimension") continue;
                BstrGuard curBase, curTxt, curNote, curPre, curPost;
                dim->get_BaseValue(&curBase);
                dim->get_Text(&curTxt);
                dim->get_NoteText(&curNote);
                dim->get_Prefix(&curPre);
                dim->get_Postfix(&curPost);
                std::string sBase = curBase.str(), sTxt = curTxt.str(), sNote = curNote.str(), sPre = curPre.str(), sPost = curPost.str();

                bool hit = false;
                if (ed.has_pid) {
                    hit = (static_cast<unsigned long long>(pid) == ed.pid);
                } else if (ed.replace_mode) {
                    hit = (sBase.find(ed.old_str) != std::string::npos) ||
                          (sTxt.find(ed.old_str) != std::string::npos) ||
                          (sNote.find(ed.old_str) != std::string::npos) ||
                          (sPre.find(ed.old_str) != std::string::npos) ||
                          (sPost.find(ed.old_str) != std::string::npos);
                } else if (!ed.match_text.empty()) {
                    std::string core = !sTxt.empty() ? sTxt : sBase;
                    if (ed.substring)
                        hit = (sBase.find(ed.match_text) != std::string::npos) ||
                              (sTxt.find(ed.match_text) != std::string::npos) ||
                              (sNote.find(ed.match_text) != std::string::npos);
                    else
                        hit = (sBase == ed.match_text || sTxt == ed.match_text || (sPre + core + sPost) == ed.match_text);
                }
                if (!hit) continue;

                // AI callers often send a complete display label as the nominal
                // value. Prefix and note are already stored in separate fields.
                auto cleanCore = [&](std::string value) {
                    auto prefix = ed.set_prefix ? ed.prefix : sPre;
                    auto note = ed.set_note ? ed.note : sNote;
                    if ((prefix=="%c" || prefix=="%C") && value.size()>2 &&
                        (value.substr(0,2)=="%c" || value.substr(0,2)=="%C")) value.erase(0,2);
                    if (!note.empty() && value.size()>note.size() &&
                        value.compare(value.size()-note.size(),note.size(),note)==0) {
                        value.erase(value.size()-note.size());
                        while (!value.empty() && value.back()==' ') value.pop_back();
                    }
                    return value;
                };
                bool didChange = false;
                if (ed.replace_mode) {
                    bool ch0 = false, ch1 = false, ch2 = false, ch3 = false, ch4 = false;
                    std::string nBase = replace_all_str(sBase, ed.old_str, ed.new_str, ch0);
                    std::string nTxt = replace_all_str(sTxt, ed.old_str, ed.new_str, ch1);
                    std::string nNote = replace_all_str(sNote, ed.old_str, ed.new_str, ch2);
                    std::string nPre = replace_all_str(sPre, ed.old_str, ed.new_str, ch3);
                    std::string nPost = replace_all_str(sPost, ed.old_str, ed.new_str, ch4);
                    if (ch0) { BstrGuard b(utf8_to_bstr(cleanCore(nBase))); dim->put_IsUserText(VARIANT_TRUE); dim->put_BaseValue(b.b); didChange = true; }
                    if (ch1) { BstrGuard b(utf8_to_bstr(cleanCore(nTxt))); dim->put_IsUserText(VARIANT_TRUE); dim->put_Text(b.b); didChange = true; }
                    if (ch2) { BstrGuard b(utf8_to_bstr(nNote)); dim->put_NoteText(b.b); didChange = true; }
                    if (ch3) { BstrGuard b(utf8_to_bstr(nPre)); dim->put_Prefix(b.b); didChange = true; }
                    if (ch4) { BstrGuard b(utf8_to_bstr(nPost)); dim->put_Postfix(b.b); didChange = true; }
                } else {
                    if (ed.set_value) { dim->put_Value(ed.value); didChange = true; }
                    if (ed.set_is_user) { dim->put_IsUserText(ed.is_user ? VARIANT_TRUE : VARIANT_FALSE); didChange = true; }
                    if (ed.set_base_value) {
                        if (!ed.set_is_user) dim->put_IsUserText(VARIANT_TRUE);
                        BstrGuard b(utf8_to_bstr(cleanCore(ed.base_value)));
                        dim->put_BaseValue(b.b);
                        didChange = true;
                    }
                    if (ed.set_text) {
                        if (!ed.set_is_user) dim->put_IsUserText(VARIANT_TRUE);
                        BstrGuard b(utf8_to_bstr(cleanCore(ed.text)));
                        dim->put_Text(b.b);
                        didChange = true;
                    }
                    if (ed.set_prefix) { BstrGuard b(utf8_to_bstr(ed.prefix)); dim->put_Prefix(b.b); didChange = true; }
                    if (ed.set_postfix) { BstrGuard b(utf8_to_bstr(ed.postfix)); dim->put_Postfix(b.b); didChange = true; }
                    if (ed.set_note) { BstrGuard b(utf8_to_bstr(ed.note)); dim->put_NoteText(b.b); didChange = true; }
                    if (ed.clear_tol) { dim->put_Tolerance(nullptr); didChange = true; }
                    if (ed.set_tol_up || ed.set_tol_down) {
                        ComPtr<CxAnn::ICxDbDimTol> tol;
                        if (SUCCEEDED(dim->get_Tolerance(&tol)) && tol) {
                            ComPtr<CxAnn::ICxDbDimDevTolBase> dev;
                            if (SUCCEEDED(tol->QueryInterface(__uuidof(CxAnn::ICxDbDimDevTolBase), (void**)&dev)) && dev) {
                                if (ed.set_tol_up) { dev->put_UpTol(ed.tol_up); didChange = true; }
                                if (ed.set_tol_down) { dev->put_DownTol(ed.tol_down); didChange = true; }
                            }
                        }
                    }
                }

                if (didChange) {
                    std::string scaleNote;
                    normalize_dim_style_if_needed(dim.p, ed.auto_fix_scale, ed.set_txt_height, ed.txt_height, scaleNote);
                    BstrGuard regen, newBase;
                    dim->RegenText(&regen);
                    dim->get_BaseValue(&newBase);
                    long dummy = 0; obj->Update(&dummy);
                    blockDirty = true;
                    ++updatedCount;
                    mjson::Value a = mjson::Value::object();
                    a["kind"] = "dimension";
                    a["pid"] = static_cast<unsigned long long>(pid);
                    a["old_base_value"] = sBase;
                    a["old_text"] = sPre + (!sTxt.empty() ? sTxt : sBase) + sPost + (sNote.empty() ? "" : (" [" + sNote + "]"));
                    a["new_base_value"] = newBase.str();
                    a["new_text"] = regen.str();
                    if (!scaleNote.empty()) a["scale_fix"] = scaleNote;
                    auditArr.push_back(std::move(a));
                }
            }
            continue;
        }

        // 2. Text
        ComPtr<CxTxt::ICxDbText> txt;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&txt)) && txt) {
            for (const auto& ed : edits) {
                if (ed.target_kind != "any" && ed.target_kind != "text") continue;
                BstrGuard curContent, curFmt;
                txt->GetContents(&curContent);
                txt->GetCaxaFormatStr(&curFmt);
                std::string sContent = curContent.str();
                std::string sFmt = curFmt.str();

                bool hit = false;
                if (ed.has_pid) {
                    hit = (static_cast<unsigned long long>(pid) == ed.pid);
                } else if (ed.replace_mode) {
                    hit = (sContent.find(ed.old_str) != std::string::npos) || (sFmt.find(ed.old_str) != std::string::npos);
                } else if (!ed.match_text.empty()) {
                    if (ed.substring) hit = (sContent.find(ed.match_text) != std::string::npos);
                    else hit = (sContent == ed.match_text);
                }
                if (!hit) continue;

                bool didChange = false;
                std::string newValStr;
                if (ed.replace_mode) {
                    bool chFmt = false, chTxt = false;
                    std::string nFmt = replace_all_str(sFmt, ed.old_str, ed.new_str, chFmt);
                    std::string nTxt = replace_all_str(sContent, ed.old_str, ed.new_str, chTxt);
                    if (chFmt && !sFmt.empty()) {
                        BstrGuard b(utf8_to_bstr(nFmt));
                        txt->GenFromCaxaFormatStr(b.b, 1);
                        newValStr = nFmt;
                        didChange = true;
                    } else if (chTxt) {
                        BstrGuard b(utf8_to_bstr(nTxt));
                        txt->SetContents(b.b);
                        newValStr = nTxt;
                        didChange = true;
                    }
                } else {
                    if (ed.set_caxa_format) {
                        BstrGuard b(utf8_to_bstr(ed.caxa_format));
                        txt->GenFromCaxaFormatStr(b.b, 1);
                        newValStr = ed.caxa_format;
                        didChange = true;
                    } else if (ed.set_text) {
                        BstrGuard b(utf8_to_bstr(ed.text));
                        txt->SetContents(b.b);
                        newValStr = ed.text;
                        didChange = true;
                    }
                }
                if (didChange) {
                    long dummy = 0; obj->Update(&dummy);
                    blockDirty = true;
                    ++updatedCount;
                    mjson::Value a = mjson::Value::object();
                    a["kind"] = "text";
                    a["pid"] = static_cast<unsigned long long>(pid);
                    a["old_text"] = sContent;
                    a["new_text"] = newValStr;
                    auditArr.push_back(std::move(a));
                }
            }
            continue;
        }

        // 3. Roughness
        ComPtr<CxAnn::ICxDbDimRough> rough;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimRough), (void**)&rough)) && rough) {
            for (const auto& ed : edits) {
                if (ed.target_kind != "any" && ed.target_kind != "roughness") continue;
                if (!ed.has_pid || static_cast<unsigned long long>(pid) != ed.pid) continue;
                bool didChange = false;
                if (ed.set_up_val) { BstrGuard b(utf8_to_bstr(ed.up_val)); rough->put_UpVal(b.b); didChange = true; }
                if (ed.set_down_val) { BstrGuard b(utf8_to_bstr(ed.down_val)); rough->put_DownVal(b.b); didChange = true; }
                if (ed.set_min_rough) { BstrGuard b(utf8_to_bstr(ed.min_rough)); rough->put_MinRough(b.b); didChange = true; }
                if (ed.set_max_rough) { BstrGuard b(utf8_to_bstr(ed.max_rough)); rough->put_MaxRough(b.b); didChange = true; }
                if (didChange) {
                    long dummy = 0; obj->Update(&dummy);
                    blockDirty = true;
                    ++updatedCount;
                    mjson::Value a = mjson::Value::object();
                    a["kind"] = "roughness";
                    a["pid"] = static_cast<unsigned long long>(pid);
                    auditArr.push_back(std::move(a));
                }
            }
            continue;
        }

        // 4. GeoTol (GD&T)
        ComPtr<CxAnn::ICxDbDimGeoTol> gtol;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimGeoTol), (void**)&gtol)) && gtol) {
            for (const auto& ed : edits) {
                if (ed.target_kind != "any" && ed.target_kind != "geotol") continue;
                if (!ed.has_pid || static_cast<unsigned long long>(pid) != ed.pid) continue;
                bool didChange = false;
                if (ed.set_gt_top_note) { BstrGuard b(utf8_to_bstr(ed.gt_top_note)); gtol->put_TopNote(b.b); didChange = true; }
                if (ed.set_gt_bot_note) { BstrGuard b(utf8_to_bstr(ed.gt_bot_note)); gtol->put_BottomNote(b.b); didChange = true; }
                if (ed.set_gt_val1 || ed.set_gt_datum1 || ed.set_gt_datum2) {
                    ComPtr<CxAnn::ICxGeoTolColl> gcoll;
                    if (SUCCEEDED(gtol->get_GeoTols(&gcoll)) && gcoll) {
                        LONG_PTR gp = 0; gcoll->GetHeadPosition(&gp);
                        int rIdx = 0;
                        while (gp) {
                            ComPtr<CxAnn::ICxGeoTol> item; gcoll->GetNext(&gp, &item);
                            if (item && rIdx == ed.geotol_row) {
                                if (ed.set_gt_val1) { BstrGuard b(utf8_to_bstr(ed.gt_val1)); item->put_ToleVal1(b.b); didChange = true; }
                                if (ed.set_gt_datum1) { BstrGuard b(utf8_to_bstr(ed.gt_datum1)); item->put_Datum1(b.b); didChange = true; }
                                if (ed.set_gt_datum2) { BstrGuard b(utf8_to_bstr(ed.gt_datum2)); item->put_Datum2(b.b); didChange = true; }
                                break;
                            }
                            ++rIdx;
                        }
                    }
                }
                if (didChange) {
                    long dummy = 0; obj->Update(&dummy);
                    blockDirty = true;
                    ++updatedCount;
                    mjson::Value a = mjson::Value::object();
                    a["kind"] = "geotol";
                    a["pid"] = static_cast<unsigned long long>(pid);
                    auditArr.push_back(std::move(a));
                }
            }
            continue;
        }

        // Recurse nested blocks
        ComPtr<CxCard::ICxDbBlkReference> bref;
        if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxDbBlkReference), (void**)&bref)) && bref) {
            ComPtr<CxCard::ICxDbBlock> subBlk;
            if (SUCCEEDED(bref->GetRefBlk(&subBlk)) && subBlk) {
                apply_edits_in_block(subBlk.p, depth + 1, edits, updatedCount, auditArr);
            }
        }
    }
    if (blockDirty && blk) {
        blk->MakeDirty();
    }
}

// ---------- Live Refresh, Window & File Helpers (v2.4.0) ----------
struct FindMainWndCtx {
    DWORD pid = 0;
    HWND best = nullptr;
    long long bestArea = -1;
};

static BOOL CALLBACK FindCaxaMainWndProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<FindMainWndCtx*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CAPTION) == 0) return TRUE;
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return TRUE;
    long long area = static_cast<long long>(rc.right - rc.left) * static_cast<long long>(rc.bottom - rc.top);
    if (area > ctx->bestArea) {
        ctx->bestArea = area;
        ctx->best = hwnd;
    }
    return TRUE;
}

static HWND find_caxa_main_window() {
    FindMainWndCtx ctx;
    ctx.pid = GetCurrentProcessId();
    EnumWindows(FindCaxaMainWndProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.best;
}

static std::string normalize_path_key(const std::string& p) {
    std::string out = p;
    for (char& ch : out) {
        if (ch == '/') ch = '\\';
        else ch = static_cast<char>(::tolower(static_cast<unsigned char>(ch)));
    }
    while (out.size() > 3 && out.back() == '\\') out.pop_back();
    return out;
}

static bool activate_mdi_path(const std::string& path) {
    const auto wide = utf8_to_wide(path);
    if (crx_target_document(wide.c_str(),1)) return true;
    // The CRX activation API can decline activation in application context.
    // Ask the native MDI client, then independently check the full CRX path.
    HWND main=find_caxa_main_window();
    if (!main || wide.empty()) return false;
    HWND client=FindWindowExW(main,nullptr,L"MDIClient",nullptr);
    if (!client) return false;
    auto file=wide.substr(wide.find_last_of(L"\\/")+1);
    HWND match=nullptr;
    for (HWND child=GetWindow(client,GW_CHILD); child; child=GetWindow(child,GW_HWNDNEXT)) {
        if (!(GetWindowLongPtrW(child,GWL_EXSTYLE)&WS_EX_MDICHILD)) continue;
        wchar_t title[2048]={}; GetWindowTextW(child,title,2048);
        std::wstring name(title);
        if (!name.empty() && name.back()==L'*') name.pop_back();
        if (_wcsicmp(name.c_str(),file.c_str()) && _wcsicmp(name.c_str(),wide.c_str())) continue;
        if (match) return false;
        match=child;
    }
    if (match) SendMessageW(client,WM_MDIACTIVATE,reinterpret_cast<WPARAM>(match),0);
    return crx_target_document(wide.c_str(),0);
}

static unsigned long long get_file_mtime_u64(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    std::wstring wp = utf8_to_wide(path);
    if (!GetFileAttributesExW(wp.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<unsigned long long>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
           static_cast<unsigned long long>(fad.ftLastWriteTime.dwLowDateTime);
}

static int get_doc_card_count(CxSvc::ICxDocument* doc) {
    if (!doc) return 0;
    ComPtr<CxSvc::ICxDataBase> db;
    if (FAILED(doc->GetDataBase(&db)) || !db) return 0;
    ComPtr<CxCard::ICxDbDraft> draft;
    if (FAILED(db->QueryInterface(__uuidof(CxCard::ICxDbDraft), (void**)&draft)) || !draft) return 0;
    ComPtr<CxCard::ICxCappCardColl> cardColl;
    if (!find_in_global_dict(draft.p, cardColl) || !cardColl) return 0;
    int cnt = 0;
    if (SUCCEEDED(cardColl->GetCount(&cnt)) && cnt > 0) return cnt;
    ComPtr<CxCard::ICxDbObjColl> refList;
    if (SUCCEEDED(cardColl->GetCardRefList(&refList)) && refList) {
        ULONG_PTR ucnt = 0;
        if (SUCCEEDED(refList->GetCount(&ucnt))) return static_cast<int>(ucnt);
    }
    return cnt;
}

static void invalidate_card_display(CxSvc::ICxDocument* doc, CxCard::ICxCappCard* card) {
    if (!card) return;
    card->SetCardModifyFlag(1);
    ComPtr<CxCard::ICxDbEntity> cardEnt;
    if (SUCCEEDED(card->QueryInterface(__uuidof(CxCard::ICxDbEntity), (void**)&cardEnt)) && cardEnt) {
        cardEnt->ClearDispData();
        cardEnt->Generate();
    }
    if (doc) {
        ComPtr<CxSvc::ICxSession> sess;
        if (SUCCEEDED(doc->GetSession(&sess)) && sess) {
            ComPtr<CxSvc::ICxVisualManager> vm;
            if (SUCCEEDED(sess->GetVisualManager(&vm)) && vm) {
                ComPtr<CxSvc::ICxGiDevice> svcDev;
                if (SUCCEEDED(vm->GetDevice(&svcDev)) && svcDev) {
                    ComPtr<CxCard::ICxDisplay> disp;
                    if (SUCCEEDED(card->QueryInterface(__uuidof(CxCard::ICxDisplay), (void**)&disp)) && disp) {
                        ComPtr<CxCard::ICxGiDevice> cardDev;
                        if (SUCCEEDED(svcDev->QueryInterface(__uuidof(CxCard::ICxGiDevice), (void**)&cardDev)) && cardDev) {
                            disp->Regenerate(cardDev.p);
                        }
                    }
                }
            }
        }
    }
}

static bool refresh_document_view(CxSvc::ICxDocument* doc, CxCard::ICxDbDraft* draft) {
    bool ok = false;
    if (draft) {
        draft->put_RedrawFlag(VARIANT_TRUE);
        ok = true;
    }
    if (doc) {
        ComPtr<CxSvc::ICxSession> sess;
        if (SUCCEEDED(doc->GetSession(&sess)) && sess) {
            ComPtr<CxSvc::ICxVisualManager> vm;
            if (SUCCEEDED(sess->GetVisualManager(&vm)) && vm) {
                if (SUCCEEDED(vm->Draw(VARIANT_TRUE))) ok = true;
            }
        }
    }
    HWND hMain = find_caxa_main_window();
    if (hMain) {
        RedrawWindow(hMain, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        ok = true;
    }
    return ok;
}

// ---------- Main STA Command Dispatcher ----------
static mjson::Value make_err(const std::string& msg) {
    mjson::Value r = mjson::Value::object();
    r["ok"] = false;
    r["error"] = msg;
    return r;
}

static mjson::Value handle_rpc_on_sta(const std::string& reqLine) {
    mjson::Value req;
    try {
        req = mjson::parse(reqLine);
    } catch (const std::exception& ex) {
        return make_err(std::string("Invalid JSON request: ") + ex.what());
    }

    std::string method = req.has("method") ? req.get("method")->as_string() : "";
    mjson::Value emptyParams = mjson::Value::object();
    const mjson::Value& params = req.has("params") ? *req.get("params") : emptyParams;

    mjson::Value res = mjson::Value::object();
    res["ok"] = true;

    if (method == "ping") {
        res["bridge_version"] = "2.8.5";
        res["pipe"] = "\\\\.\\pipe\\caxa_capp_2026_mcp";
        if (g_pServer) {
            BstrGuard appPath;
            g_pServer->GetAppPath(&appPath);
            res["caxa_app_path"] = appPath.str();
            ComPtr<CxSvc::ICxDocumentColl> dcoll;
            ULONG_PTR dcnt = 0;
            if (SUCCEEDED(g_pServer->GetDocumentColl(&dcoll)) && dcoll) dcoll->GetCount(&dcnt);
            res["open_doc_count"] = static_cast<unsigned long long>(dcnt);
            ComPtr<CxSvc::ICxDocument> adoc;
            if (SUCCEEDED(g_pServer->GetActiveDocument(&adoc)) && adoc) {
                BstrGuard pth, ttl;
                adoc->GetPathName(&pth);
                adoc->get_TitleName(&ttl);
                res["active_doc_path"] = pth.str();
                res["active_doc_title"] = ttl.str();
                res["active_card_count"] = get_doc_card_count(adoc.p);
            }
        }
        return res;
    }

    if (method == "list_documents") {
        if (!g_pServer) return make_err("ICxServer not ready");
        ComPtr<CxSvc::ICxDocumentColl> coll;
        if (FAILED(g_pServer->GetDocumentColl(&coll)) || !coll) return make_err("GetDocumentColl failed");
        ComPtr<CxSvc::ICxDocument> activeDoc;
        g_pServer->GetActiveDocument(&activeDoc);

        mjson::Value arr = mjson::Value::array();
        LONG_PTR pos = 0;
        coll->GetHeadPosition(&pos);
        int idx = 0;
        while (pos) {
            ComPtr<CxSvc::ICxDocument> doc;
            coll->GetNext(&pos, &doc);
            if (!doc) continue;
            BstrGuard pth, ttl;
            doc->GetPathName(&pth);
            doc->get_TitleName(&ttl);
            VARIANT_BOOL ro = VARIANT_FALSE, isNew = VARIANT_FALSE;
            doc->get_IsReadOnly(&ro);
            doc->get_IsNew(&isNew);
            mjson::Value dj = mjson::Value::object();
            dj["index"] = idx;
            dj["title"] = ttl.str();
            dj["path"] = pth.str();
            dj["is_active"] = (activeDoc.p == doc.p);
            dj["is_readonly"] = (ro != VARIANT_FALSE);
            dj["is_new"] = (isNew != VARIANT_FALSE);
            dj["card_count"] = get_doc_card_count(doc.p);
            arr.push_back(std::move(dj));
            ++idx;
        }
        res["documents"] = std::move(arr);
        return res;
    }

    if (method == "activate_document") {
        if (!g_pServer) return make_err("ICxServer not ready");
        ComPtr<CxSvc::ICxDocumentColl> coll;
        if (FAILED(g_pServer->GetDocumentColl(&coll)) || !coll) return make_err("GetDocumentColl failed");
        int targetIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        std::string targetPath = params.has("path") ? params.get("path")->as_string() : "";
        std::string targetKey = normalize_path_key(targetPath);

        LONG_PTR pos = 0;
        coll->GetHeadPosition(&pos);
        int idx = 0;
        ComPtr<CxSvc::ICxDocument> found;
        int foundIdx = -1;
        std::string foundPath, foundTitle;
        while (pos) {
            ComPtr<CxSvc::ICxDocument> d;
            coll->GetNext(&pos, &d);
            if (!d) { ++idx; continue; }
            BstrGuard pth, ttl;
            d->GetPathName(&pth);
            d->get_TitleName(&ttl);
            bool match = false;
            if (targetIdx >= 0 && idx == targetIdx) match = true;
            else if (!targetKey.empty() && normalize_path_key(pth.str()) == targetKey) match = true;
            if (match) {
                found = std::move(d);
                foundIdx = idx;
                foundPath = pth.str();
                foundTitle = ttl.str();
                break;
            }
            ++idx;
        }
        if (!found) return make_err("Target document not found in open CAXA documents");
        if (!activate_mdi_path(foundPath))
            return make_err("Cannot activate requested MDI document");
        g_pServer->ActiveDocument(found.p);
        ComPtr<CxSvc::ICxDataBase> db;
        ComPtr<CxCard::ICxDbDraft> draft;
        if (SUCCEEDED(found->GetDataBase(&db)) && db) {
            db->QueryInterface(__uuidof(CxCard::ICxDbDraft), (void**)&draft);
        }
        refresh_document_view(found.p, draft.p);
        res["doc_index"] = foundIdx;
        res["path"] = foundPath;
        res["title"] = foundTitle;
        res["card_count"] = get_doc_card_count(found.p);
        return res;
    }

    if (method == "refresh_view") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);
        res["refreshed"] = refresh_document_view(doc.p, draft.p);
        return res;
    }

    if (method == "open_document") {
        if (!g_pServer) return make_err("ICxServer not ready");
        std::string path = params.has("path") ? params.get("path")->as_string() : "";
        if (path.empty()) return make_err("Missing required parameter: path");
        std::string tmpl = params.has("template_id") ? params.get("template_id")->as_string() : "";
        bool isCxp = false;
        {
            std::string lower = path;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
            if (lower.size() >= 4 && lower.substr(lower.size() - 4) == ".cxp") isCxp = true;
            if (tmpl.empty()) tmpl = isCxp ? "ID_CAPP_TMPL" : "ID_DFT_TMPL";
        }
        // Fast path: if already open with full cards, just activate it instead of opening a duplicate!
        {
            std::string key = normalize_path_key(path);
            ComPtr<CxSvc::ICxDocumentColl> coll;
            if (SUCCEEDED(g_pServer->GetDocumentColl(&coll)) && coll) {
                LONG_PTR pos = 0; coll->GetHeadPosition(&pos);
                int idx = 0;
                while (pos) {
                    ComPtr<CxSvc::ICxDocument> d; coll->GetNext(&pos, &d);
                    if (d) {
                        BstrGuard pth, ttl;
                        d->GetPathName(&pth);
                        d->get_TitleName(&ttl);
                        if (normalize_path_key(pth.str()) == key) {
                            int cc = get_doc_card_count(d.p);
                            if (!isCxp || cc > 0) {
                                g_pServer->ActiveDocument(d.p);
                                ComPtr<CxSvc::ICxDataBase> db;
                                ComPtr<CxCard::ICxDbDraft> dr;
                                if (SUCCEEDED(d->GetDataBase(&db)) && db) db->QueryInterface(__uuidof(CxCard::ICxDbDraft), (void**)&dr);
                                refresh_document_view(d.p, dr.p);
                                res["path"] = pth.str();
                                res["title"] = ttl.str();
                                res["doc_index"] = idx;
                                res["card_count"] = cc;
                                res["already_open"] = true;
                                return res;
                            }
                        }
                    }
                    ++idx;
                }
            }
        }
        // Primary path (v2.4.1): Native in-process MFC CWinApp::OpenDocumentFile()
        // Opens a real MDI GUI tab inside the running CAXA with ALL CAPP cards (ICxCappCardColl)
        // and Ctrl+S in-place save 100% initialized — NO second process, NO 0-card bug!
        bool useMfcOpen = params.has("mfc_open") ? params.get("mfc_open")->as_bool(true) : true;
        if (useMfcOpen) {
            std::wstring wp = utf8_to_wide(path);
            g_autoDismissDialogs.store(true);
            bool mfcOk = mfc_open_document_file(wp.c_str());
            g_autoDismissDialogs.store(false);
            if (mfcOk) {
                std::string key = normalize_path_key(path);
                ComPtr<CxSvc::ICxDocumentColl> coll;
                if (SUCCEEDED(g_pServer->GetDocumentColl(&coll)) && coll) {
                    LONG_PTR pos = 0; coll->GetHeadPosition(&pos);
                    int idx = 0;
                    while (pos) {
                        ComPtr<CxSvc::ICxDocument> d; coll->GetNext(&pos, &d);
                        if (d) {
                            BstrGuard pth, ttl;
                            d->GetPathName(&pth);
                            d->get_TitleName(&ttl);
                            if (normalize_path_key(pth.str()) == key) {
                                g_pServer->ActiveDocument(d.p);
                                ComPtr<CxSvc::ICxDataBase> db;
                                ComPtr<CxCard::ICxDbDraft> dr;
                                if (SUCCEEDED(d->GetDataBase(&db)) && db) db->QueryInterface(__uuidof(CxCard::ICxDbDraft), (void**)&dr);
                                refresh_document_view(d.p, dr.p);
                                res["path"] = pth.str();
                                res["title"] = ttl.str();
                                res["doc_index"] = idx;
                                res["card_count"] = get_doc_card_count(d.p);
                                res["already_open"] = false;
                                res["open_mode"] = "mfc_gui_open";
                                return res;
                            }
                        }
                        ++idx;
                    }
                }
            }
        }
        bool newDoc = params.has("new_doc") ? params.get("new_doc")->as_bool(true) : true;
        ComPtr<CxSvc::ICxDocument> doc;
        if (newDoc) {
            BstrGuard bTmpl(utf8_to_bstr(tmpl));
            HRESULT hr = g_pServer->NewDocument(bTmpl.b, &doc);
            if (FAILED(hr) || !doc) {
                return make_err("NewDocument failed for template_id=" + tmpl + " hr=" + std::to_string(hr));
            }
        } else {
            if (FAILED(g_pServer->GetActiveDocument(&doc)) || !doc) {
                BstrGuard bTmpl(utf8_to_bstr(tmpl));
                g_pServer->NewDocument(bTmpl.b, &doc);
            }
        }
        if (!doc) return make_err("Failed to obtain document");
        ComPtr<CxSvc::ICxDataBase> db;
        if (FAILED(doc->GetDataBase(&db)) || !db) return make_err("GetDataBase failed");
        ComPtr<CxCard::ICxDbDraft> draft;
        if (FAILED(db->QueryInterface(__uuidof(CxCard::ICxDbDraft), (void**)&draft)) || !draft) {
            return make_err("QI ICxDbDraft failed");
        }
        BstrGuard bPath(utf8_to_bstr(path));
        g_autoDismissDialogs.store(true);
        HRESULT hr = draft->Load(bPath.b, VARIANT_FALSE);
        g_autoDismissDialogs.store(false);
        if (FAILED(hr)) {
            return make_err("ICxDbDraft::Load failed for " + path + " hr=" + std::to_string(hr));
        }
        doc->SetPathName(bPath.b);
        draft->SetFilePathName(bPath.b);
        size_t sl = path.find_last_of("\\/");
        std::string base = (sl == std::string::npos) ? path : path.substr(sl + 1);
        BstrGuard bTitle(utf8_to_bstr(base));
        doc->put_TitleName(bTitle.b);
        g_pServer->ActiveDocument(doc.p);
        refresh_document_view(doc.p, draft.p);
        res["path"] = path;
        res["template_id"] = tmpl;
        res["title"] = base;
        res["card_count"] = get_doc_card_count(doc.p);
        res["already_open"] = false;
        return res;
    }

    if (method == "save_document") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        BstrGuard bCurPath;
        doc->GetPathName(&bCurPath);
        std::string curPath = bCurPath.str();

        std::string savePath = params.has("path") ? params.get("path")->as_string() : "";
        if (savePath.empty()) savePath = curPath;
        if (savePath.empty()) return make_err("No save path specified and document has no existing path");

        if (params.has("expected_path") && normalize_path_key(params.get("expected_path")->as_string()) != normalize_path_key(curPath))
            return make_err("Document changed before save");
        bool isSamePath = !curPath.empty() && (normalize_path_key(savePath) == normalize_path_key(curPath));
        if (isSamePath) {
            // Try native MFC ID_FILE_SAVE (0xE103) first: commits in-place via CAXA's own open IStorage without STG_E_SHAREVIOLATION!
            HWND hMain = find_caxa_main_window();
            if (hMain) {
                if (!activate_mdi_path(curPath))
                    return make_err("Cannot verify save target MDI document");
                unsigned long long mtimeBefore = get_file_mtime_u64(savePath);
                draft->put_ModifyFlag(VARIANT_TRUE);
                g_autoDismissDialogs.store(true);
                SendMessageW(hMain, WM_COMMAND, MAKEWPARAM(0xE103, 0), 0);
                g_autoDismissDialogs.store(false);
                unsigned long long mtimeAfter = get_file_mtime_u64(savePath);
                VARIANT_BOOL stillDirty = VARIANT_TRUE;
                draft->get_ModifyFlag(&stillDirty);
                if ((mtimeAfter > mtimeBefore) || (stillDirty == VARIANT_FALSE && mtimeAfter > 0)) {
                    res["saved_path"] = savePath;
                    res["save_mode"] = "inplace_mfc_save";
                    return res;
                }
            }
        }

        BstrGuard bPath(utf8_to_bstr(savePath));
        g_autoDismissDialogs.store(true);
        HRESULT hr = draft->Save(bPath.b);
        g_autoDismissDialogs.store(false);
        if (FAILED(hr)) return make_err("ICxDbDraft::Save failed hr=" + std::to_string(hr));
        doc->SetPathName(bPath.b);
        draft->SetFilePathName(bPath.b);
        draft->put_ModifyFlag(VARIANT_FALSE);
        res["saved_path"] = savePath;
        res["save_mode"] = isSamePath ? "inplace_draft_save" : "save_as";
        return res;
    }

    if (method == "inspect_dictionary") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        ComPtr<CxCard::ICxDbDictionary> dict;
        if (FAILED(draft->GetGlobalDictionary(&dict)) || !dict) return make_err("GetGlobalDictionary failed");
        ComPtr<CxCard::ICxDbObjMgr> mgr;
        if (FAILED(dict->QueryInterface(__uuidof(CxCard::ICxDbObjMgr), (void**)&mgr)) || !mgr) {
            return make_err("Dictionary does not implement ICxDbObjMgr");
        }
        mjson::Value items = mjson::Value::array();
        LONG_PTR pos = 0;
        mgr->GetHeadPosition(&pos);
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj;
            mgr->GetNext(&pos, &obj);
            if (!obj) continue;
            mjson::Value it = mjson::Value::object();
            GUID cid{};
            if (SUCCEEDED(obj->GetClassID(&cid))) it["clsid"] = guid_to_str(cid);
            ComPtr<CxCard::ICxDbDictItem> di;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxDbDictItem), (void**)&di)) && di) {
                BstrGuard nm; di->get_Name(&nm);
                it["dict_name"] = nm.str();
            }
            mjson::Value ifaces = mjson::Value::array();
            ComPtr<CxCard::ICxCappCardColl> t1; if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCardColl), (void**)&t1))) ifaces.push_back("ICxCappCardColl");
            ComPtr<CxCard::ICxCappCommonAttribColl> t2; if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCommonAttribColl), (void**)&t2))) ifaces.push_back("ICxCappCommonAttribColl");
            ComPtr<CxCard::ICxCappGlobal> t3; if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappGlobal), (void**)&t3))) ifaces.push_back("ICxCappGlobal");
            ComPtr<CxCard::ICxCappTempColl> t4; if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappTempColl), (void**)&t4))) ifaces.push_back("ICxCappTempColl");
            ComPtr<CxCard::ICxCappIDManager> t5; if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappIDManager), (void**)&t5))) ifaces.push_back("ICxCappIDManager");
            ComPtr<CxCard::ICxCappConfig> t6; if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappConfig), (void**)&t6))) ifaces.push_back("ICxCappConfig");
            it["interfaces"] = std::move(ifaces);
            items.push_back(std::move(it));
        }
        res["items"] = std::move(items);
        return res;
    }

    if (method == "get_common_info") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        ComPtr<CxCard::ICxCappCommonAttribColl> commColl;
        if (!find_in_global_dict(draft.p, commColl)) return make_err("ICxCappCommonAttribColl not found");
        ComPtr<CxCard::ICxDbObjColl> list;
        if (FAILED(commColl->GetCommonAttribList(&list)) || !list) return make_err("GetCommonAttribList failed");

        mjson::Value info = mjson::Value::object();
        mjson::Value arr = mjson::Value::array();
        LONG_PTR pos = 0;
        list->GetHeadPosition(&pos);
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj;
            list->GetNext(&pos, &obj);
            if (!obj) continue;
            ComPtr<CxCard::ICxCappCommonAttrib> attr;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCommonAttrib), (void**)&attr)) && attr) {
                BstrGuard nm, val;
                attr->GetCommonAttribName(&nm);
                attr->GetCommonAttribVaule(&val);
                info[nm.str()] = val.str();
                mjson::Value pair = mjson::Value::object();
                pair["name"] = nm.str();
                pair["value"] = val.str();
                arr.push_back(std::move(pair));
            }
        }
        res["common_info"] = std::move(info);
        res["items"] = std::move(arr);
        return res;
    }

    if (method == "set_common_info") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        const mjson::Value* updates = params.get("updates");
        if (!updates || updates->type != mjson::Value::Object) return make_err("Missing object parameter: updates");
        bool syncCards = params.has("sync_cards") ? params.get("sync_cards")->as_bool(true) : true;

        ComPtr<CxCard::ICxCappCommonAttribColl> commColl;
        int updatedCommon = 0, updatedCardCells = 0;
        if (find_in_global_dict(draft.p, commColl)) {
            for (const auto& kv : updates->obj) {
                BstrGuard bName(utf8_to_bstr(kv.first));
                BstrGuard bVal(utf8_to_bstr(kv.second.as_string()));
                ComPtr<CxCard::ICxCappCommonAttrib> attr;
                if (SUCCEEDED(commColl->GetCommonAttribByName(bName.b, &attr)) && attr) {
                    attr->SetCommonAttribVaule(bVal.b);
                    ++updatedCommon;
                }
            }
        }

        if (syncCards) {
            std::vector<CardEntry> cards;
            std::string cerr;
            if (collect_all_cards(draft.p, cards, cerr)) {
                for (auto& ce : cards) {
                    bool cardChanged = false;
                    ComPtr<CxCard::ICxCappTable> headTbl;
                    if (SUCCEEDED(ce.raw->GetColumnTable(&headTbl)) && headTbl) {
                        for (const auto& kv : updates->obj) {
                            BstrGuard bCol(utf8_to_bstr(kv.first));
                            ComPtr<CxCard::ICxCappColumn> col;
                            if (SUCCEEDED(headTbl->GetTableColumnByName(bCol.b, &col)) && col) {
                                ComPtr<CxCard::ICxDbObjColl> cellColl;
                                if (SUCCEEDED(col->GetColumnAllCell(&cellColl)) && cellColl) {
                                    LONG_PTR cpos = 0;
                                    cellColl->GetHeadPosition(&cpos);
                                    while (cpos) {
                                        ComPtr<CxCard::ICxDbObject> cobj;
                                        cellColl->GetNext(&cpos, &cobj);
                                        if (!cobj) continue;
                                        ComPtr<CxCard::ICxCappCell> cell;
                                        if (SUCCEEDED(cobj->QueryInterface(__uuidof(CxCard::ICxCappCell), (void**)&cell)) && cell) {
                                            if (write_cell_text(cell.p, kv.second.as_string(), false)) {
                                                ++updatedCardCells;
                                                cardChanged = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (cardChanged) invalidate_card_display(doc.p, ce.raw);
                }
                release_cards(cards);
            }
        }
        draft->put_ModifyFlag(VARIANT_TRUE);
        crx_regen_active_view();
        refresh_document_view(doc.p, draft.p);
        res["updated_common_attribs"] = updatedCommon;
        res["updated_card_cells"] = updatedCardCells;
        return res;
    }

    if (method == "get_card_tree") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);

        mjson::Value arr = mjson::Value::array();
        for (const auto& c : cards) {
            mjson::Value cj = mjson::Value::object();
            cj["card_index"] = c.flat_index;
            cj["card_id"] = c.card_id;
            int rec=0; c.raw->GetCardRecord(&rec); cj["card_record"]=rec;
            cj["name"] = c.name;
            cj["type"] = c.type_str;
            cj["type_int"] = c.type_int;
            cj["template_name"] = c.template_name;
            cj["page"] = c.page;
            cj["version"] = c.version;
            cj["is_continue"] = c.is_continue;
            if (c.is_continue) cj["parent_card_id"] = c.parent_card_id;

            // Quick peek at key header fields (工序号 / 工序名称) if present
            ComPtr<CxCard::ICxCappTable> headTbl;
            if (SUCCEEDED(c.raw->GetColumnTable(&headTbl)) && headTbl) {
                for (const char* k : {"工序号", "工序名称", "设备名称", "设备型号", "文件编号"}) {
                    BstrGuard bCol(utf8_to_bstr(k));
                    ComPtr<CxCard::ICxCappColumn> col;
                    if (SUCCEEDED(headTbl->GetTableColumnByName(bCol.b, &col)) && col) {
                        ComPtr<CxCard::ICxCappCell> cell;
                        if (find_cell_in_column(col.p, 0, cell) || find_cell_in_column(col.p, 1, cell)) {
                            BstrGuard val; cell->GetCellContentText(&val);
                            if (!val.str().empty()) cj[k] = val.str();
                        }
                    }
                }
            }
            ComPtr<CxCard::ICxDbBlock> blk;
            if (SUCCEEDED(c.raw->GetRefBlk(&blk)) && blk) {
                BstrGuard bnm; blk->get_Name(&bnm);
                cj["block_name"] = bnm.str();
            }
            ComPtr<CxCard::ICxDbBlock> pblk;
            if (get_card_paper_block(draft.p, c, pblk) && pblk) {
                BstrGuard pbnm; pblk->get_Name(&pbnm);
                cj["paper_block_name"] = pbnm.str();
            }
            arr.push_back(std::move(cj));
        }
        res["total_cards"] = static_cast<int>(cards.size());
        res["cards"] = std::move(arr);
        release_cards(cards);
        return res;
    }

    if (method == "get_card_data") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        bool includeEmpty = params.has("include_empty") ? params.get("include_empty")->as_bool(false) : false;
        bool includeFmt = params.has("include_format") ? params.get("include_format")->as_bool(false) : false;
        mjson::Value meta = mjson::Value::object();
        meta["card_index"] = target->flat_index;
        meta["card_id"] = target->card_id;
        meta["name"] = target->name;
        meta["type"] = target->type_str;
        meta["template_name"] = target->template_name;
        meta["page"] = target->page;
        meta["version"] = target->version;
        res["meta"] = std::move(meta);

        // Header table
        ComPtr<CxCard::ICxCappTable> headTbl;
        if (SUCCEEDED(target->raw->GetColumnTable(&headTbl)) && headTbl) {
            res["header_table"] = read_table_json(headTbl.p, includeEmpty, includeFmt);
        }

        // Body tables
        mjson::Value tablesArr = mjson::Value::array();
        ComPtr<CxCard::ICxDbObjColl> tblList;
        if (SUCCEEDED(target->raw->GetTableList(&tblList)) && tblList) {
            LONG_PTR pos = 0;
            tblList->GetHeadPosition(&pos);
            while (pos) {
                ComPtr<CxCard::ICxDbObject> obj;
                tblList->GetNext(&pos, &obj);
                if (!obj) continue;
                ComPtr<CxCard::ICxCappTable> tbl;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappTable), (void**)&tbl)) && tbl) {
                    tablesArr.push_back(read_table_json(tbl.p, includeEmpty, includeFmt));
                }
            }
        }
        res["body_tables"] = std::move(tablesArr);
        release_cards(cards);
        return res;
    }

    if (method == "write_card_cells") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        const mjson::Value* edits = params.get("edits");
        if (!edits || edits->type != mjson::Value::Array) {
            release_cards(cards);
            return make_err("Missing array parameter: edits");
        }

        int written = 0;
        mjson::Value failures = mjson::Value::array();
        for (const auto& ed : edits->arr) {
            std::string tblName = ed.has("table_name") ? ed.get("table_name")->as_string("__HEAD__") : "__HEAD__";
            std::string colName = ed.has("column_name") ? ed.get("column_name")->as_string() : "";
            int row = ed.has("row") ? ed.get("row")->as_int(0) : 0;
            std::string text = ed.has("text") ? ed.get("text")->as_string() : "";
            bool useFmt = ed.has("use_format") ? ed.get("use_format")->as_bool(false) : false;

            ComPtr<CxCard::ICxCappTable> tbl;
            if (tblName == "__HEAD__" || tblName.empty()) {
                target->raw->GetColumnTable(&tbl);
            } else if (tblName == "__MAIN__") {
                target->raw->GetCardMainTable(&tbl);
            } else {
                BstrGuard bt(utf8_to_bstr(tblName));
                target->raw->GetTableByName(bt.b, &tbl);
            }
            if (!tbl) {
                mjson::Value f = mjson::Value::object();
                f["column_name"] = colName;
                f["error"] = "Table not found: " + tblName;
                failures.push_back(std::move(f));
                continue;
            }
            BstrGuard bc(utf8_to_bstr(colName));
            ComPtr<CxCard::ICxCappColumn> col;
            if (FAILED(tbl->GetTableColumnByName(bc.b, &col)) || !col) {
                // Collect available columns to help weak AI self-correct!
                mjson::Value avail = mjson::Value::array();
                ComPtr<CxCard::ICxDbObjColl> allCols;
                if (SUCCEEDED(tbl->GetTableAllColumn(&allCols)) && allCols) {
                    LONG_PTR cp = 0; allCols->GetHeadPosition(&cp);
                    while (cp) {
                        ComPtr<CxCard::ICxDbObject> co; allCols->GetNext(&cp, &co);
                        ComPtr<CxCard::ICxCappColumn> cc;
                        if (co && SUCCEEDED(co->QueryInterface(__uuidof(CxCard::ICxCappColumn), (void**)&cc)) && cc) {
                            BstrGuard cn; cc->GetColumnName(&cn); avail.push_back(cn.str());
                        }
                    }
                }
                mjson::Value f = mjson::Value::object();
                f["table_name"] = tblName;
                f["column_name"] = colName;
                f["error"] = "Column not found: " + colName;
                f["available_columns"] = std::move(avail);
                failures.push_back(std::move(f));
                continue;
            }
            ComPtr<CxCard::ICxCappCell> cell;
            if (!find_cell_in_column(col.p, row, cell)) {
                mjson::Value f = mjson::Value::object();
                f["column_name"] = colName;
                f["row"] = row;
                f["error"] = "Row cell not found at row=" + std::to_string(row);
                failures.push_back(std::move(f));
                continue;
            }
            // Internal workflow metadata only. CAPP retains the old row grouping
            // and linked card identity if only visible text is replaced.
            bool metaOK = true;
            if (ed.has("record")) metaOK = SUCCEEDED(cell->SetCellRecord(ed.get("record")->as_int()));
            if (metaOK && write_cell_text(cell.p, text, useFmt)) {
                ++written;
            } else {
                mjson::Value f = mjson::Value::object();
                f["column_name"] = colName;
                f["row"] = row;
                f["error"] = "SetCellContentText failed";
                failures.push_back(std::move(f));
            }
        }
        if (written > 0) {
            invalidate_card_display(doc.p, target->raw);
            draft->put_ModifyFlag(VARIANT_TRUE);
            crx_regen_active_view();
            refresh_document_view(doc.p, draft.p);
        }
        res["written"] = written;
        res["failures"] = std::move(failures);
        release_cards(cards);
        return res;
    }

    if (method == "get_card_entities") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        std::string scope = params.has("scope") ? params.get("scope")->as_string("paper") : "paper";
        TraverseOpts opts;
        opts.filter_text = params.has("filter_text") ? params.get("filter_text")->as_string() : "";
        opts.max_items = params.has("max_items") ? params.get("max_items")->as_int(2000) : 2000;

        mjson::Value dimsArr = mjson::Value::array();
        mjson::Value textsArr = mjson::Value::array();
        mjson::Value roughArr = mjson::Value::array();
        mjson::Value geotolsArr = mjson::Value::array();
        mjson::Value blocksArr = mjson::Value::array();

        std::string blkName;
        if (scope == "template") {
            ComPtr<CxCard::ICxDbBlock> refBlk;
            if (FAILED(target->raw->GetRefBlk(&refBlk)) || !refBlk) {
                release_cards(cards);
                return make_err("Card has no template RefBlk");
            }
            BstrGuard bn; refBlk->get_Name(&bn); blkName = bn.str();
            walk_block_entities(refBlk.p, "", 0, opts, dimsArr, textsArr, roughArr, geotolsArr, blocksArr);
        } else {
            ComPtr<CxCard::ICxDbBlock> paperBlk;
            if (!get_card_paper_block(draft.p, *target, paperBlk) || !paperBlk) {
                release_cards(cards);
                return make_err("Card has no Paper Space RefBlk");
            }
            BstrGuard bn; paperBlk->get_Name(&bn); blkName = bn.str();
            walk_block_entities(paperBlk.p, "", 0, opts, dimsArr, textsArr, roughArr, geotolsArr, blocksArr);
            if (scope == "both") {
                ComPtr<CxCard::ICxDbBlock> refBlk;
                if (SUCCEEDED(target->raw->GetRefBlk(&refBlk)) && refBlk && refBlk.p != paperBlk.p) {
                    walk_block_entities(refBlk.p, "[template]", 0, opts, dimsArr, textsArr, roughArr, geotolsArr, blocksArr);
                }
            }
        }

        res["card_index"] = target->flat_index;
        res["card_name"] = target->name;
        res["scope"] = scope;
        res["block_name"] = blkName;
        mjson::Value summary = mjson::Value::object();
        summary["dimensions"] = opts.count_dims;
        summary["texts"] = opts.count_texts;
        summary["roughness"] = opts.count_rough;
        summary["geotols"] = opts.count_geotol;
        summary["block_refs"] = opts.count_blocks;
        summary["other_geometry"] = opts.count_other;
        res["summary"] = std::move(summary);
        res["dimensions"] = std::move(dimsArr);
        res["texts"] = std::move(textsArr);
        res["roughness"] = std::move(roughArr);
        res["geotols"] = std::move(geotolsArr);
        res["block_refs"] = std::move(blocksArr);
        release_cards(cards);
        return res;
    }

    if (method == "update_card_entities") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        const mjson::Value* editsVal = params.get("edits");
        if (!editsVal || editsVal->type != mjson::Value::Array) {
            release_cards(cards);
            return make_err("Missing array parameter: edits");
        }
        std::vector<EntityEditSpec> specs;
        for (const auto& e : editsVal->arr) {
            EntityEditSpec s;
            if (e.has("pid")) { s.has_pid = true; s.pid = static_cast<unsigned long long>(e.get("pid")->as_int64()); }
            if (e.has("match_text")) s.match_text = e.get("match_text")->as_string();
            if (e.has("substring")) s.substring = e.get("substring")->as_bool(false);
            s.target_kind = e.has("kind") ? e.get("kind")->as_string("any") : "any";
            if (e.has("base_value")) { s.set_base_value = true; s.base_value = e.get("base_value")->as_string(); }
            if (e.has("text")) { s.set_text = true; s.text = e.get("text")->as_string(); }
            if (e.has("is_user_text")) { s.set_is_user = true; s.is_user = e.get("is_user_text")->as_bool(true); }
            if (e.has("prefix")) { s.set_prefix = true; s.prefix = e.get("prefix")->as_string(); }
            if (e.has("postfix")) { s.set_postfix = true; s.postfix = e.get("postfix")->as_string(); }
            if (e.has("note_text")) { s.set_note = true; s.note = e.get("note_text")->as_string(); }
            if (e.has("value")) { s.set_value = true; s.value = e.get("value")->as_double(); }
            if (e.has("clear_tol")) { s.clear_tol = e.get("clear_tol")->as_bool(false); }
            if (e.has("tol_up")) { s.set_tol_up = true; s.tol_up = e.get("tol_up")->as_double(); }
            if (e.has("tol_down")) { s.set_tol_down = true; s.tol_down = e.get("tol_down")->as_double(); }
            if (e.has("txt_height")) { s.set_txt_height = true; s.txt_height = e.get("txt_height")->as_double(); }
            if (e.has("auto_fix_scale")) { s.auto_fix_scale = e.get("auto_fix_scale")->as_bool(true); }
            if (e.has("caxa_format")) { s.set_caxa_format = true; s.caxa_format = e.get("caxa_format")->as_string(); }
            if (e.has("up_val")) { s.set_up_val = true; s.up_val = e.get("up_val")->as_string(); }
            if (e.has("down_val")) { s.set_down_val = true; s.down_val = e.get("down_val")->as_string(); }
            if (e.has("min_rough")) { s.set_min_rough = true; s.min_rough = e.get("min_rough")->as_string(); }
            if (e.has("max_rough")) { s.set_max_rough = true; s.max_rough = e.get("max_rough")->as_string(); }
            if (e.has("geotol_row")) { s.geotol_row = e.get("geotol_row")->as_int(0); }
            if (e.has("val1")) { s.set_gt_val1 = true; s.gt_val1 = e.get("val1")->as_string(); }
            if (e.has("datum1")) { s.set_gt_datum1 = true; s.gt_datum1 = e.get("datum1")->as_string(); }
            if (e.has("datum2")) { s.set_gt_datum2 = true; s.gt_datum2 = e.get("datum2")->as_string(); }
            if (e.has("top_note")) { s.set_gt_top_note = true; s.gt_top_note = e.get("top_note")->as_string(); }
            if (e.has("bottom_note")) { s.set_gt_bot_note = true; s.gt_bot_note = e.get("bottom_note")->as_string(); }
            if (e.has("old_text") && e.has("new_text")) {
                s.replace_mode = true;
                s.old_str = e.get("old_text")->as_string();
                s.new_str = e.get("new_text")->as_string();
            }
            specs.push_back(std::move(s));
        }

        std::string scope = params.has("scope") ? params.get("scope")->as_string("paper") : "paper";
        int updated = 0;
        mjson::Value audit = mjson::Value::array();
        if (scope == "template") {
            ComPtr<CxCard::ICxDbBlock> refBlk;
            if (FAILED(target->raw->GetRefBlk(&refBlk)) || !refBlk) {
                release_cards(cards);
                return make_err("Card has no template RefBlk");
            }
            apply_edits_in_block(refBlk.p, 0, specs, updated, audit);
        } else {
            ComPtr<CxCard::ICxDbBlock> paperBlk;
            if (!get_card_paper_block(draft.p, *target, paperBlk) || !paperBlk) {
                release_cards(cards);
                return make_err("Card has no Paper Space RefBlk");
            }
            apply_edits_in_block(paperBlk.p, 0, specs, updated, audit);
            if (scope == "both") {
                ComPtr<CxCard::ICxDbBlock> refBlk;
                if (SUCCEEDED(target->raw->GetRefBlk(&refBlk)) && refBlk && refBlk.p != paperBlk.p) {
                    apply_edits_in_block(refBlk.p, 0, specs, updated, audit);
                }
            }
        }
        if (updated > 0) {
            target->raw->SetCardModifyFlag(1);
            draft->put_ModifyFlag(VARIANT_TRUE);
            refresh_document_view(doc.p, draft.p);
        }
        res["updated_count"] = updated;
        res["audit"] = std::move(audit);
        release_cards(cards);
        return res;
    }

    if (method == "batch_replace_all") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        const mjson::Value* rulesVal = params.get("rules");
        if (!rulesVal || rulesVal->type != mjson::Value::Array) return make_err("Missing array parameter: rules");
        bool includeCells = params.has("include_cells") ? params.get("include_cells")->as_bool(true) : true;
        bool includeEntities = params.has("include_entities") ? params.get("include_entities")->as_bool(true) : true;
        bool includeCommon = params.has("include_common") ? params.get("include_common")->as_bool(true) : true;

        std::vector<std::pair<std::string, std::string>> rules;
        std::vector<EntityEditSpec> entSpecs;
        for (const auto& r : rulesVal->arr) {
            std::string o = r.has("old") ? r.get("old")->as_string() : "";
            std::string n = r.has("new") ? r.get("new")->as_string() : "";
            if (o.empty()) continue;
            rules.emplace_back(o, n);
            EntityEditSpec es;
            es.replace_mode = true; es.old_str = o; es.new_str = n; es.target_kind = "any";
            entSpecs.push_back(std::move(es));
        }

        int commonHits = 0, cellHits = 0, entityHits = 0;
        if (includeCommon) {
            ComPtr<CxCard::ICxCappCommonAttribColl> commColl;
            if (find_in_global_dict(draft.p, commColl)) {
                ComPtr<CxCard::ICxDbObjColl> list;
                if (SUCCEEDED(commColl->GetCommonAttribList(&list)) && list) {
                    LONG_PTR pos = 0; list->GetHeadPosition(&pos);
                    while (pos) {
                        ComPtr<CxCard::ICxDbObject> obj; list->GetNext(&pos, &obj);
                        ComPtr<CxCard::ICxCappCommonAttrib> attr;
                        if (obj && SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCommonAttrib), (void**)&attr)) && attr) {
                            BstrGuard val; attr->GetCommonAttribVaule(&val);
                            std::string s = val.str();
                            bool ch = false;
                            for (const auto& kv : rules) s = replace_all_str(s, kv.first, kv.second, ch);
                            if (ch) { BstrGuard nb(utf8_to_bstr(s)); attr->SetCommonAttribVaule(nb.b); ++commonHits; }
                        }
                    }
                }
            }
        }

        std::vector<CardEntry> cards;
        mjson::Value entAudit = mjson::Value::array();
        if (collect_all_cards(draft.p, cards, err)) {
            for (auto& ce : cards) {
                bool cardDirty = false;
                if (includeCells) {
                    auto processTable = [&](CxCard::ICxCappTable* tbl) {
                        if (!tbl) return;
                        ComPtr<CxCard::ICxDbObjColl> cols;
                        if (FAILED(tbl->GetTableAllColumn(&cols)) || !cols) return;
                        LONG_PTR cp = 0; cols->GetHeadPosition(&cp);
                        while (cp) {
                            ComPtr<CxCard::ICxDbObject> co; cols->GetNext(&cp, &co);
                            ComPtr<CxCard::ICxCappColumn> col;
                            if (!co || FAILED(co->QueryInterface(__uuidof(CxCard::ICxCappColumn), (void**)&col)) || !col) continue;
                            ComPtr<CxCard::ICxDbObjColl> cells;
                            if (FAILED(col->GetColumnAllCell(&cells)) || !cells) continue;
                            LONG_PTR cellp = 0; cells->GetHeadPosition(&cellp);
                            while (cellp) {
                                ComPtr<CxCard::ICxDbObject> clo; cells->GetNext(&cellp, &clo);
                                ComPtr<CxCard::ICxCappCell> cell;
                                if (!clo || FAILED(clo->QueryInterface(__uuidof(CxCard::ICxCappCell), (void**)&cell)) || !cell) continue;
                                BstrGuard ct; cell->GetCellContentText(&ct);
                                std::string s = ct.str();
                                if (s.empty()) continue;
                                bool ch = false;
                                for (const auto& kv : rules) s = replace_all_str(s, kv.first, kv.second, ch);
                                if (ch) {
                                    write_cell_text(cell.p, s, false);
                                    ++cellHits;
                                    cardDirty = true;
                                }
                            }
                        }
                    };
                    ComPtr<CxCard::ICxCappTable> htbl;
                    if (SUCCEEDED(ce.raw->GetColumnTable(&htbl)) && htbl) processTable(htbl.p);
                    ComPtr<CxCard::ICxDbObjColl> tlist;
                    if (SUCCEEDED(ce.raw->GetTableList(&tlist)) && tlist) {
                        LONG_PTR tp = 0; tlist->GetHeadPosition(&tp);
                        while (tp) {
                            ComPtr<CxCard::ICxDbObject> to; tlist->GetNext(&tp, &to);
                            ComPtr<CxCard::ICxCappTable> tbl;
                            if (to && SUCCEEDED(to->QueryInterface(__uuidof(CxCard::ICxCappTable), (void**)&tbl)) && tbl) processTable(tbl.p);
                        }
                    }
                }
                if (includeEntities) {
                    ComPtr<CxCard::ICxDbBlock> pblk;
                    if (get_card_paper_block(draft.p, ce, pblk) && pblk) {
                        int before = entityHits;
                        apply_edits_in_block(pblk.p, 0, entSpecs, entityHits, entAudit);
                        if (entityHits > before) cardDirty = true;
                    }
                }
                if (cardDirty) invalidate_card_display(doc.p, ce.raw);
            }
            release_cards(cards);
        }
        if (commonHits + cellHits + entityHits > 0) {
            draft->put_ModifyFlag(VARIANT_TRUE);
            crx_regen_active_view();
            refresh_document_view(doc.p, draft.p);
        }
        res["common_hits"] = commonHits;
        res["cell_hits"] = cellHits;
        res["entity_hits"] = entityHits;
        res["entity_audit_sample"] = std::move(entAudit);
        return res;
    }

    if (method == "inspect_active_cad") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        TraverseOpts opts;
        opts.filter_text = params.has("filter_text") ? params.get("filter_text")->as_string() : "";
        opts.max_items = params.has("max_items") ? params.get("max_items")->as_int(5000) : 5000;

        mjson::Value dimsArr = mjson::Value::array();
        mjson::Value textsArr = mjson::Value::array();
        mjson::Value roughArr = mjson::Value::array();
        mjson::Value geotolsArr = mjson::Value::array();
        mjson::Value blocksArr = mjson::Value::array();

        ComPtr<CxCard::ICxDbPaper> paper;
        draft->get_ModelSpace(&paper);
        if (!paper) draft->GetCurPaper(&paper);
        if (paper) {
            ComPtr<CxCard::ICxDbBlock> rblk;
            if (SUCCEEDED(paper->GetRefBlk(&rblk)) && rblk) {
                walk_block_entities(rblk.p, "ModelSpace", 0, opts, dimsArr, textsArr, roughArr, geotolsArr, blocksArr);
            }
        }
        // Also inspect PaperMgr if multiple papers
        ComPtr<CxCard::ICxDbObjMgr> pmgr;
        if (SUCCEEDED(draft->GetPaperMgr(&pmgr)) && pmgr) {
            ULONG_PTR pcnt = 0; pmgr->GetCount(&pcnt);
            res["paper_count"] = static_cast<unsigned long long>(pcnt);
        }
        mjson::Value summary = mjson::Value::object();
        summary["dimensions"] = opts.count_dims;
        summary["texts"] = opts.count_texts;
        summary["roughness"] = opts.count_rough;
        summary["geotols"] = opts.count_geotol;
        summary["block_refs"] = opts.count_blocks;
        summary["other_geometry"] = opts.count_other;
        res["summary"] = std::move(summary);
        res["dimensions"] = std::move(dimsArr);
        res["texts"] = std::move(textsArr);
        res["roughness"] = std::move(roughArr);
        res["geotols"] = std::move(geotolsArr);
        res["block_refs"] = std::move(blocksArr);
        return res;
    }

    if (method == "switch_card") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        if (docIdx >= 0 && g_pServer) {
            g_pServer->ActiveDocument(doc.p);
        }
        ComPtr<CxCard::ICxDbBlock> dummyBlk;
        ComPtr<CxCard::ICxDbPaper> paper;
        if (get_card_paper_block(draft.p, *target, dummyBlk, &paper) && paper) {
            draft->SetCurPath(paper.p);
        }
        ComPtr<CxCard::ICxCappGlobal> global;
        if (find_in_global_dict(draft.p, global)) {
            global->SetCurCard(target->raw);
            global->SetCurCardID(target->card_id);
        }
        if (doc) {
            ComPtr<CxSvc::ICxSession> sess;
            if (SUCCEEDED(doc->GetSession(&sess)) && sess) {
                ComPtr<CxSvc::ICxVisualManager> vm;
                if (SUCCEEDED(sess->GetVisualManager(&vm)) && vm) {
                    vm->ResetLogWin();
                }
            }
        }
        crx_regen_active_view();
        refresh_document_view(doc.p, draft.p);
        res["switched_to_card_index"] = target->flat_index;
        res["card_name"] = target->name;
        if (paper) {
            BstrGuard pn; paper->get_Name(&pn);
            res["paper_name"] = pn.str();
        }
        release_cards(cards);
        return res;
    }

    if (method == "get_card_schema") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        res["card_index"] = target->flat_index;
        res["card_id"] = target->card_id;
        res["card_name"] = target->name;
        res["template_name"] = target->template_name;

        mjson::Value headCols = mjson::Value::array();
        ComPtr<CxCard::ICxCappTable> htbl;
        if (SUCCEEDED(target->raw->GetColumnTable(&htbl)) && htbl) {
            ComPtr<CxCard::ICxDbObjColl> cols;
            if (SUCCEEDED(htbl->GetTableAllColumn(&cols)) && cols) {
                LONG_PTR cp = 0; cols->GetHeadPosition(&cp);
                while (cp) {
                    ComPtr<CxCard::ICxDbObject> co; cols->GetNext(&cp, &co);
                    ComPtr<CxCard::ICxCappColumn> col;
                    if (!co || FAILED(co->QueryInterface(__uuidof(CxCard::ICxCappColumn), (void**)&col)) || !col) continue;
                    BstrGuard cn; col->GetColumnName(&cn);
                    int rcnt = 0; col->GetColumnRowNum(&rcnt);
                    std::string sample;
                    ComPtr<CxCard::ICxCappCell> c0;
                    if (find_cell_in_column(col.p, 0, c0) && c0) { BstrGuard t; c0->GetCellContentText(&t); sample = t.str(); }
                    mjson::Value hc = mjson::Value::object();
                    hc["column_name"] = cn.str();
                    hc["row_count"] = rcnt;
                    hc["sample_value"] = sample;
                    headCols.push_back(std::move(hc));
                }
            }
        }
        res["header_columns"] = std::move(headCols);

        mjson::Value bodySchemas = mjson::Value::array();
        ComPtr<CxCard::ICxDbObjColl> tlist;
        if (SUCCEEDED(target->raw->GetTableList(&tlist)) && tlist) {
            LONG_PTR tp = 0; tlist->GetHeadPosition(&tp);
            while (tp) {
                ComPtr<CxCard::ICxDbObject> to; tlist->GetNext(&tp, &to);
                ComPtr<CxCard::ICxCappTable> tbl;
                if (!to || FAILED(to->QueryInterface(__uuidof(CxCard::ICxCappTable), (void**)&tbl)) || !tbl) continue;
                BstrGuard tn; tbl->GetTableName(&tn);
                long isMain = 0; int rn = 0;
                tbl->GetMainTable(&isMain); tbl->GetTableRowNum(&rn);
                // NOTE: Avoid tbl->GetTableRecordNum() (DbCAPPCard.dll NULL-deref on sparse tables)
                mjson::Value ts = mjson::Value::object();
                ts["table_name"] = tn.str();
                ts["is_main_table"] = (isMain != 0);
                ts["row_count"] = rn;
                mjson::Value bcols = mjson::Value::array();
                ComPtr<CxCard::ICxDbObjColl> cols;
                if (SUCCEEDED(tbl->GetTableAllColumn(&cols)) && cols) {
                    LONG_PTR cp = 0; cols->GetHeadPosition(&cp);
                    while (cp) {
                        ComPtr<CxCard::ICxDbObject> co; cols->GetNext(&cp, &co);
                        ComPtr<CxCard::ICxCappColumn> col;
                        if (!co || FAILED(co->QueryInterface(__uuidof(CxCard::ICxCappColumn), (void**)&col)) || !col) continue;
                        BstrGuard cn; col->GetColumnName(&cn);
                        bcols.push_back(cn.str());
                    }
                }
                ts["columns"] = std::move(bcols);
                bodySchemas.push_back(std::move(ts));
            }
        }
        res["body_tables"] = std::move(bodySchemas);
        release_cards(cards);
        return res;
    }

    if (method == "add_table_rows") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        std::string tblName = params.has("table_name") ? params.get("table_name")->as_string("__MAIN__") : "__MAIN__";
        int atRow = params.has("at_row") ? params.get("at_row")->as_int(0) : 0;
        int count = params.has("count") ? params.get("count")->as_int(1) : 1;

        ComPtr<CxCard::ICxCappTable> tbl;
        if (tblName == "__MAIN__" || tblName.empty()) target->raw->GetCardMainTable(&tbl);
        else { BstrGuard bt(utf8_to_bstr(tblName)); target->raw->GetTableByName(bt.b, &tbl); }
        if (!tbl) { release_cards(cards); return make_err("Table not found: " + tblName); }

        int curRows = 0;
        tbl->GetTableRowNum(&curRows);
        bool forceInsert = params.has("force_insert") ? params.get("force_insert")->as_bool(false) : false;
        if (!forceInsert) {
            release_cards(cards);
            return make_err(
                "CAXA 固定版面工艺卡片（当前固定 " + std::to_string(curRows) +
                " 行）不支持直接调 InsertTableRow 动态插行（会导致表结构内存损坏）。请将工步精简控制在 " +
                std::to_string(curRows) + " 行以内，或写入续页卡片。"
            );
        }
        if (curRows <= 0) { release_cards(cards); return make_err("Table has 0 rows; cannot insert rows"); }
        if (atRow < 0) atRow = 0;
        if (atRow >= curRows) atRow = curRows - 1;
        if (count < 1) count = 1;
        if (count > 50) count = 50;

        ComPtr<CxCard::ICxDbObjColl> newCells;
        HRESULT hr = tbl->InsertTableRow(atRow, count, &newCells);
        if (FAILED(hr)) { release_cards(cards); return make_err("InsertTableRow failed hr=" + std::to_string(hr)); }
        target->raw->SetCardModifyFlag(1);
        draft->put_ModifyFlag(VARIANT_TRUE);
        refresh_document_view(doc.p, draft.p);
        int newRows = 0; tbl->GetTableRowNum(&newRows);
        res["inserted"] = count;
        res["new_row_count"] = newRows;
        release_cards(cards);
        return res;
    }

    if (method == "rename_card") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        std::string newName = params.has("new_name") ? params.get("new_name")->as_string() : "";
        if (newName.empty()) { release_cards(cards); return make_err("Missing parameter: new_name"); }
        BstrGuard bn(utf8_to_bstr(newName));
        target->raw->SetCardName(bn.b);
        target->raw->SetCardModifyFlag(1);
        draft->put_ModifyFlag(VARIANT_TRUE);
        refresh_document_view(doc.p, draft.p);
        res["old_name"] = target->name;
        res["new_name"] = newName;
        release_cards(cards);
        return res;
    }

    // Linked operation cards use the global flow record as the source
    // for header fields when CAXA reloads the file. Swap the bindings too.
    if (method == "swap_flow_bindings") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int idx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc,draft,err,idx)) return make_err(err);
        if (!params.has("a") || !params.has("b")) return make_err("Missing source or destination");
        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p,cards,err)) return make_err(err);
        const CardEntry *a=nullptr,*b=nullptr;
        int ra=-1,rb=-1;
        bool ok = resolve_card(cards,*params.get("a"),a,err) && resolve_card(cards,*params.get("b"),b,err)
            && a != b && !a->is_continue && !b->is_continue
            && SUCCEEDED(a->raw->GetCardRecord(&ra)) && SUCCEEDED(b->raw->GetCardRecord(&rb));
        if (ok && ra != rb) {
            ok = SUCCEEDED(a->raw->SetCardRecord(rb)) && SUCCEEDED(b->raw->SetCardRecord(ra));
            int ca=-1,cb=-1;
            ok = ok && SUCCEEDED(a->raw->GetCardRecord(&ca)) && ca==rb &&
                       SUCCEEDED(b->raw->GetCardRecord(&cb)) && cb==ra;
            if (!ok) { a->raw->SetCardRecord(ra); b->raw->SetCardRecord(rb); }
            else draft->put_ModifyFlag(VARIANT_TRUE);
        }
        release_cards(cards);
        if (!ok) return make_err("Cannot swap operation-to-flow record bindings");
        res["old_a"]=ra; res["old_b"]=rb;
        return res;
    }

    if (method == "move_card") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        ComPtr<CxCard::ICxCappCardColl> cardColl;
        if (!find_in_global_dict(draft.p, cardColl) || !cardColl) {
            return make_err("ICxCappCardColl not found in document dictionary");
        }
        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* src = nullptr;
        if (!resolve_card(cards, params, src, err)) { release_cards(cards); return make_err(err); }

        std::string action = params.has("action") ? params.get("action")->as_string("prev") : "prev";
        int targetIdx = params.has("target_card_index") ? params.get("target_card_index")->as_int(-1) : -1;
        const CardEntry* dst = (targetIdx >= 0 && targetIdx < static_cast<int>(cards.size())) ? &cards[targetIdx] : nullptr;
        const int cardCountBefore = static_cast<int>(cards.size());

        // Build top-level (non-continue) card list! ICxCappCardColl::MoveCard* operates on top-level cards
        // and moves attached continue/sketch pages automatically. NEVER pass a continue page as anchor!
        std::vector<const CardEntry*> topCards;
        for (const auto& c : cards) {
            if (!c.is_continue) topCards.push_back(&c);
        }
        auto resolve_top = [&](const CardEntry* c) -> const CardEntry* {
            if (!c) return nullptr;
            if (!c->is_continue) return c;
            for (const CardEntry* tc : topCards) {
                if (tc->card_id > 0 && tc->card_id == c->parent_card_id) return tc;
            }
            // Fallback: nearest preceding top-level card
            const CardEntry* prevTop = nullptr;
            for (const CardEntry* tc : topCards) {
                if (tc->flat_index < c->flat_index) prevTop = tc;
            }
            return prevTop ? prevTop : c;
        };

        HRESULT hr = E_INVALIDARG;
        if (action == "prev") {
            hr = cardColl->MoveCardPre(src->raw);
        } else if (action == "next") {
            hr = cardColl->MoveCardNext(src->raw);
        } else if (action == "before") {
            if (!dst) { release_cards(cards); return make_err("action='before' requires valid target_card_index"); }
            const CardEntry* safeDst = (!src->is_continue && dst->is_continue) ? resolve_top(dst) : dst;
            hr = cardColl->MoveCardBefore(safeDst->raw, src->raw);
        } else if (action == "after") {
            if (!dst) { release_cards(cards); return make_err("action='after' requires valid target_card_index"); }
            const CardEntry* safeDst = (!src->is_continue && dst->is_continue) ? resolve_top(dst) : dst;
            hr = cardColl->MoveCardAfter(safeDst->raw, src->raw);
        } else if (action == "swap") {
            if (!dst || dst->flat_index == src->flat_index) {
                release_cards(cards);
                return make_err("action='swap' requires valid target_card_index != card_index");
            }
            if (src->is_continue || dst->is_continue) {
                release_cards(cards);
                return make_err("action='swap' requires top-level operation cards (non-continue pages)");
            }
            int pos1 = -1, pos2 = -1;
            for (int i = 0; i < static_cast<int>(topCards.size()); ++i) {
                if (topCards[i]->flat_index == src->flat_index) pos1 = i;
                if (topCards[i]->flat_index == dst->flat_index) pos2 = i;
            }
            if (pos1 < 0 || pos2 < 0 || pos1 == pos2) {
                release_cards(cards);
                return make_err("Could not locate top-level cards for swap");
            }
            if (pos1 > pos2) std::swap(pos1, pos2);
            const CardEntry* first = topCards[pos1];
            const CardEntry* second = topCards[pos2];
            if (pos2 == pos1 + 1) {
                // Adjacent top-level ops (regardless of continue/sketch pages!): single MoveCardAfter swaps both groups cleanly!
                hr = cardColl->MoveCardAfter(second->raw, first->raw);
            } else {
                // Non-adjacent top-level ops: anchor on next TOP-LEVEL card (never a continue page!)
                const CardEntry* anchorAfterFirst = topCards[pos1 + 1];
                hr = cardColl->MoveCardAfter(second->raw, first->raw);
                if (SUCCEEDED(hr)) {
                    hr = cardColl->MoveCardBefore(anchorAfterFirst->raw, second->raw);
                }
            }
        } else {
            release_cards(cards);
            return make_err("Invalid action: " + action + " (use prev/next/before/after/swap)");
        }

        std::string srcName = src->name;
        int srcOldIdx = src->flat_index;
        release_cards(cards);

        if (FAILED(hr)) return make_err("ICxCappCardColl move failed hr=" + std::to_string(hr));
        std::vector<CardEntry> afterCards;
        std::string aerr;
        int cardCountAfter = cardCountBefore;
        if (collect_all_cards(draft.p, afterCards, aerr)) {
            cardCountAfter = static_cast<int>(afterCards.size());
            release_cards(afterCards);
        }
        draft->put_ModifyFlag(VARIANT_TRUE);
        crx_regen_active_view();
        refresh_document_view(doc.p, draft.p);
        res["action"] = action;
        res["moved_card_name"] = srcName;
        res["old_card_index"] = srcOldIdx;
        res["card_count_before"] = cardCountBefore;
        res["card_count_after"] = cardCountAfter;
        return res;
    }

    if (method == "delete_card") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        ComPtr<CxCard::ICxCappCardColl> cardColl;
        if (!find_in_global_dict(draft.p, cardColl) || !cardColl) {
            return make_err("ICxCappCardColl not found in document dictionary");
        }
        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        if (cards.size() <= 1) {
            release_cards(cards);
            return make_err("Refusing to delete the last remaining card in the document");
        }
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        std::string delName = target->name;
        int delIdx = target->flat_index;
        bool isCont = target->is_continue;
        HRESULT hr = isCont ? cardColl->DelCardContinuePage(target->raw) : cardColl->DelCard(target->raw);
        if (FAILED(hr) && isCont) {
            hr = cardColl->DelCard(target->raw);
        }
        release_cards(cards);
        if (FAILED(hr)) return make_err("DelCard failed hr=" + std::to_string(hr));
        draft->put_ModifyFlag(VARIANT_TRUE);
        refresh_document_view(doc.p, draft.p);
        res["deleted_card_index"] = delIdx;
        res["deleted_card_name"] = delName;
        return res;
    }

    if (method == "transform_sketch") {
        // Flip / mirror / rotate / translate workpiece sketch entities in Paper Space (e.g. 大头↔小头方位调整)
        // Automatically excludes the A4 card border/table block (ICxCappCard / cardRefBlk).
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        ComPtr<CxCard::ICxDbBlock> paperBlk;
        if (!get_card_paper_block(draft.p, *target, paperBlk) || !paperBlk) {
            release_cards(cards);
            return make_err("Card has no Paper Space block");
        }
        paperBlk->CheckLoaded();

        // Identify the card template block so we NEVER mirror the A4 card frame/title block!
        ComPtr<CxCard::ICxDbBlock> cardRefBlk;
        target->raw->GetRefBlk(&cardRefBlk);
        uintptr_t cardRefKey = 0;
        if (cardRefBlk) {
            ComPtr<IUnknown> u;
            if (SUCCEEDED(cardRefBlk->QueryInterface(IID_IUnknown, (void**)&u)) && u)
                cardRefKey = reinterpret_cast<uintptr_t>(u.p);
        }

        std::string mode = params.has("mode") ? params.get("mode")->as_string("horizontal") : "horizontal";
        bool dryRun = params.has("dry_run") ? params.get("dry_run")->as_bool(false) : false;
        bool includeDims = params.has("include_dimensions") ? params.get("include_dimensions")->as_bool(true) : true;
        bool includeTexts = params.has("include_texts") ? params.get("include_texts")->as_bool(true) : true;
        bool excludeNotes = params.has("exclude_notes") ? params.get("exclude_notes")->as_bool(true) : true;
        bool includeFrameLike = params.has("include_large_frame") ? params.get("include_large_frame")->as_bool(false) : false;
        double dx = params.has("dx") ? params.get("dx")->as_double(0.0) : 0.0;
        double dy = params.has("dy") ? params.get("dy")->as_double(0.0) : 0.0;
        bool hasAxisX = params.has("axis_x");
        double customAxisX = hasAxisX ? params.get("axis_x")->as_double(0.0) : 0.0;
        bool hasAxisY = params.has("axis_y");
        double customAxisY = hasAxisY ? params.get("axis_y")->as_double(0.0) : 0.0;

        bool hasBbox = false;
        double fMinX = -1e18, fMinY = -1e18, fMaxX = 1e18, fMaxY = 1e18;
        if (params.has("bbox") && params.get("bbox")->type == mjson::Value::Array && params.get("bbox")->arr.size() == 4) {
            const auto& ba = params.get("bbox")->arr;
            fMinX = ba[0].as_double(-1e18); fMinY = ba[1].as_double(-1e18);
            fMaxX = ba[2].as_double(1e18);  fMaxY = ba[3].as_double(1e18);
            hasBbox = true;
        }

        ComPtr<CxCard::ICxDbObjMgr> mgr;
        if (FAILED(paperBlk->QueryInterface(__uuidof(CxCard::ICxDbObjMgr), (void**)&mgr)) || !mgr) {
            release_cards(cards);
            return make_err("Paper block does not implement ICxDbObjMgr");
        }

        struct EntItem {
            CxCard::ICxDbObject* obj = nullptr;
            CxAnn::ICxDbEntity* ent = nullptr;
            double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
            bool isDim = false;
            bool isText = false;
            bool isBlock = false;
        };
        std::vector<EntItem> items;
        int skippedCardFrame = 0, skippedNotes = 0, skippedBbox = 0;
        double skMinX = 1e18, skMinY = 1e18, skMaxX = -1e18, skMaxY = -1e18;
        ComPtr<CxAnn::IXYZ> samplePt1, samplePt2;

        LONG_PTR pos = 0;
        mgr->GetHeadPosition(&pos);
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj;
            mgr->GetNext(&pos, &obj);
            if (!obj) continue;

            // Skip CAPP card / table / cell objects
            {
                ComPtr<CxCard::ICxCappCard> isCard;
                ComPtr<CxCard::ICxCappTable> isTbl;
                ComPtr<CxCard::ICxCappCell> isCell;
                if ((SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCard), (void**)&isCard)) && isCard) ||
                    (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappTable), (void**)&isTbl)) && isTbl) ||
                    (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCell), (void**)&isCell)) && isCell)) {
                    ++skippedCardFrame;
                    continue;
                }
            }
            // Skip block ref pointing to the A4 card template block
            bool isBlockRef = false;
            {
                ComPtr<CxCard::ICxDbBlkReference> bref;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxDbBlkReference), (void**)&bref)) && bref) {
                    isBlockRef = true;
                    ComPtr<CxCard::ICxDbBlock> sub;
                    if (SUCCEEDED(bref->GetRefBlk(&sub)) && sub) {
                        ComPtr<IUnknown> u;
                        if (SUCCEEDED(sub->QueryInterface(IID_IUnknown, (void**)&u)) && u &&
                            cardRefKey != 0 && reinterpret_cast<uintptr_t>(u.p) == cardRefKey) {
                            ++skippedCardFrame;
                            continue;
                        }
                    }
                }
            }

            bool isDim = false, isText = false;
            {
                ComPtr<CxAnn::ICxDbDimension> d;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&d)) && d) isDim = true;
            }
            if (isDim && !includeDims) { ++skippedNotes; continue; }

            if (!isDim) {
                ComPtr<CxTxt::ICxDbText> t;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&t)) && t) {
                    isText = true;
                    if (!includeTexts) { ++skippedNotes; continue; }
                    if (excludeNotes) {
                        BstrGuard c; t->GetContents(&c);
                        std::string s = c.str();
                        if (s.find("技术要求") != std::string::npos ||
                            s.find("说明") != std::string::npos ||
                            s.find("注：") != std::string::npos ||
                            s.find("注:") != std::string::npos ||
                            s.size() > 45) {
                            ++skippedNotes;
                            continue;
                        }
                    }
                }
            }

            ComPtr<CxAnn::ICxDbEntity> ent;
            if (FAILED(obj->QueryInterface(__uuidof(CxAnn::ICxDbEntity), (void**)&ent)) || !ent) continue;

            double x1 = 0, y1 = 0, z1 = 0, x2 = 0, y2 = 0, z2 = 0;
            bool gotBox = false;
            ComPtr<CxAnn::IBox> box;
            if (SUCCEEDED(ent->GetBox(&box)) && box) {
                ComPtr<CxAnn::IXYZ> pMin, pMax;
                if (SUCCEEDED(box->GetMinPos(&pMin)) && pMin && SUCCEEDED(box->GetMaxPos(&pMax)) && pMax) {
                    pMin->GetXYZ(&x1, &y1, &z1);
                    pMax->GetXYZ(&x2, &y2, &z2);
                    gotBox = true;
                    if (!samplePt1) { samplePt1.p = pMin.p; samplePt1.p->AddRef(); }
                    if (!samplePt2) { samplePt2.p = pMax.p; samplePt2.p->AddRef(); }
                }
            }
            if (!gotBox) continue;

            // Skip oversized outer border geometry spanning nearly entire A4 card (>250 x 165 mm)
            if (!includeFrameLike && (x2 - x1) > 250.0 && (y2 - y1) > 165.0) {
                ++skippedCardFrame;
                continue;
            }
            if (hasBbox) {
                double cx = 0.5 * (x1 + x2), cy = 0.5 * (y1 + y2);
                if (cx < fMinX || cx > fMaxX || cy < fMinY || cy > fMaxY) {
                    ++skippedBbox;
                    continue;
                }
            }

            if (x1 < skMinX) skMinX = x1;
            if (y1 < skMinY) skMinY = y1;
            if (x2 > skMaxX) skMaxX = x2;
            if (y2 > skMaxY) skMaxY = y2;

            EntItem it;
            it.obj = obj.p; it.obj->AddRef();
            it.ent = ent.p; it.ent->AddRef();
            it.x1 = x1; it.y1 = y1; it.x2 = x2; it.y2 = y2;
            it.isDim = isDim; it.isText = isText; it.isBlock = isBlockRef;
            items.push_back(it);
        }

        auto release_items = [&]() {
            for (auto& it : items) {
                if (it.ent) it.ent->Release();
                if (it.obj) it.obj->Release();
            }
            items.clear();
        };

        if (items.empty()) {
            release_items();
            release_cards(cards);
            return make_err("No transformable sketch entities found on this card");
        }

        double midX = hasAxisX ? customAxisX : (0.5 * (skMinX + skMaxX));
        double midY = hasAxisY ? customAxisY : (0.5 * (skMinY + skMaxY));

        mjson::Value bboxJson = mjson::Value::object();
        bboxJson["min_x"] = skMinX; bboxJson["min_y"] = skMinY;
        bboxJson["max_x"] = skMaxX; bboxJson["max_y"] = skMaxY;
        bboxJson["mid_x"] = midX;   bboxJson["mid_y"] = midY;
        res["sketch_bbox"] = std::move(bboxJson);
        res["mode"] = mode;
        res["dry_run"] = dryRun;
        res["matched_entities"] = static_cast<int>(items.size());
        res["skipped_card_frame"] = skippedCardFrame;
        res["skipped_notes"] = skippedNotes;
        res["skipped_bbox"] = skippedBbox;

        if (dryRun) {
            release_items();
            release_cards(cards);
            return res;
        }

        int transformed = 0, failed = 0, fixedDimStyles = 0;

        auto finalize_entity = [&](EntItem& it) {
            if (it.isDim) {
                ComPtr<CxAnn::ICxDbDimension> dim;
                if (SUCCEEDED(it.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
                    std::string sn;
                    normalize_dim_style_if_needed(dim.p, true, false, 0.0, sn);
                    if (!sn.empty()) ++fixedDimStyles;
                }
            }
            it.ent->ClearDispData();
            long dummy = 0;
            it.obj->Update(&dummy);
            it.ent->Generate();
        };

        if (mode == "rotate_180") {
            if (!samplePt1) { release_items(); release_cards(cards); return make_err("Failed to obtain IXYZ point"); }
            samplePt1->PutXYZ(midX, midY, 0.0);
            const double kPi = 3.14159265358979323846;
            for (auto& it : items) {
                HRESULT hr = it.ent->Rotate(samplePt1.p, kPi);
                if (SUCCEEDED(hr)) {
                    finalize_entity(it);
                    ++transformed;
                } else {
                    ++failed;
                }
            }
        } else if (mode == "translate") {
            if (!samplePt1 || !samplePt2) { release_items(); release_cards(cards); return make_err("Failed to obtain IXYZ points"); }
            samplePt1->PutXYZ(0.0, 0.0, 0.0);
            samplePt2->PutXYZ(dx, dy, 0.0);
            for (auto& it : items) {
                HRESULT hr = it.ent->Move(samplePt1.p, samplePt2.p);
                if (SUCCEEDED(hr)) {
                    finalize_entity(it);
                    ++transformed;
                } else {
                    ++failed;
                }
            }
        } else if (mode == "horizontal" || mode == "vertical") {
            // Obtain a live CxAnn::IMatrix via ICxDataBase::GetOptPath -> GetMatrixOCS2WCS
            ComPtr<CxCard::ICxOptPath> optPath;
            ComPtr<CxCard::IMatrix> cardMat;
            ComPtr<CxAnn::IMatrix> mat;
            if (SUCCEEDED(draft->GetOptPath(&optPath)) && optPath && SUCCEEDED(optPath->GetMatrixOCS2WCS(&cardMat)) && cardMat) {
                cardMat->QueryInterface(__uuidof(CxAnn::IMatrix), (void**)&mat);
            }
            if (!mat || !samplePt1 || !samplePt2) {
                release_items();
                release_cards(cards);
                return make_err("Failed to acquire CAXA IMatrix / IXYZ for mirror transform");
            }

            // Build mirror matrix & self-verify its exact algebraic convention on samplePt2!
            auto build_and_verify_mirror = [&](bool horiz) -> bool {
                double testInX = horiz ? skMinX : midX;
                double testInY = horiz ? midY : skMinY;
                double expOutX = horiz ? (2.0 * midX - testInX) : midX;
                double expOutY = horiz ? midY : (2.0 * midY - testInY);

                auto check_mat = [&]() -> bool {
                    samplePt2->PutXYZ(testInX, testInY, 0.0);
                    if (FAILED(samplePt2->Trans(mat.p))) return false;
                    double ox = 0, oy = 0, oz = 0;
                    samplePt2->GetXYZ(&ox, &oy, &oz);
                    return (fabs(ox - expOutX) < 1e-3 && fabs(oy - expOutY) < 1e-3);
                };

                // Attempt 1: InitToCoordPlnMirrorMat + SetTranslate(2*mid)
                mat->Init();
                mat->InitToCoordPlnMirrorMat(0, horiz ? 1 : 0, horiz ? 0 : 1);
                mat->SetTranslate(horiz ? 2.0 * midX : 0.0, horiz ? 0.0 : 2.0 * midY, 0.0);
                mat->SetMirrorFlag(VARIANT_TRUE);
                mat->SetMirrorAngle(horiz ? 1.5707963267948966 : 0.0);
                if (check_mat()) return true;

                // Attempt 2: PutBy16 (row-vector convention: translation in row 3 -> indices 12,13)
                double mRow[16] = {
                    horiz ? -1.0 : 1.0, 0.0, 0.0, 0.0,
                    0.0, horiz ? 1.0 : -1.0, 0.0, 0.0,
                    0.0, 0.0, 1.0, 0.0,
                    horiz ? 2.0 * midX : 0.0, horiz ? 0.0 : 2.0 * midY, 0.0, 1.0
                };
                mat->Init();
                mat->PutBy16(mRow);
                mat->SetMirrorFlag(VARIANT_TRUE);
                mat->SetMirrorAngle(horiz ? 1.5707963267948966 : 0.0);
                if (check_mat()) return true;

                // Attempt 3: PutBy16 (column-vector convention: translation in col 3 -> indices 3,7)
                double mCol[16] = {
                    horiz ? -1.0 : 1.0, 0.0, 0.0, horiz ? 2.0 * midX : 0.0,
                    0.0, horiz ? 1.0 : -1.0, 0.0, horiz ? 0.0 : 2.0 * midY,
                    0.0, 0.0, 1.0, 0.0,
                    0.0, 0.0, 0.0, 1.0
                };
                mat->Init();
                mat->PutBy16(mCol);
                mat->SetMirrorFlag(VARIANT_TRUE);
                mat->SetMirrorAngle(horiz ? 1.5707963267948966 : 0.0);
                return check_mat();
            };

            bool matOk = build_and_verify_mirror(mode == "horizontal");
            res["matrix_self_verified"] = matOk;
            if (!matOk) {
                release_items();
                release_cards(cards);
                return make_err("Mirror matrix self-verification failed (unexpected IMatrix layout)");
            }

            for (auto& it : items) {
                HRESULT hr = it.ent->Trans(mat.p);
                if (SUCCEEDED(hr)) {
                    finalize_entity(it);
                    ++transformed;
                } else {
                    ++failed;
                }
            }
        } else {
            release_items();
            release_cards(cards);
            return make_err("Unknown mode: " + mode + " (use horizontal / vertical / rotate_180 / translate)");
        }

        release_items();
        if (transformed > 0) {
            target->raw->SetCardModifyFlag(1);
            draft->put_ModifyFlag(VARIANT_TRUE);
            crx_regen_active_view();
            refresh_document_view(doc.p, draft.p);
        }
        res["transformed"] = transformed;
        res["failed"] = failed;
        res["fixed_legacy_dim_styles"] = fixedDimStyles;
        release_cards(cards);
        return res;
    }

    if (method == "auto_layout_sketch") {
        // One-click sketch layout optimizer for A4/A3 CAPP sketch cards (v2.6.0):
        //   1. Normalizes all legacy 10x SelfDimStyle dimensions (33.5mm -> 3.35mm)
        //   2. Measures card frame & safe inner canvas vs actual workpiece sketch bbox
        //   3. Auto-scales to fit cleanly if overflowing (or optionally scales up if tiny)
        //   4. Auto-centers sketch inside the A4 safe drawing canvas
        //   5. Detects (and optionally nudges apart) colliding small dimension labels
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::vector<CardEntry> cards;
        if (!collect_all_cards(draft.p, cards, err)) return make_err(err);
        const CardEntry* target = nullptr;
        if (!resolve_card(cards, params, target, err)) { release_cards(cards); return make_err(err); }

        ComPtr<CxCard::ICxDbBlock> paperBlk;
        if (!get_card_paper_block(draft.p, *target, paperBlk) || !paperBlk) {
            release_cards(cards);
            return make_err("Card has no Paper Space block");
        }
        paperBlk->CheckLoaded();

        ComPtr<CxCard::ICxDbBlock> cardRefBlk;
        target->raw->GetRefBlk(&cardRefBlk);
        uintptr_t cardRefKey = 0;
        if (cardRefBlk) {
            ComPtr<IUnknown> u;
            if (SUCCEEDED(cardRefBlk->QueryInterface(IID_IUnknown, (void**)&u)) && u)
                cardRefKey = reinterpret_cast<uintptr_t>(u.p);
        }

        bool dryRun = params.has("dry_run") ? params.get("dry_run")->as_bool(false) : false;
        std::string layoutMode = params.has("layout_mode") ? params.get("layout_mode")->as_string("smart_components") : "smart_components";
        std::string detailOrder = params.has("detail_order") ? params.get("detail_order")->as_string("match_callouts") : "match_callouts";
        bool fixDims = params.has("fix_dim_styles") ? params.get("fix_dim_styles")->as_bool(true) : true;
        bool fixTexts = params.has("fix_text_heights") ? params.get("fix_text_heights")->as_bool(true) : true;
        bool rehomeStray = params.has("rehome_stray_dims") ? params.get("rehome_stray_dims")->as_bool(true) : true;
        bool autoFit = params.has("auto_fit_scale") ? params.get("auto_fit_scale")->as_bool(true) : true;
        bool scaleUpSmall = params.has("scale_up_if_small") ? params.get("scale_up_if_small")->as_bool(true) : true;
        bool autoCenter = params.has("auto_center") ? params.get("auto_center")->as_bool(true) : true;
        bool resolveOverlaps = params.has("auto_resolve_overlaps") ? params.get("auto_resolve_overlaps")->as_bool(true) : true;
        double fillRatio = params.has("fill_ratio") ? params.get("fill_ratio")->as_double(0.92) : 0.92;
        double targetDimH = params.has("target_dim_height") ? params.get("target_dim_height")->as_double(0.0) : 0.0;
        double targetTxtH = params.has("target_text_height") ? params.get("target_text_height")->as_double(3.5) : 3.5;
        double marginL = params.has("margin_left") ? params.get("margin_left")->as_double(24.5) : 24.5;
        double marginR = params.has("margin_right") ? params.get("margin_right")->as_double(5.5) : 5.5;
        double marginT = params.has("margin_top") ? params.get("margin_top")->as_double(27.0) : 27.0;
        double marginB = params.has("margin_bottom") ? params.get("margin_bottom")->as_double(18.0) : 18.0;

        ComPtr<CxCard::ICxDbObjMgr> mgr;
        if (FAILED(paperBlk->QueryInterface(__uuidof(CxCard::ICxDbObjMgr), (void**)&mgr)) || !mgr) {
            release_cards(cards);
            return make_err("Paper block does not implement ICxDbObjMgr");
        }

        struct LayItem {
            CxCard::ICxDbObject* obj = nullptr;
            CxAnn::ICxDbEntity* ent = nullptr;
            ULONG_PTR pid = 0;
            bool isDim = false;
            bool isText = false;
            bool isRough = false;
            bool isLinearDim = false;
            bool isHorizDim = false;
            bool isVertDim = false;
            bool isStrayDim = false;
            bool isStandaloneNote = false;
            double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
            double locX = 0, locY = 0;
            double ancLx = 0, ancLy = 0, ancRx = 0, ancRy = 0;
            double cleanHeight = 3.5;
            std::string label;
        };
        std::vector<LayItem> items;
        bool hasFrameBox = false;
        double frMinX = 0, frMinY = 0, frMaxX = 0, frMaxY = 0;
        int legacyDimCandidates = 0, fixedDimStyles = 0;
        int abnormalTextCandidates = 0, fixedTextHeights = 0;
        ComPtr<CxAnn::IXYZ> samplePt1, samplePt2;

        auto refresh_item_box = [](LayItem& it) {
            ComPtr<CxAnn::IBox> nbox;
            if (SUCCEEDED(it.ent->GetBox(&nbox)) && nbox) {
                ComPtr<CxAnn::IXYZ> nm1, nm2;
                if (SUCCEEDED(nbox->GetMinPos(&nm1)) && nm1 && SUCCEEDED(nbox->GetMaxPos(&nm2)) && nm2) {
                    double z1 = 0, z2 = 0;
                    nm1->GetXYZ(&it.x1, &it.y1, &z1);
                    nm2->GetXYZ(&it.x2, &it.y2, &z2);
                }
            }
        };

        auto is_note_sentence = [](const std::string& s) -> bool {
            if (s.size() >= 24) {
                // Skip stacked tolerance formulas
                if (s.find("\\D\\H") == std::string::npos && s.find("%c") == std::string::npos) return true;
            }
            static const char* kNoteKws[] = {
                "\xe6\xb3\xa8\xe6\x84\x8f", // 注意
                "\xe8\xaf\xb4\xe6\x98\x8e", // 说明
                "\xe6\x8a\x80\xe6\x9c\xaf\xe8\xa6\x81\xe6\xb1\x82", // 技术要求
                "\xe6\x9c\xaa\xe6\xb3\xa8", // 未注
                "\xe5\x85\xb6\xe4\xbd\x99", // 其余
                "\xe9\xaa\x8c\xe8\xaf\x81", // 验证
                "\xe8\xae\xbe\xe5\xa4\x87\xe5\x8f\x98\xe5\x8c\x96", // 设备变化
            };
            for (const char* kw : kNoteKws) {
                if (s.find(kw) != std::string::npos) return true;
            }
            return false;
        };

        LONG_PTR pos = 0;
        mgr->GetHeadPosition(&pos);
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj;
            mgr->GetNext(&pos, &obj);
            if (!obj) continue;

            // Detect A4/A3 card template frame box and exclude from sketch items
            bool isFrameObj = false;
            {
                ComPtr<CxCard::ICxCappCard> isCard;
                ComPtr<CxCard::ICxCappTable> isTbl;
                ComPtr<CxCard::ICxCappCell> isCell;
                if ((SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCard), (void**)&isCard)) && isCard) ||
                    (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappTable), (void**)&isTbl)) && isTbl) ||
                    (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCell), (void**)&isCell)) && isCell)) {
                    isFrameObj = true;
                }
            }
            if (!isFrameObj) {
                ComPtr<CxCard::ICxDbBlkReference> bref;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxDbBlkReference), (void**)&bref)) && bref) {
                    ComPtr<CxCard::ICxDbBlock> sub;
                    if (SUCCEEDED(bref->GetRefBlk(&sub)) && sub) {
                        ComPtr<IUnknown> u;
                        if (SUCCEEDED(sub->QueryInterface(IID_IUnknown, (void**)&u)) && u &&
                            cardRefKey != 0 && reinterpret_cast<uintptr_t>(u.p) == cardRefKey) {
                            isFrameObj = true;
                        }
                    }
                }
            }

            ComPtr<CxAnn::ICxDbEntity> ent;
            if (FAILED(obj->QueryInterface(__uuidof(CxAnn::ICxDbEntity), (void**)&ent)) || !ent) continue;

            double x1 = 0, y1 = 0, z1 = 0, x2 = 0, y2 = 0, z2 = 0;
            bool gotBox = false;
            ComPtr<CxAnn::IBox> box;
            if (SUCCEEDED(ent->GetBox(&box)) && box) {
                ComPtr<CxAnn::IXYZ> pMin, pMax;
                if (SUCCEEDED(box->GetMinPos(&pMin)) && pMin && SUCCEEDED(box->GetMaxPos(&pMax)) && pMax) {
                    pMin->GetXYZ(&x1, &y1, &z1);
                    pMax->GetXYZ(&x2, &y2, &z2);
                    gotBox = true;
                    if (!samplePt1) { samplePt1.p = pMin.p; samplePt1.p->AddRef(); }
                    if (!samplePt2) { samplePt2.p = pMax.p; samplePt2.p->AddRef(); }
                }
            }
            if (!gotBox) continue;

            if (isFrameObj || ((x2 - x1) > 250.0 && (y2 - y1) > 165.0) || ((x2 - x1) > 165.0 && (y2 - y1) > 250.0)) {
                if (!hasFrameBox || ((x2 - x1) * (y2 - y1) > (frMaxX - frMinX) * (frMaxY - frMinY))) {
                    frMinX = x1; frMinY = y1; frMaxX = x2; frMaxY = y2;
                    hasFrameBox = true;
                }
                continue;
            }

            ULONG_PTR pid = 0; obj->GetPID(&pid);
            LayItem it;
            it.obj = obj.p; it.obj->AddRef();
            it.ent = ent.p; it.ent->AddRef();
            it.pid = pid;
            it.x1 = x1; it.y1 = y1; it.x2 = x2; it.y2 = y2;

            // Check Dimension
            {
                ComPtr<CxAnn::ICxDbDimension> dim;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
                    it.isDim = true;
                    BstrGuard bv, tx;
                    dim->get_BaseValue(&bv); dim->get_Text(&tx);
                    it.label = tx.str().empty() ? bv.str() : tx.str();

                    ComPtr<CxAnn::IXYZ> lp;
                    double lz = 0;
                    if (SUCCEEDED(dim->get_LocPt(&lp)) && lp) lp->GetXYZ(&it.locX, &it.locY, &lz);

                    // Query linear anchor endpoints (IntLPt, IntRPt) and line angle
                    ComPtr<CxAnn::ICxDbDimLinearBase> lin;
                    if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase), (void**)&lin)) && lin) {
                        ComPtr<CxAnn::IXYZ> pL, pR;
                        double zL = 0, zR = 0, ang = 0;
                        if (SUCCEEDED(lin->get_IntLPt(&pL)) && pL && SUCCEEDED(lin->get_IntRPt(&pR)) && pR) {
                            pL->GetXYZ(&it.ancLx, &it.ancLy, &zL);
                            pR->GetXYZ(&it.ancRx, &it.ancRy, &zR);
                            lin->get_DimLnAngle(&ang);
                            if (fabs(it.ancLx) < 1e5 && fabs(it.ancRx) < 1e5) {
                                it.isLinearDim = true;
                                if (fabs(sin(ang)) < 0.25) it.isHorizDim = true;
                                else if (fabs(cos(ang)) < 0.25) it.isVertDim = true;
                            }
                        }
                    }

                    ComPtr<CxAnn::ICxDimStyle> ss, rs;
                    dim->get_SelfDimStyle(&ss); dim->get_RefDimStyle(&rs);
                    if (ss && rs) {
                        double sh = 0, rh = 0, sa = 0, ra = 0;
                        ss->GetTxtHeight(&sh, 0); rs->GetTxtHeight(&rh, 0);
                        ss->GetArrowSize(&sa); rs->GetArrowSize(&ra);
                        double stdH = (targetDimH > 0.5) ? targetDimH : ((rh >= 2.0 && rh <= 5.5) ? rh : 3.35);
                        it.cleanHeight = (sh >= 1.6 && sh <= 5.5) ? sh : stdH;
                        bool abnormalDim = (rh > 0.5 && rh <= 6.0 &&
                            (sh > rh * 1.65 || sh > 6.5 || sh < 1.3 ||
                             (ra > 0.3 && (sa > ra * 1.8 || sa < ra * 0.4)))) || (targetDimH > 0.5 && fabs(sh - targetDimH) > 0.4);
                        if (abnormalDim) {
                            ++legacyDimCandidates;
                            if (fixDims && !dryRun) {
                                std::string sn;
                                normalize_dim_style_if_needed(dim.p, true, (targetDimH > 0.5), targetDimH, sn);
                                if (!sn.empty()) {
                                    ++fixedDimStyles;
                                    it.ent->ClearDispData();
                                    long dummy = 0; it.obj->Update(&dummy);
                                    it.ent->Generate();
                                    refresh_item_box(it);
                                }
                            }
                        }
                    }
                }
            }

            // Check Standalone Text
            if (!it.isDim) {
                ComPtr<CxTxt::ICxDbText> txt;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&txt)) && txt) {
                    it.isText = true;
                    BstrGuard cont;
                    txt->GetContents(&cont);
                    it.label = cont.str();
                    double th = 0;
                    txt->GetTextHeight(&th);
                    it.isStandaloneNote = is_note_sentence(it.label);
                    double stdH = (targetTxtH > 0.5 && targetTxtH <= 8.0) ? targetTxtH : 3.5;
                    it.cleanHeight = (th >= 2.0 && th <= 5.5) ? th : stdH;
                    if (th > 6.0 || th < 1.7) {
                        ++abnormalTextCandidates;
                        if (fixTexts && !dryRun) {
                            txt->SetTextHeight(stdH);
                            if (it.isStandaloneNote) {
                                double aw = 0;
                                txt->GetAreaWidth(&aw);
                                if (aw < 45.0 || aw > 130.0) txt->SetAreaWidth(78.0);
                            }
                            it.ent->ClearDispData();
                            long dummy = 0; it.obj->Update(&dummy);
                            it.ent->Generate();
                            refresh_item_box(it);
                            ++fixedTextHeights;
                        }
                    }
                }
            }

            // Check Roughness (e.g. standalone GB/T 131 general roughness Ra 3.2)
            if (!it.isDim && !it.isText) {
                ComPtr<CxAnn::ICxDbDimRough> rough;
                if (SUCCEEDED(obj->QueryInterface(__uuidof(CxAnn::ICxDbDimRough), (void**)&rough)) && rough) {
                    it.isRough = true;
                }
            }

            items.push_back(std::move(it));
        }

        auto release_lay = [&]() {
            for (auto& it : items) {
                if (it.ent) it.ent->Release();
                if (it.obj) it.obj->Release();
            }
            items.clear();
        };

        if (items.empty()) {
            release_lay();
            release_cards(cards);
            return make_err("No sketch entities found on this card");
        }

        // Compute safe canvas bbox
        double safeMinX, safeMinY, safeMaxX, safeMaxY;
        if (params.has("target_bbox") && params.get("target_bbox")->type == mjson::Value::Array && params.get("target_bbox")->arr.size() == 4) {
            const auto& tb = params.get("target_bbox")->arr;
            safeMinX = tb[0].as_double(-122.0); safeMinY = tb[1].as_double(-82.0);
            safeMaxX = tb[2].as_double(142.0);  safeMaxY = tb[3].as_double(74.0);
        } else if (hasFrameBox) {
            safeMinX = frMinX + marginL;
            safeMaxX = frMaxX - marginR;
            safeMinY = frMinY + marginB;
            safeMaxY = frMaxY - marginT;
        } else {
            safeMinX = -122.0; safeMinY = -82.0; safeMaxX = 142.0; safeMaxY = 74.0;
        }
        double safeW = (std::max)(20.0, safeMaxX - safeMinX);
        double safeH = (std::max)(20.0, safeMaxY - safeMinY);
        double safeMidX = 0.5 * (safeMinX + safeMaxX);
        double safeMidY = 0.5 * (safeMinY + safeMaxY);

        // Compute union sketch bbox BEFORE layout
        double skMinX = 1e18, skMinY = 1e18, skMaxX = -1e18, skMaxY = -1e18;
        for (const auto& it : items) {
            if (it.x1 < skMinX) skMinX = it.x1;
            if (it.y1 < skMinY) skMinY = it.y1;
            if (it.x2 > skMaxX) skMaxX = it.x2;
            if (it.y2 > skMaxY) skMaxY = it.y2;
        }
        bool overflowsBefore = (skMinX < safeMinX - 1.0 || skMaxX > safeMaxX + 1.0 || skMinY < safeMinY - 1.0 || skMaxY > safeMaxY + 1.0);

        bool didModify = (fixedDimStyles > 0 || fixedTextHeights > 0);
        double overallScale = 1.0, overallShiftX = 0.0, overallShiftY = 0.0;
        mjson::Value rehomedArr = mjson::Value::array();
        mjson::Value compReportArr = mjson::Value::array();

        auto mkBox = [](double a, double b, double c, double d) {
            mjson::Value v = mjson::Value::object();
            v["min_x"] = a; v["min_y"] = b; v["max_x"] = c; v["max_y"] = d;
            v["width"] = c - a; v["height"] = d - b;
            return v;
        };

        auto restore_clean_typography = [&](const std::vector<size_t>& idxs, double appliedS) {
            for (size_t idx : idxs) {
                auto& it = items[idx];
                if (it.isDim) {
                    ComPtr<CxAnn::ICxDbDimension> dim;
                    if (SUCCEEDED(it.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
                        ComPtr<CxAnn::ICxDimStyle> ss;
                        double curH = 0, curSc = 1.0;
                        if (SUCCEEDED(dim->get_SelfDimStyle(&ss)) && ss) {
                            ss->GetTxtHeight(&curH, 0);
                            ss->GetScale(&curSc);
                        }
                        double effH = curH * (curSc > 0.05 ? curSc : 1.0);
                        // Only re-normalize if post-scale effective text height is genuinely unreadable (<2.0 or >5.5)
                        if (effH < 2.0 || effH > 5.5 || targetDimH > 0.5) {
                            std::string sn;
                            normalize_dim_style_if_needed(dim.p, true, (targetDimH > 0.5), targetDimH, sn);
                            it.ent->ClearDispData();
                            long dummy = 0; it.obj->Update(&dummy);
                            it.ent->Generate();
                            refresh_item_box(it);
                        }
                    }
                } else if (it.isText) {
                    ComPtr<CxTxt::ICxDbText> txt;
                    if (SUCCEEDED(it.obj->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&txt)) && txt) {
                        double curH = 0;
                        txt->GetTextHeight(&curH);
                        // Keep text inside scaled views proportional (never force oversized 3.5mm into a 0.78x shrunk detail circle!)
                        double wantH = (std::max)(2.4, (std::min)(4.5, it.cleanHeight * appliedS));
                        if (fabs(curH - wantH) > 0.35 || curH < 2.0 || curH > 5.5) {
                            txt->SetTextHeight(wantH);
                            it.ent->ClearDispData();
                            long dummy = 0; it.obj->Update(&dummy);
                            it.ent->Generate();
                            refresh_item_box(it);
                        }
                    }
                }
            }
        };

        if (layoutMode == "whole_sketch") {
            double skW = (std::max)(1.0, skMaxX - skMinX);
            double skH = (std::max)(1.0, skMaxY - skMinY);
            double skMidX = 0.5 * (skMinX + skMaxX);
            double skMidY = 0.5 * (skMinY + skMaxY);
            if (autoFit) {
                double fitS = (std::min)((safeW * fillRatio) / skW, (safeH * fillRatio) / skH);
                if (fitS < 0.98) overallScale = (std::max)(0.55, fitS);
                else if (scaleUpSmall && fitS > 1.15) overallScale = (std::min)(1.35, fitS);
            }
            overallShiftX = autoCenter ? (safeMidX - skMidX) : 0.0;
            overallShiftY = autoCenter ? (safeMidY - skMidY) : 0.0;
            if (fabs(overallShiftX) < 1.0 && fabs(overallShiftY) < 1.0) { overallShiftX = 0.0; overallShiftY = 0.0; }

            if (!dryRun && samplePt1 && samplePt2) {
                bool didTransform = false;
                if (fabs(overallScale - 1.0) > 0.01) {
                    samplePt1->PutXYZ(skMidX, skMidY, 0.0);
                    for (auto& it : items) {
                        if (SUCCEEDED(it.ent->Scale(samplePt1.p, overallScale))) {
                            it.ent->ClearDispData(); long dummy = 0; it.obj->Update(&dummy); it.ent->Generate();
                            didModify = true; didTransform = true;
                        }
                    }
                }
                if (fabs(overallShiftX) >= 1.0 || fabs(overallShiftY) >= 1.0) {
                    samplePt1->PutXYZ(0.0, 0.0, 0.0);
                    samplePt2->PutXYZ(overallShiftX, overallShiftY, 0.0);
                    for (auto& it : items) {
                        if (SUCCEEDED(it.ent->Move(samplePt1.p, samplePt2.p))) {
                            it.ent->ClearDispData(); long dummy = 0; it.obj->Update(&dummy); it.ent->Generate();
                            didModify = true; didTransform = true;
                        }
                    }
                }
                if (didTransform) {
                    std::vector<size_t> allIdx(items.size());
                    for (size_t i = 0; i < items.size(); ++i) { allIdx[i] = i; refresh_item_box(items[i]); }
                    if (fabs(overallScale - 1.0) > 0.01) restore_clean_typography(allIdx, overallScale);
                }
            }
        } else {
            // =========================================================================
            // SMART COMPONENT-AWARE AUTO-LAYOUT ENGINE (部件聚类 + 外飘尺寸归位 + 分区重排)
            // =========================================================================
            // 1. Flag stray dragged-out linear dimensions (anchor is near geometry, LocPt dragged far away!)
            for (auto& it : items) {
                if (!it.isLinearDim) continue;
                double aMinX = (std::min)(it.ancLx, it.ancRx), aMaxX = (std::max)(it.ancLx, it.ancRx);
                double aMinY = (std::min)(it.ancLy, it.ancRy), aMaxY = (std::max)(it.ancLy, it.ancRy);
                double aMidX = 0.5 * (it.ancLx + it.ancRx), aMidY = 0.5 * (it.ancLy + it.ancRy);
                bool ancInsideSafe = (aMidX >= safeMinX - 10.0 && aMidX <= safeMaxX + 10.0 &&
                                      aMidY >= safeMinY - 10.0 && aMidY <= safeMaxY + 10.0);
                bool locOutsideSafe = (it.locX < safeMinX - 1.0 || it.locX > safeMaxX + 1.0 ||
                                       it.locY < safeMinY - 1.0 || it.locY > safeMaxY + 1.0);
                bool draggedFar = false;
                if (it.isHorizDim) {
                    if (it.locX < aMinX - 20.0 || it.locX > aMaxX + 20.0 ||
                        it.locY < aMinY - 48.0 || it.locY > aMaxY + 48.0) {
                        draggedFar = true;
                    }
                } else if (it.isVertDim) {
                    if (it.locY < aMinY - 45.0 || it.locY > aMaxY + 45.0 ||
                        it.locX < aMinX - 48.0 || it.locX > aMaxX + 48.0) {
                        draggedFar = true;
                    }
                }
                if (draggedFar || (ancInsideSafe && locOutsideSafe)) {
                    it.isStrayDim = true;
                }
            }

            // 2. Pass 1: Pure geometry spatial clustering (union-find with tight 3.5mm proximity)
            std::vector<size_t> geoIdxs;
            for (size_t i = 0; i < items.size(); ++i) {
                if (!items[i].isDim && !items[i].isText) geoIdxs.push_back(i);
            }
            const size_t nGeo = geoIdxs.size();
            std::vector<size_t> parent(nGeo);
            for (size_t i = 0; i < nGeo; ++i) parent[i] = i;
            auto uf_find = [&](size_t x) {
                while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
                return x;
            };
            auto uf_union = [&](size_t a, size_t b) {
                a = uf_find(a); b = uf_find(b);
                if (a != b) parent[a] = b;
            };
            const double kGeoGap = 3.5;
            for (size_t a = 0; a < nGeo; ++a) {
                const auto& ia = items[geoIdxs[a]];
                for (size_t b = a + 1; b < nGeo; ++b) {
                    const auto& ib = items[geoIdxs[b]];
                    if (ia.x1 - kGeoGap <= ib.x2 && ia.x2 + kGeoGap >= ib.x1 &&
                        ia.y1 - kGeoGap <= ib.y2 && ia.y2 + kGeoGap >= ib.y1) {
                        uf_union(a, b);
                    }
                }
            }

            struct CompGroup {
                std::string role; // "main_view", "detail_view", "note_block"
                std::string label;
                std::vector<size_t> itemIdxs;
                std::vector<size_t> geoOnlyIdxs;
                double gx1 = 1e18, gy1 = 1e18, gx2 = -1e18, gy2 = -1e18;
                double x1 = 1e18, y1 = 1e18, x2 = -1e18, y2 = -1e18;
                double beforeX1 = 0, beforeY1 = 0, beforeX2 = 0, beforeY2 = 0;
                double appliedScale = 1.0, shiftX = 0.0, shiftY = 0.0;
                void recompute_full_bbox(const std::vector<LayItem>& all) {
                    x1 = 1e18; y1 = 1e18; x2 = -1e18; y2 = -1e18;
                    for (size_t id : itemIdxs) {
                        if (all[id].x1 < x1) x1 = all[id].x1;
                        if (all[id].y1 < y1) y1 = all[id].y1;
                        if (all[id].x2 > x2) x2 = all[id].x2;
                        if (all[id].y2 > y2) y2 = all[id].y2;
                    }
                }
                void recompute_geo_bbox(const std::vector<LayItem>& all) {
                    gx1 = 1e18; gy1 = 1e18; gx2 = -1e18; gy2 = -1e18;
                    for (size_t id : geoOnlyIdxs) {
                        if (all[id].x1 < gx1) gx1 = all[id].x1;
                        if (all[id].y1 < gy1) gy1 = all[id].y1;
                        if (all[id].x2 > gx2) gx2 = all[id].x2;
                        if (all[id].y2 > gy2) gy2 = all[id].y2;
                    }
                }
            };

            std::map<size_t, CompGroup> rawGeoGroups;
            for (size_t i = 0; i < nGeo; ++i) {
                size_t root = uf_find(i);
                auto& g = rawGeoGroups[root];
                g.geoOnlyIdxs.push_back(geoIdxs[i]);
                g.itemIdxs.push_back(geoIdxs[i]);
            }
            std::vector<CompGroup> geoGroups;
            for (auto& kv : rawGeoGroups) {
                kv.second.recompute_geo_bbox(items);
                geoGroups.push_back(std::move(kv.second));
            }

            // Merge tiny micro-fragments (e.g., 1-4 stroke divider bar under "A / 10:1") into nearest real view
            auto box_dist = [](double ax1, double ay1, double ax2, double ay2,
                               double bx1, double by1, double bx2, double by2) -> double {
                double dx = 0.0;
                if (ax2 < bx1) dx = bx1 - ax2;
                else if (bx2 < ax1) dx = ax1 - bx2;
                double dy = 0.0;
                if (ay2 < by1) dy = by1 - ay2;
                else if (by2 < ay1) dy = ay1 - by2;
                return sqrt(dx * dx + dy * dy);
            };

            std::vector<CompGroup> views;
            std::vector<CompGroup> fragments;
            for (auto& g : geoGroups) {
                double gw = g.gx2 - g.gx1, gh = g.gy2 - g.gy1;
                if (g.geoOnlyIdxs.size() <= 4 && gw < 24.0 && gh < 24.0) {
                    fragments.push_back(std::move(g));
                } else {
                    views.push_back(std::move(g));
                }
            }
            if (views.empty()) {
                views = std::move(fragments);
                fragments.clear();
            } else {
                for (auto& fr : fragments) {
                    size_t bestV = 0;
                    double bestD = 1e18;
                    for (size_t v = 0; v < views.size(); ++v) {
                        double d = box_dist(fr.gx1, fr.gy1, fr.gx2, fr.gy2,
                                            views[v].gx1, views[v].gy1, views[v].gx2, views[v].gy2);
                        if (d < bestD) { bestD = d; bestV = v; }
                    }
                    if (bestD < 32.0) {
                        for (size_t id : fr.geoOnlyIdxs) {
                            // Keep micro-fragments (e.g. "A / 10:1" divider bar) in itemIdxs so they move
                            // with the view, but NOT in geoOnlyIdxs so they never falsely attract MainView dims!
                            views[bestV].itemIdxs.push_back(id);
                        }
                    } else {
                        views.push_back(std::move(fr));
                    }
                }
            }

            // Identify main_view (largest geometry extent/count) vs detail_view(s)
            size_t mainViewIdx = 0;
            double bestScore = -1.0;
            for (size_t v = 0; v < views.size(); ++v) {
                double gw = views[v].gx2 - views[v].gx1;
                double gh = views[v].gy2 - views[v].gy1;
                double sc = gw * 2.0 + gh + static_cast<double>(views[v].geoOnlyIdxs.size()) * 1.5;
                if (sc > bestScore) { bestScore = sc; mainViewIdx = v; }
            }
            for (size_t v = 0; v < views.size(); ++v) {
                views[v].role = (v == mainViewIdx) ? "main_view" : "detail_view";
                views[v].label = (v == mainViewIdx) ? "MainView" : ("Detail_" + std::to_string(v));
            }

            // 3. Pass 2: Attach dimensions & texts to owning view, peeling off standalone note blocks
            std::vector<CompGroup> noteBlocks;
            auto point_dist_to_view = [&](size_t v, double px, double py) -> double {
                double bestD = 1e18;
                for (size_t gid : views[v].geoOnlyIdxs) {
                    double d = box_dist(px, py, px, py,
                                        items[gid].x1, items[gid].y1, items[gid].x2, items[gid].y2);
                    if (d < bestD) bestD = d;
                }
                return bestD;
            };
            auto box_dist_to_view = [&](size_t v, double bx1, double by1, double bx2, double by2) -> double {
                double bestD = 1e18;
                for (size_t gid : views[v].geoOnlyIdxs) {
                    double d = box_dist(bx1, by1, bx2, by2,
                                        items[gid].x1, items[gid].y1, items[gid].x2, items[gid].y2);
                    if (d < bestD) bestD = d;
                }
                return bestD;
            };
            auto nearest_view_to_point = [&](double px, double py, double* outDist = nullptr) -> size_t {
                size_t bestV = mainViewIdx;
                double bestD = 1e18;
                for (size_t v = 0; v < views.size(); ++v) {
                    double d = point_dist_to_view(v, px, py);
                    if (d < bestD) { bestD = d; bestV = v; }
                }
                if (outDist) *outDist = bestD;
                return bestV;
            };

            for (size_t i = 0; i < items.size(); ++i) {
                const auto& it = items[i];
                if (!it.isDim && !it.isText) continue;
                if (it.isText && it.isStandaloneNote) {
                    CompGroup ng;
                    ng.role = "note_block";
                    ng.label = it.label.substr(0, (std::min)(it.label.size(), static_cast<size_t>(36)));
                    ng.itemIdxs.push_back(i);
                    ng.recompute_full_bbox(items);
                    noteBlocks.push_back(std::move(ng));
                    continue;
                }
                if (it.isDim) {
                    if (it.isLinearDim) {
                        double spanX = fabs(it.ancRx - it.ancLx);
                        if (spanX > 65.0) {
                            views[mainViewIdx].itemIdxs.push_back(i);
                        } else {
                            // A linear dim belongs to a detail_view ONLY if BOTH of its measurement anchors
                            // actually touch/sit inside that detail circle's core geometry (<= 6.5mm)!
                            // Prevents MainView lower dims like (58.7±0.1) & 0.3余量 from getting pulled into Detail_A.
                            size_t bestV = mainViewIdx;
                            double bestD = 1e18;
                            for (size_t v = 0; v < views.size(); ++v) {
                                if (v == mainViewIdx) continue;
                                double dL = point_dist_to_view(v, it.ancLx, it.ancLy);
                                double dR = point_dist_to_view(v, it.ancRx, it.ancRy);
                                double dBoth = (std::max)(dL, dR);
                                if (dBoth <= 6.5 && dBoth < bestD) {
                                    bestD = dBoth;
                                    bestV = v;
                                }
                            }
                            views[bestV].itemIdxs.push_back(i);
                        }
                    } else {
                        // Radial/angular dims belong to a detail_view only if their bbox touches/lies near its core geometry
                        size_t bestV = mainViewIdx;
                        double bestD = 1e18;
                        for (size_t v = 0; v < views.size(); ++v) {
                            if (v == mainViewIdx) continue;
                            double d = box_dist_to_view(v, it.x1, it.y1, it.x2, it.y2);
                            if (d <= 6.0 && d < bestD) {
                                bestD = d;
                                bestV = v;
                            }
                        }
                        views[bestV].itemIdxs.push_back(i);
                    }
                    continue;
                }
                // Non-note short text (journal numbers 1..7, A, B, 10:1, 132.3, φ126.38, etc.)
                double cx = 0.5 * (it.x1 + it.x2), cy = 0.5 * (it.y1 + it.y2);
                size_t v = nearest_view_to_point(cx, cy);
                views[v].itemIdxs.push_back(i);
                // Name detail views nicely from single-letter labels like "A", "B"
                if (views[v].role == "detail_view" && (it.label == "A" || it.label == "B" || it.label == "C" || it.label == "D")) {
                    views[v].label = "Detail_" + it.label;
                }
            }

            // Record initial bbox before any repositioning
            for (auto& v : views) {
                v.recompute_full_bbox(items);
                v.beforeX1 = v.x1; v.beforeY1 = v.y1; v.beforeX2 = v.x2; v.beforeY2 = v.y2;
            }
            for (auto& nb : noteBlocks) {
                nb.recompute_full_bbox(items);
                nb.beforeX1 = nb.x1; nb.beforeY1 = nb.y1; nb.beforeX2 = nb.x2; nb.beforeY2 = nb.y2;
            }

            // 4. Rehome stray dragged-out linear dimensions onto clean stepped rails BEFORE zone sizing!
            if (rehomeStray && samplePt1) {
                for (size_t v = 0; v < views.size(); ++v) {
                    std::vector<size_t> strayHoriz, strayVert;
                    std::vector<double> existingHorizY;
                    for (size_t id : views[v].itemIdxs) {
                        const auto& it = items[id];
                        if (it.isText && it.y1 < views[v].gy1) {
                            existingHorizY.push_back(it.y1);
                            continue;
                        }
                        if (!it.isLinearDim) continue;
                        if (it.isStrayDim) {
                            if (it.isHorizDim) strayHoriz.push_back(id);
                            else if (it.isVertDim) strayVert.push_back(id);
                        } else if (it.isHorizDim) {
                            existingHorizY.push_back(it.locY);
                        }
                    }
                    // Sort horizontal stray dims by anchor span ascending (shorter closer to part, longest outermost)
                    std::sort(strayHoriz.begin(), strayHoriz.end(), [&](size_t a, size_t b) {
                        return fabs(items[a].ancRx - items[a].ancLx) < fabs(items[b].ancRx - items[b].ancLx);
                    });

                    double lowestInBoundsY = views[v].gy1 - 5.0;
                    for (double ey : existingHorizY) {
                        if (ey < lowestInBoundsY) lowestInBoundsY = ey;
                    }
                    // Stepped horizontal rails (8.0mm pitch) below existing in-bounds dims/notes
                    // Gives crisp white air between stacked long dimensions even if view scales ~0.85x!
                    double nextRailY = lowestInBoundsY - 8.0;
                    for (size_t id : strayHoriz) {
                        auto& it = items[id];
                        double newX = 0.5 * (it.ancLx + it.ancRx);
                        double newY = nextRailY;
                        nextRailY = newY - 8.0;

                        mjson::Value rh = mjson::Value::object();
                        rh["pid"] = static_cast<unsigned long long>(it.pid);
                        rh["label"] = it.label;
                        rh["old_x"] = it.locX; rh["old_y"] = it.locY;
                        rh["new_x"] = newX;    rh["new_y"] = newY;
                        rehomedArr.push_back(std::move(rh));

                        if (!dryRun) {
                            ComPtr<CxAnn::ICxDbDimension> dim;
                            ComPtr<CxAnn::ICxDbDimLinearBase> lin;
                            if (SUCCEEDED(it.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim &&
                                SUCCEEDED(it.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase), (void**)&lin)) && lin) {
                                samplePt1->PutXYZ(newX, newY, 0.0);
                                dim->put_LocPt(samplePt1.p);
                                dim->put_TxtLocPt(samplePt1.p);
                                lin->put_DragTxtLoc(0);
                                lin->put_TxtLocPara(0.5);
                                dim->put_HasTextLeadLn(VARIANT_FALSE);
                                it.ent->ClearDispData();
                                long dummy = 0; it.obj->Update(&dummy);
                                it.ent->Generate();
                                it.locX = newX; it.locY = newY;
                                it.isStrayDim = false;
                                refresh_item_box(it);
                                didModify = true;
                            }
                        }
                    }

                    // Rehome stray vertical dims
                    double rightMostX = views[v].gx2 + 12.0;
                    for (size_t id : strayVert) {
                        auto& it = items[id];
                        double newX = rightMostX;
                        double newY = 0.5 * (it.ancLy + it.ancRy);
                        rightMostX += 8.0;
                        mjson::Value rh = mjson::Value::object();
                        rh["pid"] = static_cast<unsigned long long>(it.pid);
                        rh["label"] = it.label;
                        rh["old_x"] = it.locX; rh["old_y"] = it.locY;
                        rh["new_x"] = newX;    rh["new_y"] = newY;
                        rehomedArr.push_back(std::move(rh));
                        if (!dryRun) {
                            ComPtr<CxAnn::ICxDbDimension> dim;
                            ComPtr<CxAnn::ICxDbDimLinearBase> lin;
                            if (SUCCEEDED(it.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim &&
                                SUCCEEDED(it.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase), (void**)&lin)) && lin) {
                                samplePt1->PutXYZ(newX, newY, 0.0);
                                dim->put_LocPt(samplePt1.p);
                                dim->put_TxtLocPt(samplePt1.p);
                                lin->put_DragTxtLoc(0);
                                lin->put_TxtLocPara(0.5);
                                dim->put_HasTextLeadLn(VARIANT_FALSE);
                                it.ent->ClearDispData();
                                long dummy = 0; it.obj->Update(&dummy);
                                it.ent->Generate();
                                it.locX = newX; it.locY = newY;
                                it.isStrayDim = false;
                                refresh_item_box(it);
                                didModify = true;
                            }
                        }
                    }
                    views[v].recompute_full_bbox(items);
                }
            }

            // Helper: scale & move one CompGroup safely (PRESERVES dim LocPt/TxtLocPt across Scale!)
            auto transform_group = [&](CompGroup& grp, double scale, double dx, double dy) {
                grp.appliedScale = scale;
                grp.shiftX = dx;
                grp.shiftY = dy;
                if (dryRun || !samplePt1 || !samplePt2) return;
                double cx = 0.5 * (grp.x1 + grp.x2), cy = 0.5 * (grp.y1 + grp.y2);
                bool didS = false, didM = false;
                if (fabs(scale - 1.0) > 0.015) {
                    struct DimSnap {
                        size_t id;
                        double lx, ly, tx, ty;
                        bool hasLoc, hasTxt;
                        long dragFlag;
                        bool hasDrag;
                    };
                    std::vector<DimSnap> snaps;
                    for (size_t id : grp.itemIdxs) {
                        if (!items[id].isDim) continue;
                        DimSnap ds{id, 0, 0, 0, 0, false, false, 0, false};
                        ComPtr<CxAnn::ICxDbDimension> dim;
                        if (SUCCEEDED(items[id].obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
                            ComPtr<CxAnn::IXYZ> lp, tp;
                            double z = 0;
                            if (SUCCEEDED(dim->get_LocPt(&lp)) && lp) { lp->GetXYZ(&ds.lx, &ds.ly, &z); ds.hasLoc = true; }
                            if (SUCCEEDED(dim->get_TxtLocPt(&tp)) && tp) { tp->GetXYZ(&ds.tx, &ds.ty, &z); ds.hasTxt = true; }
                            ComPtr<CxAnn::ICxDbDimLinearBase> lin;
                            if (SUCCEEDED(items[id].obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase), (void**)&lin)) && lin) {
                                if (SUCCEEDED(lin->get_DragTxtLoc(&ds.dragFlag))) ds.hasDrag = true;
                            }
                            snaps.push_back(ds);
                        }
                    }
                    samplePt1->PutXYZ(cx, cy, 0.0);
                    for (size_t id : grp.itemIdxs) {
                        if (SUCCEEDED(items[id].ent->Scale(samplePt1.p, scale))) {
                            items[id].ent->ClearDispData();
                            long dummy = 0; items[id].obj->Update(&dummy);
                            items[id].ent->Generate();
                            didS = true; didModify = true;
                        }
                    }
                    // Restore exact scaled LocPt/TxtLocPt so CAXA never collapses vertical dims into part geometry!
                    for (const auto& ds : snaps) {
                        ComPtr<CxAnn::ICxDbDimension> dim;
                        if (SUCCEEDED(items[ds.id].obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
                            if (ds.hasLoc) {
                                double nlx = cx + (ds.lx - cx) * scale;
                                double nly = cy + (ds.ly - cy) * scale;
                                samplePt1->PutXYZ(nlx, nly, 0.0);
                                dim->put_LocPt(samplePt1.p);
                                items[ds.id].locX = nlx; items[ds.id].locY = nly;
                            }
                            if (ds.hasTxt) {
                                double ntx = cx + (ds.tx - cx) * scale;
                                double nty = cy + (ds.ty - cy) * scale;
                                samplePt1->PutXYZ(ntx, nty, 0.0);
                                dim->put_TxtLocPt(samplePt1.p);
                            }
                            if (ds.hasDrag) {
                                ComPtr<CxAnn::ICxDbDimLinearBase> lin;
                                if (SUCCEEDED(items[ds.id].obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase), (void**)&lin)) && lin) {
                                    lin->put_DragTxtLoc(ds.dragFlag);
                                }
                            }
                            items[ds.id].ent->ClearDispData();
                            long dummy = 0; items[ds.id].obj->Update(&dummy);
                            items[ds.id].ent->Generate();
                        }
                    }
                    for (size_t id : grp.itemIdxs) {
                        if (items[id].isLinearDim) {
                            items[id].ancLx = cx + (items[id].ancLx - cx) * scale;
                            items[id].ancLy = cy + (items[id].ancLy - cy) * scale;
                            items[id].ancRx = cx + (items[id].ancRx - cx) * scale;
                            items[id].ancRy = cy + (items[id].ancRy - cy) * scale;
                        }
                    }
                }
                if (fabs(dx) >= 0.8 || fabs(dy) >= 0.8) {
                    samplePt1->PutXYZ(0.0, 0.0, 0.0);
                    samplePt2->PutXYZ(dx, dy, 0.0);
                    for (size_t id : grp.itemIdxs) {
                        if (SUCCEEDED(items[id].ent->Move(samplePt1.p, samplePt2.p))) {
                            items[id].ent->ClearDispData();
                            long dummy = 0; items[id].obj->Update(&dummy);
                            items[id].ent->Generate();
                            items[id].locX += dx; items[id].locY += dy;
                            if (items[id].isLinearDim) {
                                items[id].ancLx += dx; items[id].ancLy += dy;
                                items[id].ancRx += dx; items[id].ancRy += dy;
                            }
                            didM = true; didModify = true;
                        }
                    }
                }
                if (didS || didM) {
                    for (size_t id : grp.itemIdxs) refresh_item_box(items[id]);
                    if (didS) restore_clean_typography(grp.itemIdxs, scale);
                    grp.recompute_full_bbox(items);
                    grp.recompute_geo_bbox(items);
                }
            };

            // 5. Partition into Upper Zone (main_view) and Lower Zone (detail_views + note_blocks)
            // Scan MainView for callout markers ("A", "B", "C", "D") including inside nested *ENLARGE* blocks!
            std::map<std::string, double> calloutX;
            if (!views.empty()) {
                auto find_letter_in_blk = [](CxCard::ICxDbBlock* blk, auto&& self, int depth) -> std::string {
                    if (!blk || depth > 3) return "";
                    ComPtr<CxCard::ICxDbObjMgr> bm;
                    if (FAILED(blk->QueryInterface(__uuidof(CxCard::ICxDbObjMgr), (void**)&bm)) || !bm) return "";
                    LONG_PTR bp = 0; bm->GetHeadPosition(&bp);
                    while (bp) {
                        ComPtr<CxCard::ICxDbObject> bo; bm->GetNext(&bp, &bo);
                        if (!bo) continue;
                        ComPtr<CxTxt::ICxDbText> bt;
                        if (SUCCEEDED(bo->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&bt)) && bt) {
                            BstrGuard bc; bt->GetContents(&bc);
                            std::string s = bc.str();
                            while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
                            while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
                            if (s == "A" || s == "B" || s == "C" || s == "D" || s == "E") return s;
                        }
                        ComPtr<CxCard::ICxDbBlkReference> br;
                        if (SUCCEEDED(bo->QueryInterface(__uuidof(CxCard::ICxDbBlkReference), (void**)&br)) && br) {
                            ComPtr<CxCard::ICxDbBlock> sub;
                            if (SUCCEEDED(br->GetRefBlk(&sub)) && sub) {
                                std::string r = self(sub.p, self, depth + 1);
                                if (!r.empty()) return r;
                            }
                        }
                    }
                    return "";
                };
                for (size_t id : views[mainViewIdx].itemIdxs) {
                    const auto& it = items[id];
                    double cx = 0.5 * (it.x1 + it.x2);
                    if (it.isText && (it.label == "A" || it.label == "B" || it.label == "C" || it.label == "D" || it.label == "E")) {
                        calloutX[it.label] = cx;
                        continue;
                    }
                    ComPtr<CxCard::ICxDbBlkReference> br;
                    if (SUCCEEDED(it.obj->QueryInterface(__uuidof(CxCard::ICxDbBlkReference), (void**)&br)) && br) {
                        ComPtr<CxCard::ICxDbBlock> sub;
                        if (SUCCEEDED(br->GetRefBlk(&sub)) && sub) {
                            std::string ltr = find_letter_in_blk(sub.p, find_letter_in_blk, 0);
                            if (!ltr.empty()) calloutX[ltr] = cx;
                        }
                    }
                }
            }

            std::vector<size_t> detailIndices;
            for (size_t v = 0; v < views.size(); ++v) {
                if (v != mainViewIdx) detailIndices.push_back(v);
            }

            auto detail_letter = [&](size_t v) -> std::string {
                const std::string& lbl = views[v].label;
                if (lbl.size() == 8 && lbl.rfind("Detail_", 0) == 0) return lbl.substr(7);
                return "";
            };

            // Order detail views: match_callouts (default GB/T 4458.1!) | alphabetical | current_x
            if (detailOrder == "alphabetical") {
                std::sort(detailIndices.begin(), detailIndices.end(), [&](size_t a, size_t b) {
                    return views[a].label < views[b].label;
                });
            } else if (detailOrder == "current_x") {
                std::sort(detailIndices.begin(), detailIndices.end(), [&](size_t a, size_t b) {
                    return (views[a].x1 + views[a].x2) < (views[b].x1 + views[b].x2);
                });
            } else {
                // match_callouts: sort left-to-right matching each detail's callout circle on MainView!
                std::sort(detailIndices.begin(), detailIndices.end(), [&](size_t a, size_t b) {
                    std::string la = detail_letter(a), lb = detail_letter(b);
                    double ka = (!la.empty() && calloutX.count(la)) ? calloutX[la] : (0.5 * (views[a].x1 + views[a].x2));
                    double kb = (!lb.empty() && calloutX.count(lb)) ? calloutX[lb] : (0.5 * (views[b].x1 + views[b].x2));
                    return ka < kb;
                });
            }

            bool hasLower = (!detailIndices.empty() || !noteBlocks.empty());
            double naturalLowerH = 0.0;
            for (size_t di : detailIndices) {
                double dh = views[di].y2 - views[di].y1;
                if (dh > naturalLowerH) naturalLowerH = dh;
            }
            for (const auto& nb : noteBlocks) {
                double nh = nb.y2 - nb.y1;
                if (nh > naturalLowerH) naturalLowerH = nh;
            }
            double reservedLowerH = hasLower ? (std::min)(safeH * 0.42, (std::max)(46.0, naturalLowerH + 3.0)) : 0.0;
            double upperY1 = hasLower ? (safeMinY + reservedLowerH + 2.5) : safeMinY;
            double upperH = (std::max)(35.0, safeMaxY - upperY1);

            // 5a. Place & fit main_view in Upper Zone (NEVER needlessly shrink if 1.0x already fits!)
            if (!views.empty()) {
                auto& mv = views[mainViewIdx];
                mv.recompute_full_bbox(items);
                double mw = (std::max)(1.0, mv.x2 - mv.x1);
                double mh = (std::max)(1.0, mv.y2 - mv.y1);
                double s = 1.0;
                if (autoFit) {
                    double fitW = (safeW * 0.98) / mw;
                    double fitH = ((hasLower ? (upperH + 6.0) : safeH) * 0.99) / mh;
                    double fitS = (std::min)(fitW, fitH);
                    if (fitS < 0.93 || mw > safeW * 0.99) {
                        s = (std::max)(0.45, (std::min)(fitW, (upperH * 0.97) / mh));
                    } else if (scaleUpSmall && fitS > 1.38) {
                        s = (std::min)(1.55, fitS * 0.92);
                    }
                }
                double newW = mw * s, newH = mh * s;
                double curCx = 0.5 * (mv.x1 + mv.x2), curCy = 0.5 * (mv.y1 + mv.y2);
                double targetCx = autoCenter ? safeMidX : curCx;
                double targetCy = hasLower ? (safeMaxY - 0.5 * newH) : safeMidY;
                if (targetCy + 0.5 * newH > safeMaxY + 2.0) targetCy = safeMaxY - 0.5 * newH;
                double dx = targetCx - curCx;
                double dy = targetCy - curCy;
                bool mvClean = (mv.x1 >= safeMinX && mv.x2 <= safeMaxX && mv.y2 <= safeMaxY + 3.0 && mv.y1 >= upperY1 - 4.0);
                if (mvClean && fabs(s - 1.0) < 0.02 && fabs(dx) < 10.0 && fabs(dy) < 5.0) {
                    dx = 0.0; dy = 0.0;
                }
                overallScale = s; overallShiftX = dx; overallShiftY = dy;
                transform_group(mv, s, dx, dy);
            }

            // 5b. Place & fit Lower Zone items (detail_views + note_blocks) with ZERO overlap & ZERO overflow
            if (hasLower) {
                double mvMinY = views.empty() ? safeMaxY : views[mainViewIdx].y1;
                double lowerY2 = mvMinY - 2.5;
                double lowerY1 = safeMinY + 1.0;
                if (lowerY2 - lowerY1 < 35.0) lowerY2 = lowerY1 + 35.0;
                double lowerH = lowerY2 - lowerY1;
                double lowerMidY = 0.5 * (lowerY1 + lowerY2);

                std::vector<CompGroup*> lowerSeq;
                if (detailIndices.size() == 2 && noteBlocks.size() == 1) {
                    lowerSeq.push_back(&views[detailIndices[0]]);
                    lowerSeq.push_back(&noteBlocks[0]);
                    lowerSeq.push_back(&views[detailIndices[1]]);
                } else {
                    for (size_t di : detailIndices) lowerSeq.push_back(&views[di]);
                    for (auto& nb : noteBlocks) lowerSeq.push_back(&nb);
                }

                const size_t nSlots = lowerSeq.size();
                const double sidePad = 5.0;
                const double usableW = safeW - 2.0 * sidePad;
                double maxDetailW = usableW / (std::max)(static_cast<double>(nSlots), 2.1);
                double targetDetailH = lowerH * 0.96;

                for (auto* g : lowerSeq) {
                    g->recompute_full_bbox(items);
                    double gw = (std::max)(1.0, g->x2 - g->x1);
                    double gh = (std::max)(1.0, g->y2 - g->y1);
                    if (g->role == "detail_view") {
                        double s = 1.0;
                        if (autoFit) {
                            double fitS = (std::min)(maxDetailW / gw, targetDetailH / gh);
                            if (fitS < 0.95) s = (std::max)(0.45, fitS);
                            else if (scaleUpSmall && fitS > 1.38) s = (std::min)(1.80, fitS * 0.92);
                        }
                        if (fabs(s - 1.0) > 0.02) {
                            transform_group(*g, s, 0.0, 0.0);
                        }
                    } else if (g->role == "note_block" && !dryRun) {
                        double maxNoteW = (nSlots >= 3) ? (usableW * 0.40) : (usableW * 0.55);
                        if (gw > maxNoteW) {
                            for (size_t id : g->itemIdxs) {
                                ComPtr<CxTxt::ICxDbText> txt;
                                if (SUCCEEDED(items[id].obj->QueryInterface(__uuidof(CxTxt::ICxDbText), (void**)&txt)) && txt) {
                                    txt->SetAreaWidth(maxNoteW);
                                    items[id].ent->ClearDispData();
                                    long dummy = 0; items[id].obj->Update(&dummy);
                                    items[id].ent->Generate();
                                    refresh_item_box(items[id]);
                                    didModify = true;
                                }
                            }
                            g->recompute_full_bbox(items);
                        }
                    }
                }

                double sumW = 0.0;
                for (auto* g : lowerSeq) sumW += (std::max)(5.0, g->x2 - g->x1);
                double minGap = 6.0;
                double availForItems = usableW - minGap * static_cast<double>(nSlots > 1 ? nSlots - 1 : 0);
                if (sumW > availForItems && availForItems > 30.0) {
                    double shrink = (std::max)(0.55, availForItems / sumW);
                    for (auto* g : lowerSeq) {
                        if (g->role == "detail_view") {
                            transform_group(*g, shrink, 0.0, 0.0);
                        }
                    }
                    sumW = 0.0;
                    for (auto* g : lowerSeq) sumW += (std::max)(5.0, g->x2 - g->x1);
                }

                double slack = (std::max)(0.0, usableW - sumW);
                double edgePad = sidePad + slack * (nSlots == 1 ? 0.5 : 0.12);
                double innerGap = (nSlots > 1) ? ((usableW - sumW - 2.0 * (edgePad - sidePad)) / static_cast<double>(nSlots - 1)) : 0.0;
                if (innerGap < 4.0 && nSlots > 1) {
                    edgePad = sidePad;
                    innerGap = (std::max)(2.0, (usableW - sumW) / static_cast<double>(nSlots - 1));
                }

                double cursorX = safeMinX + edgePad;
                for (auto* g : lowerSeq) {
                    double gw = (std::max)(5.0, g->x2 - g->x1);
                    double curCx = 0.5 * (g->x1 + g->x2);
                    double curCy = 0.5 * (g->y1 + g->y2);
                    double tgtCx = cursorX + 0.5 * gw;
                    double tgtCy = lowerMidY;
                    double dx = tgtCx - curCx;
                    double dy = tgtCy - curCy;
                    double gh = g->y2 - g->y1;
                    if (tgtCy - 0.5 * gh < safeMinY + 0.8) dy += (safeMinY + 0.8) - (tgtCy - 0.5 * gh);
                    if (tgtCy + 0.5 * gh > lowerY2 - 0.8) dy -= (tgtCy + 0.5 * gh) - (lowerY2 - 0.8);
                    double savedS = g->appliedScale;
                    transform_group(*g, 1.0, dx, dy);
                    g->appliedScale = savedS;
                    cursorX += gw + innerGap;
                }
            }

            // 6. ANCHOR-SAFE Anti-Occlusion Pass on MainView (NEVER calls ent->Move() on any single dim!)
            if (resolveOverlaps && !dryRun && samplePt1 && !views.empty()) {
                auto& mv = views[mainViewIdx];
                std::vector<double> gYs;
                gYs.reserve(mv.geoOnlyIdxs.size());
                for (size_t gid : mv.geoOnlyIdxs) gYs.push_back(0.5 * (items[gid].y1 + items[gid].y2));
                std::sort(gYs.begin(), gYs.end());
                double bodyMinY = mv.gy1, bodyMaxY = mv.gy2;
                if (gYs.size() >= 10) {
                    bodyMinY = gYs[gYs.size() / 20];
                    bodyMaxY = gYs[(gYs.size() * 19) / 20];
                }

                for (size_t id : mv.itemIdxs) {
                    auto& it = items[id];
                    if (!it.isVertDim) continue;
                    if (it.locX < mv.gx1 - 2.0 || it.locX > mv.gx2 + 3.0) continue;
                    bool trappedInBody = (it.locY >= bodyMinY - 1.0 && it.locY <= bodyMaxY + 1.0);
                    bool collidesBelow = false;
                    if (it.locY < bodyMinY) {
                        for (size_t oid : mv.itemIdxs) {
                            if (oid == id || (!items[oid].isDim && !items[oid].isText)) continue;
                            double ox = (std::min)(it.x2, items[oid].x2) - (std::max)(it.x1, items[oid].x1);
                            double oy = (std::min)(it.y2, items[oid].y2) - (std::max)(it.y1, items[oid].y1);
                            if (ox > 1.5 && oy > 1.5) { collidesBelow = true; break; }
                        }
                    }
                    if (trappedInBody || collidesBelow) {
                        double newY = (std::min)(safeMaxY - 5.0, bodyMaxY + 9.0);
                        double dyLift = newY - it.locY;
                        if (newY > bodyMaxY + 2.0 && fabs(dyLift) > 1.0) {
                            ComPtr<CxAnn::ICxDbDimension> dim;
                            ComPtr<CxAnn::ICxDbDimLinearBase> lin;
                            if (SUCCEEDED(it.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim &&
                                SUCCEEDED(it.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase), (void**)&lin)) && lin) {
                                // Preserve relative TxtLocPt & NoteLocPt offsets so main text and note text never collide!
                                ComPtr<CxAnn::IXYZ> oldTp, oldNp;
                                double tx = it.locX, ty = it.locY, tz = 0;
                                double nx = 0, ny = 0, nz = 0;
                                bool hasTp = (SUCCEEDED(dim->get_TxtLocPt(&oldTp)) && oldTp && SUCCEEDED(oldTp->GetXYZ(&tx, &ty, &tz)));
                                bool hasNp = (SUCCEEDED(dim->get_NoteLocPt(&oldNp)) && oldNp && SUCCEEDED(oldNp->GetXYZ(&nx, &ny, &nz)));
                                samplePt1->PutXYZ(it.locX, newY, 0.0);
                                dim->put_LocPt(samplePt1.p);
                                if (hasTp) {
                                    samplePt1->PutXYZ(tx, (std::min)(safeMaxY - 4.0, ty + dyLift), 0.0);
                                    dim->put_TxtLocPt(samplePt1.p);
                                } else {
                                    samplePt1->PutXYZ(it.locX, newY, 0.0);
                                    dim->put_TxtLocPt(samplePt1.p);
                                }
                                if (hasNp && fabs(nx) < 1e4 && fabs(ny) < 1e4) {
                                    samplePt1->PutXYZ(nx, (std::min)(safeMaxY - 4.0, ny + dyLift), 0.0);
                                    dim->put_NoteLocPt(samplePt1.p);
                                }
                                lin->put_DragTxtLoc(1);
                                it.ent->ClearDispData();
                                long dummy = 0; it.obj->Update(&dummy);
                                it.ent->Generate();
                                it.locY = newY;
                                refresh_item_box(it);
                                didModify = true;
                            }
                        }
                    }
                }
                mv.recompute_full_bbox(items);

                // 6a. Relocate standalone general roughness symbol (e.g. Ra 3.2) if it intrudes into the top-left
                //     "工序号 | NN" header box (happens after horizontal mirror!) -> restore to GB/T 131 top-right corner!
                for (size_t i = 0; i < items.size(); ++i) {
                    auto& rit = items[i];
                    if (!rit.isRough) continue;
                    bool inOpNoHeader = (rit.x1 < safeMinX + 48.0 && rit.y2 > safeMaxY - 14.0);
                    if (inOpNoHeader && samplePt2) {
                        double curCx = 0.5 * (rit.x1 + rit.x2), curCy = 0.5 * (rit.y1 + rit.y2);
                        double tgtCx = safeMaxX - 24.0;
                        double tgtCy = safeMaxY - 7.5;
                        // Avoid colliding with any tall vertical dim in the top-right corner
                        for (size_t oid : mv.itemIdxs) {
                            if (!items[oid].isDim) continue;
                            if (items[oid].x2 > tgtCx - 12.0 && items[oid].y2 > tgtCy - 10.0) {
                                tgtCx = (std::min)(tgtCx, items[oid].x1 - 12.0);
                            }
                        }
                        if (tgtCx < safeMinX + 54.0) tgtCx = safeMinX + 54.0;
                        samplePt1->PutXYZ(curCx, curCy, 0.0);
                        samplePt2->PutXYZ(tgtCx, tgtCy, 0.0);
                        if (SUCCEEDED(rit.ent->Move(samplePt1.p, samplePt2.p))) {
                            rit.ent->ClearDispData();
                            long dummy = 0; rit.obj->Update(&dummy);
                            rit.ent->Generate();
                            refresh_item_box(rit);
                            didModify = true;
                        }
                    }
                }

                // 6b. Radial/leader dim vs Vertical linear dim collision (e.g. R2±0.5 crossing φ42±0.15 after flip!)
                //     Anchor-safe: only moves LocPt/TxtLocPt clear of vertical dim, arrowhead stays locked to fillet arc!
                double mvMidX = 0.5 * (mv.gx1 + mv.gx2);
                for (size_t id : mv.itemIdxs) {
                    auto& rad = items[id];
                    if (!rad.isDim || rad.isLinearDim) continue;
                    for (size_t oid : mv.itemIdxs) {
                        if (oid == id || !items[oid].isVertDim) continue;
                        const auto& vd = items[oid];
                        double ox = (std::min)(rad.x2, vd.x2) - (std::max)(rad.x1, vd.x1);
                        double oy = (std::min)(rad.y2, vd.y2) - (std::max)(rad.y1, vd.y1);
                        if (ox > 1.2 && oy > 1.2) {
                            ComPtr<CxAnn::ICxDbDimension> dim;
                            if (SUCCEEDED(rad.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
                                double shiftY = -(oy + 5.0);
                                double newY = (std::max)(safeMinY + 6.0, (std::min)(safeMaxY - 6.0, rad.locY + shiftY));
                                double shiftX = (rad.locX < mvMidX) ? -3.0 : +3.0;
                                double newX = (std::max)(safeMinX + 8.0, (std::min)(safeMaxX - 8.0, rad.locX + shiftX));
                                ComPtr<CxAnn::IXYZ> oldTp;
                                double tx = rad.locX, ty = rad.locY, tz = 0;
                                bool hasTp = (SUCCEEDED(dim->get_TxtLocPt(&oldTp)) && oldTp && SUCCEEDED(oldTp->GetXYZ(&tx, &ty, &tz)));
                                double dActualX = newX - rad.locX, dActualY = newY - rad.locY;
                                samplePt1->PutXYZ(newX, newY, 0.0);
                                dim->put_LocPt(samplePt1.p);
                                if (hasTp) {
                                    samplePt1->PutXYZ((std::max)(safeMinX + 6.0, (std::min)(safeMaxX - 6.0, tx + dActualX)),
                                                      (std::max)(safeMinY + 5.0, (std::min)(safeMaxY - 5.0, ty + dActualY)), 0.0);
                                    dim->put_TxtLocPt(samplePt1.p);
                                } else {
                                    samplePt1->PutXYZ(newX, newY, 0.0);
                                    dim->put_TxtLocPt(samplePt1.p);
                                }
                                rad.ent->ClearDispData();
                                long dummy = 0; rad.obj->Update(&dummy);
                                rad.ent->Generate();
                                rad.locX = newX; rad.locY = newY;
                                refresh_item_box(rad);
                                didModify = true;
                            }
                            break;
                        }
                    }
                }

                // A dragged short allowance can sit directly on the text of
                // a vertical diameter. Slide text and note together inwards.
                for (size_t id : mv.itemIdxs) {
                    auto& sd = items[id];
                    if (!sd.isDim) continue;
                    ComPtr<CxAnn::ICxDbDimension> dim;
                    ComPtr<CxAnn::ICxDbDimLinearBase> lin;
                    if (FAILED(sd.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension),(void**)&dim)) || !dim ||
                        FAILED(sd.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase),(void**)&lin)) || !lin) continue;
                    BstrGuard note; dim->get_NoteText(&note);
                    if (note.str().find("余量")==std::string::npos) continue;
                    ComPtr<CxAnn::IXYZ> pos;
                    double z=0;
                    if (FAILED(dim->get_LocPt(&pos)) || !pos || FAILED(pos->GetXYZ(&sd.locX,&sd.locY,&z))) continue;
                    for (size_t other : mv.itemIdxs) {
                        const auto& vd=items[other];
                        if (!vd.isDim || other==id) continue;
                        ComPtr<CxAnn::ICxDbDimension> vert;
                        if (FAILED(vd.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension),(void**)&vert)) || !vert) continue;
                        BstrGuard pre; vert->get_Prefix(&pre);
                        if (pre.str()!="%c" && pre.str()!="%C") continue;
                        ComPtr<CxAnn::IXYZ> vp; double vx=0,vy=0;
                        if (FAILED(vert->get_LocPt(&vp)) || !vp || FAILED(vp->GetXYZ(&vx,&vy,&z))) continue;
                        if (fabs(sd.locX-vx)>5.5 || fabs(sd.locY-vy)>9.0) continue;
                        double dest=vx+(vx>mvMidX ? -12.0 : 12.0);
                        if (dest<safeMinX+5 || dest>safeMaxX-5) continue;
                        samplePt1->PutXYZ(dest,sd.locY,0);
                        dim->put_LocPt(samplePt1.p);
                        samplePt1->PutXYZ(dest,sd.locY+1.8,0);
                        dim->put_TxtLocPt(samplePt1.p);
                        samplePt1->PutXYZ(dest,sd.locY-1.8,0);
                        dim->put_NoteLocPt(samplePt1.p);
                        lin->put_DragTxtLoc(1);
                        sd.ent->ClearDispData();
                        long dummy=0; sd.obj->Update(&dummy); sd.ent->Generate();
                        sd.locX=dest; refresh_item_box(sd); didModify=true;
                        break;
                    }
                }

                // 6c. Narrow horizontal dim sitting right on top of a long horizontal dim rail (e.g. 11±0.1 vs 853.6±0.1!)
                //     Anchor-safe: slides the narrow dim's dragged text cleanly outward past the long dim's end!
                for (size_t id : mv.itemIdxs) {
                    auto& sd = items[id];
                    if (!sd.isHorizDim) continue;
                    double sSpan = fabs(sd.ancRx - sd.ancLx);
                    if (sSpan >= 22.0) continue;
                    for (size_t lid : mv.itemIdxs) {
                        if (lid == id || !items[lid].isHorizDim) continue;
                        const auto& ld = items[lid];
                        double lSpan = fabs(ld.ancRx - ld.ancLx);
                        if (lSpan < 55.0) continue;
                        double lMinX = (std::min)(ld.ancLx, ld.ancRx);
                        double lMaxX = (std::max)(ld.ancLx, ld.ancRx);
                        if (fabs(sd.locY - ld.locY) < 4.5 && sd.x2 > lMinX - 3.0 && sd.x1 < lMaxX + 3.0) {
                            ComPtr<CxAnn::ICxDbDimension> dim;
                            ComPtr<CxAnn::ICxDbDimLinearBase> lin;
                            if (SUCCEEDED(sd.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim &&
                                SUCCEEDED(sd.obj->QueryInterface(__uuidof(CxAnn::ICxDbDimLinearBase), (void**)&lin)) && lin) {
                                double sMinX = (std::min)(sd.ancLx, sd.ancRx);
                                double sMaxX = (std::max)(sd.ancLx, sd.ancRx);
                                double newTxtX = sd.locX;
                                if (fabs(sd.locX - lMinX) < 18.0) {
                                    newTxtX = (std::max)(safeMinX + 6.0, sMinX - 9.0);
                                } else if (fabs(sd.locX - lMaxX) < 18.0) {
                                    newTxtX = (std::min)(safeMaxX - 6.0, sMaxX + 9.0);
                                }
                                if (fabs(newTxtX - sd.locX) > 2.0) {
                                    samplePt1->PutXYZ(newTxtX, sd.locY + 1.2, 0.0);
                                    dim->put_TxtLocPt(samplePt1.p);
                                    lin->put_DragTxtLoc(1);
                                    sd.ent->ClearDispData();
                                    long dummy = 0; sd.obj->Update(&dummy);
                                    sd.ent->Generate();
                                    refresh_item_box(sd);
                                    didModify = true;
                                }
                            }
                            break;
                        }
                    }
                }
                mv.recompute_full_bbox(items);
            }

            mjson::Value calloutMapVal = mjson::Value::object();
            for (const auto& kv : calloutX) calloutMapVal[kv.first] = kv.second;
            res["callout_positions"] = std::move(calloutMapVal);
            res["detail_order"] = detailOrder;

            for (const auto& v : views) {
                mjson::Value cj = mjson::Value::object();
                cj["role"] = v.role;
                cj["label"] = v.label;
                cj["entity_count"] = static_cast<int>(v.itemIdxs.size());
                cj["bbox_before"] = mkBox(v.beforeX1, v.beforeY1, v.beforeX2, v.beforeY2);
                cj["bbox_after"] = mkBox(v.x1, v.y1, v.x2, v.y2);
                cj["applied_scale"] = v.appliedScale;
                cj["shift_dx"] = v.shiftX;
                cj["shift_dy"] = v.shiftY;
                compReportArr.push_back(std::move(cj));
            }
            for (const auto& nb : noteBlocks) {
                mjson::Value cj = mjson::Value::object();
                cj["role"] = nb.role;
                cj["label"] = nb.label;
                cj["entity_count"] = static_cast<int>(nb.itemIdxs.size());
                cj["bbox_before"] = mkBox(nb.beforeX1, nb.beforeY1, nb.beforeX2, nb.beforeY2);
                cj["bbox_after"] = mkBox(nb.x1, nb.y1, nb.x2, nb.y2);
                cj["applied_scale"] = nb.appliedScale;
                cj["shift_dx"] = nb.shiftX;
                cj["shift_dy"] = nb.shiftY;
                compReportArr.push_back(std::move(cj));
            }
        }

        // Detect small dimension-box collisions + ANCHOR-SAFE horizontal rail separation
        // IRON RULE: NEVER call ent->Move() on a single dimension! Only adjust LocPt/TxtLocPt strictly inside safeCanvas!
        std::vector<size_t> smallDims;
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].isDim && (items[i].x2 - items[i].x1) < 55.0 && (items[i].y2 - items[i].y1) < 28.0) {
                smallDims.push_back(i);
            }
        }
        mjson::Value overlapArr = mjson::Value::array();
        int nudged = 0;
        for (size_t a = 0; a < smallDims.size(); ++a) {
            for (size_t b = a + 1; b < smallDims.size(); ++b) {
                auto& ia = items[smallDims[a]];
                auto& ib = items[smallDims[b]];
                double ox = (std::min)(ia.x2, ib.x2) - (std::max)(ia.x1, ib.x1);
                double oy = (std::min)(ia.y2, ib.y2) - (std::max)(ia.y1, ib.y1);
                if (ox > 2.0 && oy > 2.0) {
                    mjson::Value ov = mjson::Value::object();
                    ov["pid_a"] = static_cast<unsigned long long>(ia.pid);
                    ov["label_a"] = ia.label;
                    ov["pid_b"] = static_cast<unsigned long long>(ib.pid);
                    ov["label_b"] = ib.label;
                    ov["overlap_mm"] = (std::min)(ox, oy);
                    overlapArr.push_back(std::move(ov));
                    // Anchor-safe adjustment ONLY when two horizontal linear dims' ACTUAL text lines collide
                    // (NEVER use full extension-line bbox height oy, which falsely triggers on dims 14mm apart!)
                    if (resolveOverlaps && !dryRun && samplePt1 && ia.isHorizDim && ib.isHorizDim) {
                        double dyLoc = fabs(ia.locY - ib.locY);
                        double dxLoc = fabs(ia.locX - ib.locX);
                        if (dyLoc < 4.8 && dxLoc < 28.0) {
                            double spanA = fabs(ia.ancRx - ia.ancLx), spanB = fabs(ib.ancRx - ib.ancLx);
                            LayItem* targetIt = (spanA < spanB) ? &ia : &ib;
                            double step = 5.5 - dyLoc;
                            double tryUpY = targetIt->locY + step;
                            double tryDnY = targetIt->locY - step;
                            double newY = targetIt->locY;
                            if (tryUpY <= safeMaxY - 4.5) newY = tryUpY;
                            else if (tryDnY >= safeMinY + 4.5) newY = tryDnY;
                            if (fabs(newY - targetIt->locY) > 0.5) {
                                ComPtr<CxAnn::ICxDbDimension> dim;
                                if (SUCCEEDED(targetIt->obj->QueryInterface(__uuidof(CxAnn::ICxDbDimension), (void**)&dim)) && dim) {
                                    samplePt1->PutXYZ(targetIt->locX, newY, 0.0);
                                    dim->put_LocPt(samplePt1.p);
                                    dim->put_TxtLocPt(samplePt1.p);
                                    targetIt->ent->ClearDispData();
                                    long dummy = 0; targetIt->obj->Update(&dummy);
                                    targetIt->ent->Generate();
                                    targetIt->locY = newY;
                                    refresh_item_box(*targetIt);
                                    ++nudged;
                                    didModify = true;
                                }
                            }
                        }
                    }
                }
            }
        }

        double afMinX = 1e18, afMinY = 1e18, afMaxX = -1e18, afMaxY = -1e18;
        for (const auto& it : items) {
            if (it.x1 < afMinX) afMinX = it.x1;
            if (it.y1 < afMinY) afMinY = it.y1;
            if (it.x2 > afMaxX) afMaxX = it.x2;
            if (it.y2 > afMaxY) afMaxY = it.y2;
        }
        bool overflowsAfter = (afMinX < safeMinX - 1.0 || afMaxX > safeMaxX + 1.0 || afMinY < safeMinY - 1.0 || afMaxY > safeMaxY + 1.0);
        int entCount = static_cast<int>(items.size());
        release_lay();
        if (didModify && !dryRun) {
            target->raw->SetCardModifyFlag(1);
            draft->put_ModifyFlag(VARIANT_TRUE);
            crx_regen_active_view();
            refresh_document_view(doc.p, draft.p);
        }

        res["dry_run"] = dryRun;
        res["layout_mode"] = layoutMode;
        res["entity_count"] = entCount;
        res["card_frame_detected"] = hasFrameBox;
        if (hasFrameBox) res["card_frame_bbox"] = mkBox(frMinX, frMinY, frMaxX, frMaxY);
        res["safe_canvas_bbox"] = mkBox(safeMinX, safeMinY, safeMaxX, safeMaxY);
        res["sketch_bbox_before"] = mkBox(skMinX, skMinY, skMaxX, skMaxY);
        res["sketch_bbox_after"] = mkBox(afMinX, afMinY, afMaxX, afMaxY);
        res["overflowed_safe_area"] = overflowsBefore;
        res["overflowed_after"] = overflowsAfter;
        res["applied_scale"] = overallScale;
        res["shift_dx"] = overallShiftX;
        res["shift_dy"] = overallShiftY;
        res["legacy_giant_dims_found"] = legacyDimCandidates;
        res["fixed_dim_styles"] = fixedDimStyles;
        res["abnormal_texts_found"] = abnormalTextCandidates;
        res["fixed_text_heights"] = fixedTextHeights;
        res["rehomed_stray_dims"] = std::move(rehomedArr);
        res["components"] = std::move(compReportArr);
        res["overlapping_dim_pairs"] = std::move(overlapArr);
        res["nudged_overlaps"] = nudged;
        release_cards(cards);
        return res;
    }

    if (method == "list_papers") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        ComPtr<CxCard::ICxDbObjMgr> pmgr;
        if (FAILED(draft->GetPaperMgr(&pmgr)) || !pmgr) return make_err("GetPaperMgr failed");
        mjson::Value arr = mjson::Value::array();
        LONG_PTR pos = 0; pmgr->GetHeadPosition(&pos);
        int idx = 0;
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj; pmgr->GetNext(&pos, &obj);
            if (!obj) continue;
            mjson::Value pj = mjson::Value::object();
            pj["paper_index"] = idx;
            ComPtr<CxCard::ICxDbPaper> pp;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxDbPaper), (void**)&pp)) && pp) {
                BstrGuard pn; pp->get_Name(&pn);
                pj["paper_name"] = pn.str();
                ComPtr<CxCard::ICxDbBlock> rb;
                if (SUCCEEDED(pp->GetRefBlk(&rb)) && rb) {
                    BstrGuard bn; rb->get_Name(&bn);
                    pj["block_name"] = bn.str();
                }
            }
            ComPtr<CxCard::ICxCappCard> cc;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxCappCard), (void**)&cc)) && cc) {
                BstrGuard cn, ct; double cid = 0;
                cc->GetCardName(&cn); cc->GetCardTemplateName(&ct); cc->GetCardID(&cid);
                pj["is_capp_card"] = true;
                pj["card_id"] = cid;
                pj["card_name"] = cn.str();
                pj["template_name"] = ct.str();
            } else {
                pj["is_capp_card"] = false;
            }
            arr.push_back(std::move(pj));
            ++idx;
        }
        res["total_papers"] = idx;
        res["papers"] = std::move(arr);
        return res;
    }

    if (method == "list_blocks") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        ComPtr<CxCard::ICxDbObjMgr> bmgr;
        if (FAILED(draft->GetBlockMgr(&bmgr)) || !bmgr) return make_err("GetBlockMgr failed");
        mjson::Value arr = mjson::Value::array();
        LONG_PTR pos = 0; bmgr->GetHeadPosition(&pos);
        int idx = 0;
        while (pos) {
            ComPtr<CxCard::ICxDbObject> obj; bmgr->GetNext(&pos, &obj);
            if (!obj) continue;
            ComPtr<CxCard::ICxDbBlock> blk;
            if (SUCCEEDED(obj->QueryInterface(__uuidof(CxCard::ICxDbBlock), (void**)&blk)) && blk) {
                blk->CheckLoaded();
                BstrGuard bn; blk->get_Name(&bn);
                ULONG_PTR cnt = 0;
                ComPtr<CxCard::ICxDbObjMgr> om;
                if (SUCCEEDED(blk->QueryInterface(__uuidof(CxCard::ICxDbObjMgr), (void**)&om)) && om) om->GetCount(&cnt);
                mjson::Value bj = mjson::Value::object();
                bj["index"] = idx;
                bj["block_name"] = bn.str();
                bj["entity_count"] = static_cast<unsigned long long>(cnt);
                arr.push_back(std::move(bj));
                ++idx;
            }
        }
        res["total_blocks"] = idx;
        res["blocks"] = std::move(arr);
        return res;
    }

    if (method == "get_block_entities") {
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        std::string targetBlk = params.has("block_name") ? params.get("block_name")->as_string() : "";
        int targetPaper = params.has("paper_index") ? params.get("paper_index")->as_int(-1) : -1;

        ComPtr<CxCard::ICxDbBlock> blk;
        if (targetPaper >= 0) {
            ComPtr<CxCard::ICxDbObjMgr> pmgr;
            if (SUCCEEDED(draft->GetPaperMgr(&pmgr)) && pmgr) {
                LONG_PTR p = 0; pmgr->GetHeadPosition(&p); int i = 0;
                while (p) {
                    ComPtr<CxCard::ICxDbObject> o; pmgr->GetNext(&p, &o);
                    if (i == targetPaper && o) {
                        ComPtr<CxCard::ICxDbPaper> pp;
                        if (SUCCEEDED(o->QueryInterface(__uuidof(CxCard::ICxDbPaper), (void**)&pp)) && pp) pp->GetRefBlk(&blk);
                        break;
                    }
                    ++i;
                }
            }
        } else if (!targetBlk.empty()) {
            ComPtr<CxCard::ICxDbObjMgr> bmgr;
            if (SUCCEEDED(draft->GetBlockMgr(&bmgr)) && bmgr) {
                LONG_PTR p = 0; bmgr->GetHeadPosition(&p);
                while (p) {
                    ComPtr<CxCard::ICxDbObject> o; bmgr->GetNext(&p, &o);
                    ComPtr<CxCard::ICxDbBlock> b;
                    if (o && SUCCEEDED(o->QueryInterface(__uuidof(CxCard::ICxDbBlock), (void**)&b)) && b) {
                        BstrGuard bn; b->get_Name(&bn);
                        if (bn.str() == targetBlk) { blk = std::move(b); break; }
                    }
                }
            }
        }
        if (!blk) return make_err("Block/paper not found");

        TraverseOpts opts;
        opts.filter_text = params.has("filter_text") ? params.get("filter_text")->as_string() : "";
        opts.max_items = params.has("max_items") ? params.get("max_items")->as_int(2000) : 2000;
        mjson::Value dimsArr = mjson::Value::array(), textsArr = mjson::Value::array(), roughArr = mjson::Value::array(), geotolsArr = mjson::Value::array(), blocksArr = mjson::Value::array();
        walk_block_entities(blk.p, targetBlk, 0, opts, dimsArr, textsArr, roughArr, geotolsArr, blocksArr);
        mjson::Value summary = mjson::Value::object();
        summary["dimensions"] = opts.count_dims; summary["texts"] = opts.count_texts;
        summary["roughness"] = opts.count_rough; summary["geotols"] = opts.count_geotol;
        summary["block_refs"] = opts.count_blocks; summary["other_geometry"] = opts.count_other;
        res["summary"] = std::move(summary);
        res["dimensions"] = std::move(dimsArr);
        res["texts"] = std::move(textsArr);
        res["roughness"] = std::move(roughArr);
        res["geotols"] = std::move(geotolsArr);
        res["block_refs"] = std::move(blocksArr);
        return res;
    }

    if (method == "close_document") {
        if (!g_pServer) return make_err("ICxServer not ready");
        ComPtr<CxSvc::ICxDocument> doc;
        ComPtr<CxCard::ICxDbDraft> draft;
        std::string err;
        int docIdx = params.has("doc_index") ? params.get("doc_index")->as_int(-1) : -1;
        if (!get_active_doc_and_draft(doc, draft, err, docIdx)) return make_err(err);

        BstrGuard pth;
        doc->GetPathName(&pth);
        if (pth.str().empty() || !params.has("expected_path") ||
            normalize_path_key(params.get("expected_path")->as_string()) != normalize_path_key(pth.str()))
            return make_err("Close target path is missing or changed");
        VARIANT_BOOL dirty = VARIANT_TRUE;
        if (FAILED(draft->get_ModifyFlag(&dirty))) return make_err("Cannot read document modification state");
        bool discard = params.has("discard_changes") && params.get("discard_changes")->as_bool(false);
        if (dirty && !discard) return make_err("文档可能有未保存修改，请先保存，或明确指定 discard_changes=true 放弃修改。");
        if (dirty) draft->put_ModifyFlag(VARIANT_FALSE);
        if (!crx_target_document(utf8_to_wide(pth.str()).c_str(), 2)) {
            if (dirty) draft->put_ModifyFlag(VARIANT_TRUE);
            return make_err("Targeted MDI close failed");
        }
        res["close_requested"] = true;
        res["close_mode"] = "crx_target";
        res["path"] = pth.str();
        return res;
    }

    return make_err("Unknown method: " + method);
}

// ---------- Hidden STA Window & Named Pipe Server ----------
struct ExecPacket {
    std::string request;
    std::string response;
};

static void exec_rpc_cpp(void* ctx) {
    auto* pkt = reinterpret_cast<ExecPacket*>(ctx);
    try {
        mjson::Value r = handle_rpc_on_sta(pkt->request);
        pkt->response = r.dump();
    } catch (const _com_error& ce) {
        pkt->response = make_err(std::string("COM error: ") + wide_to_utf8(ce.ErrorMessage())).dump();
    } catch (const std::exception& ex) {
        pkt->response = make_err(std::string("Exception: ") + ex.what()).dump();
    } catch (...) {
        pkt->response = make_err("Unknown C++ exception in STA handler").dump();
    }
}

static DWORD seh_guard_call(void (*fn)(void*), void* ctx) {
    __try {
        fn(ctx);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

static LRESULT CALLBACK DispatchWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MCP_EXEC) {
        auto* pkt = reinterpret_cast<ExecPacket*>(lp);
        if (pkt) {
            DWORD sehCode = seh_guard_call(exec_rpc_cpp, pkt);
            if (sehCode != 0) {
                char buf[128];
                snprintf(buf, sizeof(buf), "SEH exception 0x%08lX caught safely in bridge STA handler", sehCode);
                log_msg(std::string(buf) + " req=" + pkt->request.substr(0, 200));
                pkt->response = make_err(buf).dump();
            }
        }
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI PipeServerThread(LPVOID) {
    log_msg("PipeServerThread started on \\\\.\\pipe\\caxa_capp_2026_mcp");
    while (!g_stopPipe.load()) {
        HANDLE hPipe = CreateNamedPipeW(
            kPipeName,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            1024 * 1024,
            1024 * 1024,
            0,
            nullptr);
        if (hPipe == INVALID_HANDLE_VALUE) {
            log_msg("CreateNamedPipeW failed: " + std::to_string(GetLastError()));
            Sleep(1000);
            continue;
        }
        BOOL connected = ConnectNamedPipe(hPipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (connected && !g_stopPipe.load()) {
            // Read one line (terminated by '\n')
            std::string req;
            char buf[65536];
            DWORD bytesRead = 0;
            while (ReadFile(hPipe, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
                req.append(buf, bytesRead);
                size_t nl = req.find('\n');
                if (nl != std::string::npos) {
                    req.resize(nl);
                    break;
                }
            }
            if (!req.empty() && req.back() == '\r') req.pop_back();

            std::string resp;
            if (!req.empty() && g_hDispatchWnd) {
                ExecPacket pkt;
                pkt.request = std::move(req);
                SendMessageW(g_hDispatchWnd, WM_MCP_EXEC, 0, reinterpret_cast<LPARAM>(&pkt));
                resp = std::move(pkt.response);
            } else {
                resp = make_err("Empty request or dispatch window not ready").dump();
            }
            resp.push_back('\n');
            DWORD totalWritten = 0;
            while (totalWritten < resp.size()) {
                DWORD chunk = 0;
                if (!WriteFile(hPipe, resp.data() + totalWritten, static_cast<DWORD>(resp.size() - totalWritten), &chunk, nullptr) || chunk == 0) {
                    break;
                }
                totalWritten += chunk;
            }
            FlushFileBuffers(hPipe);
        }
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
    }
    log_msg("PipeServerThread exiting");
    return 0;
}

static void start_bridge_once(CxSvc::ICxDraftModuleAPI* api) {
    if (api && !g_pApi) {
        g_pApi = api;
        g_pApi->AddRef();
        g_pApi->ApiGetCxServer(&g_pServer);
    }
    bool expected = false;
    if (!g_started.compare_exchange_strong(expected, true)) return;

    WNDCLASSW wc{};
    wc.lpfnWndProc = DispatchWndProc;
    wc.hInstance = g_hModule;
    wc.lpszClassName = L"CaxaMcpBridgeDispatchWnd";
    RegisterClassW(&wc);
    g_hDispatchWnd = CreateWindowExW(0, wc.lpszClassName, L"CaxaMcpBridge", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_hModule, nullptr);
    g_hPipeThread = CreateThread(nullptr, 0, PipeServerThread, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, DialogWatcherThread, nullptr, 0, nullptr);
    log_msg("Bridge v2.8.5 initialized! g_pServer=" + std::to_string(reinterpret_cast<uintptr_t>(g_pServer)) +
            " g_hDispatchWnd=" + std::to_string(reinterpret_cast<uintptr_t>(g_hDispatchWnd)));
}

// ---------- COM ICxAddonModule Implementation ----------
class CaxaMcpAddon : public CxSvc::ICxAddonModule {
    std::atomic<long> ref_{1};
public:
    CaxaMcpAddon() { ++g_cObjects; }
    ~CaxaMcpAddon() { --g_cObjects; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDispatch || riid == __uuidof(CxSvc::ICxAddonModule)) {
            *ppv = static_cast<CxSvc::ICxAddonModule*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    // IDispatch minimal stub
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* pctinfo) override { if (pctinfo) *pctinfo = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override { return E_NOTIMPL; }

    // ICxAddonModule
    HRESULT STDMETHODCALLTYPE Initialize(CxSvc::ICxDraftModuleAPI* i_pAPI) override {
        log_msg("ICxAddonModule::Initialize called");
        start_bridge_once(i_pAPI);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnInitialize() override {
        log_msg("ICxAddonModule::UnInitialize called");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Load() override {
        log_msg("ICxAddonModule::Load called");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnLoad() override {
        log_msg("ICxAddonModule::UnLoad called");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnFireInitDB() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnFireInitPaper(CxSvc::ICxDbPaper*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnFireInitDBEx(CxSvc::ICxDbObjColl*) override { return S_OK; }
};

class CaxaMcpFactory : public IClassFactory {
    std::atomic<long> ref_{1};
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pOuter, REFIID riid, void** ppv) override {
        if (pOuter) return CLASS_E_NOAGGREGATION;
        auto* obj = new CaxaMcpAddon();
        HRESULT hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) ++g_cObjects; else --g_cObjects;
        return S_OK;
    }
};

// ---------- DLL Exports ----------
BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hModule = hInst;
        DisableThreadLibraryCalls(hInst);
        log_msg("DllMain: DLL_PROCESS_ATTACH");
    } else if (reason == DLL_PROCESS_DETACH) {
        g_stopPipe.store(true);
    }
    return TRUE;
}

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    log_msg("DllGetClassObject called for " + guid_to_str(rclsid));
    if (rclsid == CLSID_CaxaMcpBridge) {
        auto* f = new CaxaMcpFactory();
        HRESULT hr = f->QueryInterface(riid, ppv);
        f->Release();
        return hr;
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
    return (g_cObjects.load() == 0 && !g_started.load()) ? S_OK : S_FALSE;
}
