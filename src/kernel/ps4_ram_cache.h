/*
 * ps4_ram_cache.h - In-memory Xbox Z: (/Cache) partition for PS4 (Orbis OS).
 *
 * Keeps Burnout 3's Xbox utility/cache partition (Z:\, Partition3/4/5) in fast
 * PS4 GDDR5 RAM instead of hitting the slow PS4 HDD, eliminating cache I/O
 * stalls and disk wear. Thread-safe, FATX case-insensitive, capped at 256 MB.
 */
#ifndef PS4_RAM_CACHE_H
#define PS4_RAM_CACHE_H

#if defined(__ORBIS__) || defined(PS4)

#include "platform/ps4_host.h"
#include <fnmatch.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#ifndef STATUS_DISK_FULL
#define STATUS_DISK_FULL ((NTSTATUS)0xC000007FL)
#endif

#define RAM_FILES_MAX    256
#define RAM_HANDLES_MAX  64
#define RAM_CAP_BYTES    (256ULL * 1024ULL * 1024ULL)

typedef struct {
    int      in_use;
    int      is_dir;
    int      unlinked;
    int      refcount;
    char     rel[MAX_PATH];     /* relative to /Cache, no leading/trailing '/' */
    uint8_t *data;
    size_t   size;
    size_t   cap;
    time_t   mtime;
} RamNode;

typedef struct {
    int      in_use;
    RamNode *node;
    size_t   pos;
    int      dir_idx;
    char     dir_pat[256];
} RamHandle;

static pthread_mutex_t s_ram_mu = PTHREAD_MUTEX_INITIALIZER;
static RamNode         s_ram_nodes[RAM_FILES_MAX];
static RamHandle       s_ram_handles[RAM_HANDLES_MAX];
static size_t          s_ram_used_bytes = 0;
static int             s_ram_inited = 0;
static int             s_ram_logged = 0;

static void ram_init_locked(void)
{
    if (s_ram_inited) return;
    s_ram_inited = 1;
    /* Slot 0 is always the /Cache root directory */
    memset(&s_ram_nodes[0], 0, sizeof(s_ram_nodes[0]));
    s_ram_nodes[0].in_use = 1;
    s_ram_nodes[0].is_dir = 1;
    s_ram_nodes[0].rel[0] = '\0';
    s_ram_nodes[0].mtime = time(NULL);
}

static int ram_is_handle(HANDLE h)
{
    uintptr_t p = (uintptr_t)h;
    uintptr_t lo = (uintptr_t)&s_ram_handles[0];
    uintptr_t hi = (uintptr_t)&s_ram_handles[RAM_HANDLES_MAX];
    if (p < lo || p >= hi) return 0;
    return ((p - lo) % sizeof(RamHandle)) == 0;
}

/* Returns 1 if host_path is /Cache or under /Cache/, filling normalized rel_out. */
static int ram_cache_match(const char *host_path, char *rel_out, size_t rel_sz)
{
    if (!host_path) return 0;
    const char *p = strstr(host_path, "/Cache");
    if (!p) return 0;
    const char *after = p + 6;
    if (*after != '\0' && *after != '/') return 0;

    while (*after == '/' || *after == '\\') after++;
    size_t n = 0;
    while (*after && n + 1 < rel_sz) {
        char c = (*after == '\\') ? '/' : *after;
        if (c == '/' && n > 0 && rel_out[n - 1] == '/') {
            after++;
            continue;
        }
        rel_out[n++] = c;
        after++;
    }
    while (n > 0 && rel_out[n - 1] == '/') n--;
    rel_out[n] = '\0';
    return 1;
}

static RamNode *ram_find_locked(const char *rel)
{
    for (int i = 0; i < RAM_FILES_MAX; i++) {
        if (s_ram_nodes[i].in_use && !s_ram_nodes[i].unlinked
                && strcasecmp(s_ram_nodes[i].rel, rel) == 0)
            return &s_ram_nodes[i];
    }
    return NULL;
}

