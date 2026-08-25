#include "closed_file_wifi_queue.h"
#include <SD.h>
#include <string.h>
namespace { uint32_t indexOf(const CatalogRow&r){uint32_t i=0;memcpy(&i,r.reserved,4);return i;} }
bool ClosedFileWifiQueue::begin(const String &root){
    if(!catalog_.begin(root)){
        Serial.println("ClosedFileWifiQueue::begin: catalog_.begin() failed");
        return false;
    }
    // An active committed row is durable rename intent. It is written before
    // the path changes and tombstoned only after the .done name is present.
    //
    // This selection deliberately ignores integrity_blocked, unlike the Wi-Fi
    // pending selector in loadOldestPending. Not because such a row can't be
    // blocked -- markCommitted commits wifiState=committed *before* the
    // rename, so power loss in that window leaves an active committed row
    // whose canonicalPath no longer resolves, and the sweep does then stamp
    // integrity_blocked on it. The reason is that this loop is rename
    // completion, not delivery: it resolves purely via SD.exists(done) and
    // must run regardless of integrity state, or a crash-window row would be
    // stranded active forever.
    CatalogRow row={},after={};bool haveAfter=false;
    while(catalog_.loadOldestWifiState(CatalogWifiState::committed,row,haveAfter?&after:nullptr)){
        String path(row.canonicalPath);if(!path.startsWith("/"))path="/"+path;const String done=path+".done";
        if(SD.exists(path.c_str())){
            if(SD.exists(done.c_str())){
                // A duplicate/redundant relay-receive recreated the plain
                // file after this row had already gone through Wi-Fi commit
                // + rename once (e.g. a stray FILE_BEGIN restarting an
                // already-far-along gateway session, since begin() only
                // checks the plain final path, not .done). The canonical
                // path deterministically derives the file_id, so a matching
                // path is always the same content — the plain copy is a safe
                // duplicate to discard, not an unrecoverable inconsistency
                // that should wedge every future Wi-Fi sync attempt behind
                // this one row.
                Serial.printf("ClosedFileWifiQueue::begin: %s duplicated by an already-.done file, discarding\n", path.c_str());
                SD.remove(path.c_str());
            } else if(!SD.rename(path.c_str(),done.c_str())){
                Serial.printf("ClosedFileWifiQueue::begin: rename to .done failed for %s\n", path.c_str());
                return false;
            }
        } else if(!SD.exists(done.c_str())){
            Serial.printf("ClosedFileWifiQueue::begin: neither %s nor .done exist\n", path.c_str());
            return false;
        }
        after=row;row.active=0;++row.revision;
        if(!catalog_.commit(indexOf(row),row)){
            Serial.printf("ClosedFileWifiQueue::begin: catalog_.commit() failed tombstoning %s\n", path.c_str());
            return false;
        }
        haveAfter=true;
    }
    return true;
}
bool ClosedFileWifiQueue::loadNextPending(CatalogRow &out,const CatalogRow *after)const { return catalog_.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi,out,after); }
int ClosedFileWifiQueue::loadPending(CatalogRow*out,int capacity)const { if(!out||capacity<=0)return 0; int selected=0; while(selected<capacity&&loadNextPending(out[selected],selected?&out[selected-1]:nullptr))++selected; return selected; }
bool ClosedFileWifiQueue::markCommitted(CatalogRow row){String path(row.canonicalPath);if(!path.startsWith("/"))path="/"+path;const String done=path+".done";if(row.wifiState!=(uint8_t)CatalogWifiState::committed){row.wifiState=(uint8_t)CatalogWifiState::committed;++row.revision;if(!catalog_.commit(indexOf(row),row))return false;}if(SD.exists(path.c_str())){if(SD.exists(done.c_str())){SD.remove(path.c_str());}else if(!SD.rename(path.c_str(),done.c_str()))return false;}else if(!SD.exists(done.c_str()))return false;row.active=0;++row.revision;return catalog_.commit(indexOf(row),row);}
bool closedFileWifiQueueHasPending(const String &root){
    ClosedFileCatalogStore catalog;
    if(!catalog.begin(root))return true;
    CatalogRow row={};
    return catalog.loadOldestPending(ClosedFileCatalogStore::PendingRoute::wifi,row);
}
bool ClosedFileWifiQueue::recordIdentityConflict(CatalogRow row,const char *reason){++row.revision;if(!catalogSetText(row.diagnostics,sizeof(row.diagnostics),reason?reason:"identity_conflict"))return false;return catalog_.commit(indexOf(row),row);}
