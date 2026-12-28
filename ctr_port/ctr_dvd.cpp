/**
 * @file ctr_dvd.cpp
 * @brief 3DS replacement for the Dolphin DVD layer.
 *
 * Instead of reading extracted files from a folder (as the PC port does), file
 * lookups and reads are served straight out of the GameCube disc image on the
 * SD card through the GcIso reader.
 */
#include "Dolphin/dvd.h"

#include <cstring>
#include <3ds.h>

extern "C" {
#include "gc_iso.h"
#include "ctr_trace.h"
}

static GcIso* sIso = nullptr;
// The disc image is one stdio FILE (seek + read): the game's loader, its loading
// screen thread and the sound engine all read through it, so reads take turns.
static LightLock sIsoLock;
static bool sIsoLockInit = false;
static DVDDiskID sDiskID;

// Call once after opening the disc image, before the game starts.
void ctr_dvd_attach(GcIso* iso)
{
    sIso = iso;
    if (!sIsoLockInit) { LightLock_Init(&sIsoLock); sIsoLockInit = true; }
    memset(&sDiskID, 0, sizeof(sDiskID));
    if (iso) {
        memcpy(sDiskID.gameName, iso->game_id, 4);
        memcpy(sDiskID.company, iso->game_id + 4, 2);
        sDiskID.diskNumber = iso->disc_number;
        sDiskID.gameVersion = iso->revision;
        sDiskID.streaming = iso->audio_streaming;
        sDiskID.streamBufSize = iso->stream_buf_size;
    }
}

static BOOL openEntry(s32 entryNum, DVDFileInfo* info)
{
    int isDir = 0;
    uint32_t offset = 0, size = 0;
    if (!sIso || !info || gciso_entry(sIso, entryNum, &isDir, &offset, &size, nullptr) != 0 || isDir) {
        return FALSE;
    }
    info->startAddr = offset;
    info->length = size;
    info->callback = nullptr;
    info->cBlock.state = DVD_STATE_END;
    return TRUE;
}