static RamNode *ram_alloc_node_locked(const char *rel, int is_dir)
{
    for (int i = 1; i < RAM_FILES_MAX; i++) {
        if (!s_ram_nodes[i].in_use) {
            memset(&s_ram_nodes[i], 0, sizeof(s_ram_nodes[i]));
            s_ram_nodes[i].in_use = 1;
            s_ram_nodes[i].is_dir = is_dir;
            snprintf(s_ram_nodes[i].rel, sizeof(s_ram_nodes[i].rel), "%s", rel);
            s_ram_nodes[i].mtime = time(NULL);
            return &s_ram_nodes[i];
        }
    }
    return NULL;
}

static void ram_ensure_parents_locked(const char *rel)
{
    char tmp[MAX_PATH];
    snprintf(tmp, sizeof(tmp), "%s", rel);
    for (char *p = tmp; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (tmp[0] && !ram_find_locked(tmp))
                (void)ram_alloc_node_locked(tmp, 1);
            *p = '/';
        }
    }
}

static void ram_free_node_data_locked(RamNode *nd)
{
    if (nd->data) {
        free(nd->data);
        nd->data = NULL;
    }
    if (s_ram_used_bytes >= nd->cap)
        s_ram_used_bytes -= nd->cap;
    else
        s_ram_used_bytes = 0;
    nd->size = 0;
    nd->cap = 0;
}

static void ram_maybe_reap_locked(RamNode *nd)
{
    if (nd && nd != &s_ram_nodes[0] && nd->unlinked && nd->refcount <= 0) {
        ram_free_node_data_locked(nd);
        nd->in_use = 0;
    }
}

static int ram_reserve_locked(RamNode *nd, size_t need)
{
    if (need <= nd->cap) return 1;
    size_t new_cap = nd->cap ? nd->cap : 4096u;
    while (new_cap < need) {
        if (new_cap >= (1u << 28)) { new_cap = need; break; }
        new_cap <<= 1;
    }
    if (new_cap > RAM_CAP_BYTES) new_cap = need;
    size_t delta = new_cap - nd->cap;
    if (s_ram_used_bytes + delta > RAM_CAP_BYTES) {
        if (s_ram_used_bytes + (need - nd->cap) > RAM_CAP_BYTES)
            return 0;
        new_cap = need;
        delta = new_cap - nd->cap;
    }
    uint8_t *p = (uint8_t *)realloc(nd->data, new_cap);
    if (!p) return 0;
    nd->data = p;
    nd->cap = new_cap;
    s_ram_used_bytes += delta;
    return 1;
}

static RamHandle *ram_alloc_handle_locked(RamNode *nd)
{
    for (int i = 0; i < RAM_HANDLES_MAX; i++) {
        if (!s_ram_handles[i].in_use) {
            memset(&s_ram_handles[i], 0, sizeof(s_ram_handles[i]));
            s_ram_handles[i].in_use = 1;
            s_ram_handles[i].node = nd;
            s_ram_handles[i].dir_idx = -1;
            nd->refcount++;
            return &s_ram_handles[i];
        }
    }
    return NULL;
}

