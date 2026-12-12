// Isolated official CAXA ObjectCRX SDK helper (zero MFC header dependency!)
// Uses CAXA's official CRxApDocManager::appContextOpenDocument() from CrxEdApi.lib
// to open .cxp / .exb / .dwg files as full native MDI GUI tabs inside the running CAXA.
#include <windows.h>
#include <tchar.h>
#include "crxdocman.h"

extern "C" bool mfc_open_document_file(const wchar_t* path) {
    if (!path || !*path) return false;
    CRxApDocManager* mgr = crxDocManagerPtr();
    if (!mgr) return false;
    CDraft::ErrorStatus es = mgr->appContextOpenDocument(path);
    return (es == CDraft::eOk);
}

extern "C" void crx_regen_active_view() {
    CRxApDocManager* mgr = crxDocManagerPtr();
    if (!mgr) return;
    CRxApDocument* cur = mgr->mdiActiveDocument();
    if (!cur) cur = mgr->curDocument();
    if (!cur) return;
    mgr->sendStringToExecute(cur, L"REGEN\n", false, false, false);
}

// Match the actual MDI document. ICxServer::ActiveDocument alone can leave
// the previous MDI child active while a command is dispatched.
extern "C" bool crx_target_document(const wchar_t* path, int action) {
    auto mgr = crxDocManagerPtr();
    if (!mgr || !path || !*path) return false;
    auto match = [path](CRxApDocument* d) {
        return d && d->fileName() && _wcsicmp(d->fileName(), path) == 0;
    };
    auto target = mgr->mdiActiveDocument();
    if (!match(target)) {
        auto it = mgr->newAcApDocumentIterator();
        if (!it) return false;
        target = nullptr;
        for (; !it->done(); it->step()) {
            if (match(it->document())) { target = it->document(); break; }
        }
        delete it;
    }
    if (!target) return false;
    if (action == 2) return mgr->closeDocument(target) == CDraft::eOk;
    if (action == 1 && mgr->mdiActiveDocument() != target)
        mgr->setCurDocument(target, CRxAp::kNone, true);
    if (action == 1 && mgr->mdiActiveDocument() != target)
        mgr->activateDocument(target);
    return mgr->mdiActiveDocument() == target;
}