extern "C" {

void DVDInit() { }

s32 DVDConvertPathToEntrynum(const char* path)
{
    if (!sIso || !path) {
        return -1;
    }
    return gciso_find(sIso, path);
}

BOOL DVDOpen(const char* filename, DVDFileInfo* fileInfo)
{
    s32 entry = DVDConvertPathToEntrynum(filename);
    if (entry < 0) {
        return FALSE;
    }
    return openEntry(entry, fileInfo);
}

BOOL DVDFastOpen(s32 entryNum, DVDFileInfo* fileInfo) { return openEntry(entryNum, fileInfo); }

s32 DVDReadPrio(DVDFileInfo* fileInfo, void* addr, s32 length, s32 offset, s32 prio)
{
    (void)prio;
    if (!sIso || !fileInfo || !addr || length < 0 || offset < 0) {
        return -1;
    }

    CTR_TRACE("dvd read off=%d len=%d", (int)offset, (int)length);
    u32 avail = ((u32)offset < fileInfo->length) ? fileInfo->length - (u32)offset : 0;
    u32 want = ((u32)length < avail) ? (u32)length : avail;

    if (want > 0) {
        if (!sIsoLockInit) { LightLock_Init(&sIsoLock); sIsoLockInit = true; }
        LightLock_Lock(&sIsoLock);
        int got = gciso_read(sIso, fileInfo->startAddr + (u32)offset, addr, want);
        LightLock_Unlock(&sIsoLock);
        if (got < 0 || (u32)got != want) {
            return -1; // genuine read error from the SD card
        }
    }

    // Reads are rounded up to the drive's block size on real hardware: bytes past
    // the logical end of the file come back as padding, not as a short read.
    if (want < (u32)length) {
        memset(static_cast<u8*>(addr) + want, 0, (u32)length - want);
    }
    return length;
}

BOOL DVDReadAsyncPrio(DVDFileInfo* fileInfo, void* addr, s32 length, s32 offset,
                      DVDCallback callback, s32 prio)
{
    s32 bytes = DVDReadPrio(fileInfo, addr, length, offset, prio);
    if (callback) {
        callback(bytes, fileInfo);
    }
    return TRUE;
}

BOOL DVDClose(DVDFileInfo* fileInfo)
{
    (void)fileInfo;
    return TRUE;
}

DVDDiskID* DVDGetCurrentDiskID() { return &sDiskID; }
BOOL DVDCompareDiskID(DVDDiskID* id1, DVDDiskID* id2) { return memcmp(id1, id2, sizeof(DVDDiskID)) == 0; }

s32 DVDGetFileInfoStatus(DVDFileInfo* fileInfo)
{
    (void)fileInfo;
    return DVD_FILEINFO_READY;
}

// Directories: walk the disc's file table.
BOOL DVDOpenDir(const char* dirName, DVDDir* dir)
{
    if (!sIso || !dir) {
        return FALSE;
    }
    s32 entry = DVDConvertPathToEntrynum(dirName);
    int isDir = 0;
    uint32_t parent = 0, next = 0;
    if (entry < 0 || gciso_entry(sIso, entry, &isDir, &parent, &next, nullptr) != 0 || !isDir) {
        return FALSE;
    }
    dir->entryNum = (u32)entry;
    dir->location = (u32)entry + 1;
    dir->next = (entry == 0) ? sIso->num_entries : next;
    return TRUE;
}

BOOL DVDFastOpenDir(s32 entryNum, DVDDir* dir)
{
    int isDir = 0;
    uint32_t parent = 0, next = 0;
    if (!sIso || !dir || gciso_entry(sIso, entryNum, &isDir, &parent, &next, nullptr) != 0 || !isDir) {
        return FALSE;
    }
    dir->entryNum = (u32)entryNum;
    dir->location = (u32)entryNum + 1;
    dir->next = (entryNum == 0) ? sIso->num_entries : next;
    return TRUE;
}

BOOL DVDReadDir(DVDDir* dir, DVDDirEntry* dirEntry)
{
    int isDir = 0;
    uint32_t a = 0, b = 0;
    const char* name = nullptr;
    if (!sIso || !dir || !dirEntry || dir->location >= dir->next ||
        gciso_entry(sIso, (int)dir->location, &isDir, &a, &b, &name) != 0) {
        return FALSE;
    }
    dirEntry->entryNum = dir->location;
    dirEntry->isDir = isDir ? TRUE : FALSE;
    dirEntry->name = name;
    dir->location = isDir ? b : dir->location + 1; // skip a subdirectory's contents
    return TRUE;
}

BOOL DVDCloseDir(DVDDir* dir)
{
    (void)dir;
    return TRUE;
}

BOOL DVDGetCurrentDir(char* path, u32 maxLength)
{
    (void)path;
    (void)maxLength;
    return FALSE;
}
BOOL DVDChangeDir(const char* dirName)
{
    (void)dirName;
    return FALSE;
}

// Everything below has no meaning for a disc image on an SD card.
BOOL DVDReadAbsAsyncPrio(DVDCommandBlock* block, void* addr, s32 length, s32 offset,
                         DVDCBCallback callback, s32 prio)
{
    (void)block; (void)addr; (void)length; (void)offset; (void)callback; (void)prio;
    return FALSE;
}

BOOL DVDPrepareStreamAsync(DVDFileInfo* fileInfo, u32 length, u32 offset, DVDCallback callback)
{
    (void)length; (void)offset;
    if (callback) {
        callback(0, fileInfo);
    }
    return TRUE;
}

void DVDResume() { }
void DVDReset() { }
void DVDPause() { }

BOOL DVDCancelAsync(DVDCommandBlock* block, DVDCBCallback callback)
{
    if (callback) {
        callback(0, block);
    }
    return TRUE;
}
s32 DVDCancel(DVDCommandBlock* block)
{
    (void)block;
    return 0;
}
s32 DVDChangeDisk(DVDCommandBlock* block, DVDDiskID* id)
{
    (void)block; (void)id;
    return 0;
}
BOOL DVDChangeDiskAsync(DVDCommandBlock* block, DVDDiskID* id, DVDCBCallback callback)
{
    (void)id;
    if (callback) {
        callback(0, block);
    }
    return TRUE;
}

s32 DVDGetCommandBlockStatus(const DVDCommandBlock* block)
{
    (void)block;
    return DVD_STATE_END;
}
s32 DVDGetDriveStatus() { return DVD_STATE_END; }
BOOL DVDSetAutoInvalidation(BOOL doAutoInval)
{
    (void)doAutoInval;
    return TRUE;
}
void* DVDGetFSTLocation() { return nullptr; }
s32 DVDGetTransferredSize(DVDFileInfo* fileInfo)
{
    (void)fileInfo;
    return 0;
}
BOOL DVDCheckDisk() { return TRUE; }
BOOL DVDCancelStreamAsync(DVDCommandBlock* block, DVDCBCallback callback)
{
    (void)block; (void)callback;
    return TRUE;
}
BOOL DVDCancelStream(DVDCommandBlock* block)
{
    (void)block;
    return TRUE;
}
s32 DVDSeekPrio(DVDFileInfo* fileInfo, s32 offset, s32 prio)
{
    (void)fileInfo; (void)offset; (void)prio;
    return 0;
}
BOOL DVDSeekAsyncPrio(DVDFileInfo* fileInfo, s32 offset, DVDCallback callback, s32 prio)
{
    (void)fileInfo; (void)offset; (void)callback; (void)prio;
    return FALSE;
}
BOOL DVDCancelAllAsync(DVDCBCallback callback)
{
    (void)callback;
    return TRUE;
}
s32 DVDCancelAll() { return 0; }
void DVDDumpWaitingQueue() { }

} // extern "C"