static NTSTATUS ram_create_file(
    const char *rel, PHANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    int want_dir = (CreateOptions & XBOX_FILE_DIRECTORY_FILE) != 0;
    pthread_mutex_lock(&s_ram_mu);
    ram_init_locked();
    if (!s_ram_logged) {
        s_ram_logged = 1;
        ps4_log("[PS4-RAMCACHE] Xbox Z: (/Cache) RAM cache ACTIVE (cap %llu MB)\n",
                (unsigned long long)(RAM_CAP_BYTES >> 20));
    }

    RamNode *nd = ram_find_locked(rel);
    int existed = (nd != NULL);
    ULONG info = 1; /* FILE_OPENED */

    if (existed) {
        if (CreateDisposition == XBOX_FILE_CREATE) {
            pthread_mutex_unlock(&s_ram_mu);
            return STATUS_OBJECT_NAME_COLLISION;
        }
        if (!nd->is_dir && (CreateDisposition == XBOX_FILE_SUPERSEDE
                            || CreateDisposition == XBOX_FILE_OVERWRITE
                            || CreateDisposition == XBOX_FILE_OVERWRITE_IF)) {
            nd->size = 0;
            nd->mtime = time(NULL);
            info = (CreateDisposition == XBOX_FILE_SUPERSEDE) ? 0 : 3;
        }
    } else {
        if (CreateDisposition == XBOX_FILE_OPEN || CreateDisposition == XBOX_FILE_OVERWRITE) {
            pthread_mutex_unlock(&s_ram_mu);
            if (IoStatusBlock) {
                IoStatusBlock->Status = STATUS_OBJECT_NAME_NOT_FOUND;
                IoStatusBlock->Information = 0;
            }
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        ram_ensure_parents_locked(rel);
        nd = ram_alloc_node_locked(rel, want_dir);
        if (!nd) {
            pthread_mutex_unlock(&s_ram_mu);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        info = 2; /* FILE_CREATED */
    }

    RamHandle *rh = ram_alloc_handle_locked(nd);
    if (!rh) {
        pthread_mutex_unlock(&s_ram_mu);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *FileHandle = (HANDLE)rh;
    pthread_mutex_unlock(&s_ram_mu);

    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = info;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS ram_read_file(
    HANDLE FileHandle, HANDLE Event, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID Buffer, ULONG Length, PLARGE_INTEGER ByteOffset)
{
    RamHandle *rh = (RamHandle *)FileHandle;
    pthread_mutex_lock(&s_ram_mu);
    if (!rh->in_use || !rh->node || rh->node->is_dir) {
        pthread_mutex_unlock(&s_ram_mu);
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }
    RamNode *nd = rh->node;
    size_t at = (ByteOffset && ByteOffset->QuadPart >= 0)
                ? (size_t)ByteOffset->QuadPart : rh->pos;
    if (at >= nd->size) {
        pthread_mutex_unlock(&s_ram_mu);
        IoStatusBlock->Information = 0;
        if (Length > 0) {
            IoStatusBlock->Status = STATUS_END_OF_FILE;
            return STATUS_END_OF_FILE;
        }
        IoStatusBlock->Status = STATUS_SUCCESS;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }
    size_t avail = nd->size - at;
    size_t n = Length < avail ? Length : avail;
    if (n > 0) {
        memcpy(Buffer, nd->data + at, n);
        rh->pos = at + n;
    }
    pthread_mutex_unlock(&s_ram_mu);

    IoStatusBlock->Information = (ULONG_PTR)n;
    IoStatusBlock->Status = STATUS_SUCCESS;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

static NTSTATUS ram_write_file(
    HANDLE FileHandle, HANDLE Event, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID Buffer, ULONG Length, PLARGE_INTEGER ByteOffset)
{
    RamHandle *rh = (RamHandle *)FileHandle;
    pthread_mutex_lock(&s_ram_mu);
    if (!rh->in_use || !rh->node || rh->node->is_dir) {
        pthread_mutex_unlock(&s_ram_mu);
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }
    RamNode *nd = rh->node;
    size_t at = (ByteOffset && ByteOffset->QuadPart >= 0)
                ? (size_t)ByteOffset->QuadPart : rh->pos;
    size_t end = at + (size_t)Length;
    if (end > nd->cap && !ram_reserve_locked(nd, end)) {
        pthread_mutex_unlock(&s_ram_mu);
        IoStatusBlock->Status = STATUS_DISK_FULL;
        IoStatusBlock->Information = 0;
        return STATUS_DISK_FULL;
    }
    if (at > nd->size)
        memset(nd->data + nd->size, 0, at - nd->size);
    if (Length > 0)
        memcpy(nd->data + at, Buffer, Length);
    if (end > nd->size)
        nd->size = end;
    rh->pos = end;
    nd->mtime = time(NULL);
    pthread_mutex_unlock(&s_ram_mu);

    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = (ULONG_PTR)Length;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

static NTSTATUS ram_close_handle(HANDLE Handle)
{
    RamHandle *rh = (RamHandle *)Handle;
    pthread_mutex_lock(&s_ram_mu);
    if (rh->in_use) {
        RamNode *nd = rh->node;
        rh->in_use = 0;
        rh->node = NULL;
        if (nd) {
            nd->refcount--;
            ram_maybe_reap_locked(nd);
        }
    }
    pthread_mutex_unlock(&s_ram_mu);
    return STATUS_SUCCESS;
}

static NTSTATUS ram_delete_path(const char *rel)
{
    pthread_mutex_lock(&s_ram_mu);
    ram_init_locked();
    RamNode *nd = ram_find_locked(rel);
    if (!nd || nd == &s_ram_nodes[0]) {
        pthread_mutex_unlock(&s_ram_mu);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    nd->unlinked = 1;
    ram_maybe_reap_locked(nd);
    pthread_mutex_unlock(&s_ram_mu);
    return STATUS_SUCCESS;
}

static ULONG ram_node_attrs(const RamNode *nd)
{
    return nd->is_dir ? XBOX_FILE_ATTRIBUTE_DIRECTORY : XBOX_FILE_ATTRIBUTE_NORMAL;
}

static NTSTATUS ram_query_info(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    RamHandle *rh = (RamHandle *)FileHandle;
    pthread_mutex_lock(&s_ram_mu);
    if (!rh->in_use || !rh->node) {
        pthread_mutex_unlock(&s_ram_mu);
        return STATUS_INVALID_HANDLE;
    }
    RamNode *nd = rh->node;
    size_t sz = nd->size;
    size_t pos = rh->pos;
    time_t mt = nd->mtime;
    int is_dir = nd->is_dir;
    ULONG attrs = ram_node_attrs(nd);
    pthread_mutex_unlock(&s_ram_mu);

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            unix_to_filetime(mt, 0, &info->CreationTime);
            unix_to_filetime(mt, 0, &info->LastAccessTime);
            unix_to_filetime(mt, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = attrs;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            info->EndOfFile.QuadPart = (LONGLONG)sz;
            info->AllocationSize.QuadPart = ((LONGLONG)sz + 4095LL) & ~4095LL;
            info->NumberOfLinks = 1;
            info->DeletePending = FALSE;
            info->Directory = is_dir ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            info->CurrentByteOffset.QuadPart = (LONGLONG)pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            unix_to_filetime(mt, 0, &info->CreationTime);
            unix_to_filetime(mt, 0, &info->LastAccessTime);
            unix_to_filetime(mt, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = (LONGLONG)sz;
            info->AllocationSize.QuadPart = ((LONGLONG)sz + 4095LL) & ~4095LL;
            info->FileAttributes = attrs;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            return STATUS_NOT_IMPLEMENTED;
    }
}

static NTSTATUS ram_set_info(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    RamHandle *rh = (RamHandle *)FileHandle;
    pthread_mutex_lock(&s_ram_mu);
    if (!rh->in_use || !rh->node) {
        pthread_mutex_unlock(&s_ram_mu);
        return STATUS_INVALID_HANDLE;
    }
    RamNode *nd = rh->node;
    switch (FileInformationClass) {
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            if (info->CurrentByteOffset.QuadPart < 0) {
                pthread_mutex_unlock(&s_ram_mu);
                return STATUS_INVALID_PARAMETER;
            }
            rh->pos = (size_t)info->CurrentByteOffset.QuadPart;
            break;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            size_t new_sz = info->EndOfFile.QuadPart > 0 ? (size_t)info->EndOfFile.QuadPart : 0;
            if (new_sz > nd->cap && !ram_reserve_locked(nd, new_sz)) {
                pthread_mutex_unlock(&s_ram_mu);
                return STATUS_DISK_FULL;
            }
            if (new_sz > nd->size)
                memset(nd->data + nd->size, 0, new_sz - nd->size);
            nd->size = new_sz;
            nd->mtime = time(NULL);
            break;
        }
        case XboxFileAllocationInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            size_t alloc_sz = info->EndOfFile.QuadPart > 0 ? (size_t)info->EndOfFile.QuadPart : 0;
            if (alloc_sz < nd->size)
                nd->size = alloc_sz;
            else if (alloc_sz > nd->cap)
                (void)ram_reserve_locked(nd, alloc_sz);
            break;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            if (info->DeleteFile && nd != &s_ram_nodes[0])
                nd->unlinked = 1;
            break;
        }
        case XboxFileBasicInformation:
            break;
        default:
            pthread_mutex_unlock(&s_ram_mu);
            return STATUS_NOT_IMPLEMENTED;
    }
    pthread_mutex_unlock(&s_ram_mu);
    IoStatusBlock->Status = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

static NTSTATUS ram_rename_handle(
    HANDLE FileHandle, PXBOX_OBJECT_ATTRIBUTES NewName, BOOLEAN ReplaceIfExists)
{
    RamHandle *rh = (RamHandle *)FileHandle;
    const char *name = get_xbox_path(NewName);
    if (!name || !*name) return STATUS_INVALID_PARAMETER;

    char dst_rel[MAX_PATH];
    pthread_mutex_lock(&s_ram_mu);
    if (!rh->in_use || !rh->node) {
        pthread_mutex_unlock(&s_ram_mu);
        return STATUS_INVALID_HANDLE;
    }
    RamNode *nd = rh->node;
    if (NewName->RootDirectory || (!strchr(name, '\\') && !strchr(name, ':'))) {
        const char *base_rel = "";
        char parent[MAX_PATH];
        parent[0] = '\0';
        if (NewName->RootDirectory && ram_is_handle(NewName->RootDirectory)) {
            RamHandle *rrh = (RamHandle *)NewName->RootDirectory;
            if (rrh->in_use && rrh->node) base_rel = rrh->node->rel;
        } else {
            const char *sl = strrchr(nd->rel, '/');
            if (sl) {
                size_t dl = (size_t)(sl - nd->rel);
                if (dl >= sizeof(parent)) dl = sizeof(parent) - 1;
                memcpy(parent, nd->rel, dl);
                parent[dl] = '\0';
                base_rel = parent;
            }
        }
        const char *leaf = (name[0] == '\\' || name[0] == '/') ? name + 1 : name;
        if (base_rel[0])
            snprintf(dst_rel, sizeof(dst_rel), "%s/%s", base_rel, leaf);
        else
            snprintf(dst_rel, sizeof(dst_rel), "%s", leaf);
        for (char *p = dst_rel; *p; p++)
            if (*p == '\\') *p = '/';
    } else {
        char host_dst[MAX_PATH];
        if (!xbox_translate_path(name, host_dst, MAX_PATH)
                || !ram_cache_match(host_dst, dst_rel, sizeof(dst_rel))) {
            pthread_mutex_unlock(&s_ram_mu);
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
    }

    if (strcasecmp(nd->rel, dst_rel) != 0) {
        RamNode *existing = ram_find_locked(dst_rel);
        if (existing) {
            if (!ReplaceIfExists) {
                pthread_mutex_unlock(&s_ram_mu);
                return STATUS_OBJECT_NAME_COLLISION;
            }
            existing->unlinked = 1;
            ram_maybe_reap_locked(existing);
        }
        ram_ensure_parents_locked(dst_rel);
        snprintf(nd->rel, sizeof(nd->rel), "%s", dst_rel);
        nd->mtime = time(NULL);
    }
    pthread_mutex_unlock(&s_ram_mu);
    return STATUS_SUCCESS;
}

static NTSTATUS ram_query_full_attrs(
    const char *rel, PXBOX_FILE_NETWORK_OPEN_INFORMATION info)
{
    pthread_mutex_lock(&s_ram_mu);
    ram_init_locked();
    RamNode *nd = ram_find_locked(rel);
    if (!nd) {
        pthread_mutex_unlock(&s_ram_mu);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    unix_to_filetime(nd->mtime, 0, &info->CreationTime);
    unix_to_filetime(nd->mtime, 0, &info->LastAccessTime);
    unix_to_filetime(nd->mtime, 0, &info->LastWriteTime);
    info->ChangeTime = info->LastWriteTime;
    info->EndOfFile.QuadPart = (LONGLONG)nd->size;
    info->AllocationSize.QuadPart = ((LONGLONG)nd->size + 4095LL) & ~4095LL;
    info->FileAttributes = ram_node_attrs(nd);
    pthread_mutex_unlock(&s_ram_mu);
    return STATUS_SUCCESS;
}

static NTSTATUS ram_query_volume(
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FsInformation,
    XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    if (FsInformationClass != XboxFileFsSizeInformation)
        return STATUS_NOT_IMPLEMENTED;
    PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
    info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
    info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
    ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
    pthread_mutex_lock(&s_ram_mu);
    ULONGLONG used = (ULONGLONG)s_ram_used_bytes;
    pthread_mutex_unlock(&s_ram_mu);
    ULONGLONG avail = used < RAM_CAP_BYTES ? (RAM_CAP_BYTES - used) : 0;
    info->TotalAllocationUnits.QuadPart = (LONGLONG)(RAM_CAP_BYTES / cs);
    info->AvailableAllocationUnits.QuadPart = (LONGLONG)(avail / cs);
    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
    return STATUS_SUCCESS;
}

static NTSTATUS ram_query_dir(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, PXBOX_ANSI_STRING FileName,
    BOOLEAN RestartScan)
{
    RamHandle *rh = (RamHandle *)FileHandle;
    pthread_mutex_lock(&s_ram_mu);
    if (!rh->in_use || !rh->node || !rh->node->is_dir) {
        pthread_mutex_unlock(&s_ram_mu);
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }
    if (RestartScan || rh->dir_idx < 0) {
        rh->dir_idx = 0;
        if (FileName && FileName->Buffer && FileName->Length > 0
                && !dirinfo_mask_is_all(FileName)) {
            USHORT n = FileName->Length;
            if (n >= sizeof(rh->dir_pat)) n = sizeof(rh->dir_pat) - 1;
            memcpy(rh->dir_pat, FileName->Buffer, n);
            rh->dir_pat[n] = '\0';
        } else {
            strcpy(rh->dir_pat, "*");
        }
    }

    const char *dir_rel = rh->node->rel;
    size_t dlen = strlen(dir_rel);
    char found_name[256];
    size_t found_sz = 0;
    time_t found_mt = 0;
    ULONG found_attrs = 0;
    int found = 0;

    while (rh->dir_idx < RAM_FILES_MAX) {
        RamNode *nd = &s_ram_nodes[rh->dir_idx++];
        if (!nd->in_use || nd->unlinked || nd == rh->node) continue;
        const char *leaf = NULL;
        if (dlen == 0) {
            if (strchr(nd->rel, '/') != NULL) continue;
            leaf = nd->rel;
        } else {
            if (strncasecmp(nd->rel, dir_rel, dlen) != 0 || nd->rel[dlen] != '/')
                continue;
            leaf = nd->rel + dlen + 1;
            if (strchr(leaf, '/') != NULL) continue;
        }
        if (fnmatch(rh->dir_pat, leaf, FNM_CASEFOLD) == 0) {
            snprintf(found_name, sizeof(found_name), "%s", leaf);
            found_sz = nd->size;
            found_mt = nd->mtime;
            found_attrs = ram_node_attrs(nd);
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&s_ram_mu);

    if (!found) {
        IoStatusBlock->Status = STATUS_NO_MORE_FILES;
        return STATUS_NO_MORE_FILES;
    }

    PXBOX_FILE_DIRECTORY_INFORMATION entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);
    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    unix_to_filetime(found_mt, 0, &entry->CreationTime);
    unix_to_filetime(found_mt, 0, &entry->LastAccessTime);
    unix_to_filetime(found_mt, 0, &entry->LastWriteTime);
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = (LONGLONG)found_sz;
    entry->AllocationSize.QuadPart = ((LONGLONG)found_sz + 4095LL) & ~4095LL;
    entry->FileAttributes = found_attrs;
    return dirinfo_finish(entry, Length, found_name, (int)strlen(found_name), IoStatusBlock);
}

#endif /* __ORBIS__ || PS4 */
#endif /* PS4_RAM_CACHE_H */
