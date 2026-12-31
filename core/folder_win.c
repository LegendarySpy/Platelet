// Reads folders on Windows. A folder's listing already holds every size, date and file number, so
// nothing in it has to be opened one by one.
#include <windows.h>
#include <winternl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "advapi32")
#pragma comment(lib, "ntdll")

enum { REC = 7, KIND_FILE = 1, KIND_FOLDER = 2, KIND_LINK = 3, REMOTE = 0x10, PACKED = 0x20 };

// UTF-8 to UTF-16. Names on disk may hold half a surrogate pair, which is kept as three bytes.
static size_t widen(const uint8_t *p, size_t n, wchar_t *out) {
    size_t k = 0;
    for (size_t i = 0; i < n;) {
        uint32_t c = p[i];
        size_t more = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
        if (more) c &= 0x3F >> more;
        i++;
        while (more-- && i < n) c = c << 6 | (p[i++] & 0x3F);
        if (c >= 0x10000) { out[k++] = (wchar_t)(0xD7C0 + (c >> 10)); c = 0xDC00 | (c & 0x3FF); }
        out[k++] = (wchar_t)c;
    }
    return k;
}

static size_t narrow(const wchar_t *p, size_t n, uint8_t *out) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = p[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && p[i + 1] >= 0xDC00 && p[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (p[++i] - 0xDC00u);
        if (c < 0x80) { out[k++] = (uint8_t)c; continue; }
        if (c < 0x800) out[k++] = (uint8_t)(0xC0 | c >> 6);
        else {
            if (c < 0x10000) out[k++] = (uint8_t)(0xE0 | c >> 12);
            else { out[k++] = (uint8_t)(0xF0 | c >> 18); out[k++] = (uint8_t)(0x80 | (c >> 12 & 0x3F)); }
            out[k++] = (uint8_t)(0x80 | (c >> 6 & 0x3F));
        }
        out[k++] = (uint8_t)(0x80 | (c & 0x3F));
    }
    return k;
}

// The path in the form that has no length limit. The caller frees it.
static wchar_t *full_path(const uint8_t *path, size_t n) {
    wchar_t *w = malloc((n + 10) * sizeof *w);
    if (!w) return NULL;
    size_t k = 0;
    if (n > 2 && path[0] == '\\' && path[1] == '\\') {
        if (path[2] != '?') { wcscpy(w, L"\\\\?\\UNC\\"); k = 8; path += 2; n -= 2; }
    } else if (n > 1 && path[1] == ':') { wcscpy(w, L"\\\\?\\"); k = 4; }
    size_t from = k;
    k += widen(path, n, w + k);
    for (size_t i = from; i < k; i++) if (w[i] == '/') w[i] = '\\';
    if (k && w[k - 1] == ':') w[k++] = '\\';
    w[k] = 0;
    return w;
}

// An administrator may read every folder, but only after asking.
static BOOL CALLBACK read_all(PINIT_ONCE once, void *arg, void **ctx) {
    (void)once; (void)arg; (void)ctx;
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token)) return TRUE;
    TOKEN_PRIVILEGES want = { .PrivilegeCount = 1, .Privileges[0].Attributes = SE_PRIVILEGE_ENABLED };
    if (LookupPrivilegeValueW(NULL, L"SeBackupPrivilege", &want.Privileges[0].Luid))
        AdjustTokenPrivileges(token, FALSE, &want, 0, NULL, NULL);
    CloseHandle(token);
    return TRUE;
}

// Opens a folder for plat_folder_next. Answers 0 and the reason when it can't be read.
uint64_t plat_folder_open(const uint8_t *path, size_t n, uint64_t *error) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, read_all, NULL, NULL);
    wchar_t *w = full_path(path, n);
    if (!w) { *error = ERROR_OUTOFMEMORY; return 0; }
    // A link that has taken the folder's place since is opened itself, and so has nothing in it.
    HANDLE h = CreateFileW(w, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) { *error = GetLastError(); return 0; }
    return (uint64_t)(uintptr_t)h;
}

void plat_folder_close(uint64_t folder) { CloseHandle((HANDLE)(uintptr_t)folder); }

static HANDLE open_in(HANDLE folder, WCHAR *name, USHORT bytes) {
    UNICODE_STRING s = { .Length = bytes, .MaximumLength = bytes, .Buffer = name };
    OBJECT_ATTRIBUTES at;
    InitializeObjectAttributes(&at, &s, 0, folder, NULL);
    IO_STATUS_BLOCK io;
    HANDLE h;
    NTSTATUS st = NtOpenFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &at, &io, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             0x00200000 /* FILE_OPEN_REPARSE_POINT */ | 0x20 /* FILE_SYNCHRONOUS_IO_NONALERT */);
    return st >= 0 ? h : NULL;
}

// Reads the next part of a folder: seven numbers for each entry (where its name starts, the name's
// length, kind and marks, size, space on the disk, file number, date). With `links` every file is
// opened to count its names; otherwise that count is 1. The count is in the kind's upper half.
// Answers how many entries, 0 at the end, or a negative reason.
int64_t plat_folder_next(uint64_t folder, bool links, uint8_t *raw, size_t raw_n, uint64_t *recs, size_t recs_n, uint8_t *names, size_t names_n) {
    HANDLE dir = (HANDLE)(uintptr_t)folder;
    int64_t count = 0;
    while (!count) {
        if (!GetFileInformationByHandleEx(dir, FileIdBothDirectoryInfo, raw, (DWORD)raw_n)) {
            DWORD why = GetLastError();
            return why == ERROR_NO_MORE_FILES ? 0 : -(int64_t)why;
        }
        size_t used = 0;
        for (uint8_t *p = raw;;) {
            FILE_ID_BOTH_DIR_INFO *e = (void *)p;
            size_t len = e->FileNameLength / sizeof(WCHAR);
            bool dots = e->FileName[0] == '.' && (len == 1 || (len == 2 && e->FileName[1] == '.'));
            if (!dots && (size_t)(count + 1) * REC <= recs_n && used + len * 3 <= names_n) {
                DWORD a = e->FileAttributes;
                // EaSize holds the kind of link when there is one. Files kept in the cloud are
                // marked in the same way but are not links.
                bool link = (a & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(e->EaSize);
                bool folder_like = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
                uint64_t kind = link ? KIND_LINK : folder_like ? KIND_FOLDER : KIND_FILE;
                uint64_t size = kind == KIND_FILE ? (uint64_t)e->EndOfFile.QuadPart : 0;
                uint64_t space = kind == KIND_FILE ? (uint64_t)e->AllocationSize.QuadPart : 0;
                uint64_t mark = kind, count_of_names = 1;
                if (a & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) mark |= REMOTE;
                bool odd = (a & (FILE_ATTRIBUTE_COMPRESSED | FILE_ATTRIBUTE_SPARSE_FILE)) != 0;
                if (a & FILE_ATTRIBUTE_COMPRESSED) mark |= PACKED;
                if (kind == KIND_FILE && (links || odd)) {
                    HANDLE h = open_in(dir, e->FileName, (USHORT)e->FileNameLength);
                    if (h) {
                        FILE_STANDARD_INFO s;
                        FILE_COMPRESSION_INFO c;
                        // A listing can lag behind a file that is open or has other names.
                        if (links && GetFileInformationByHandleEx(h, FileStandardInfo, &s, sizeof s)) {
                            count_of_names = s.NumberOfLinks;
                            size = (uint64_t)s.EndOfFile.QuadPart;
                            space = (uint64_t)s.AllocationSize.QuadPart;
                        }
                        if (odd && GetFileInformationByHandleEx(h, FileCompressionInfo, &c, sizeof c)) space = (uint64_t)c.CompressedFileSize.QuadPart;
                        CloseHandle(h);
                    }
                }
                uint64_t *r = recs + count * REC;
                r[0] = used;
                r[1] = narrow(e->FileName, len, names + used);
                r[2] = mark | count_of_names << 32;
                r[3] = size;
                r[4] = space;
                r[5] = (uint64_t)e->FileId.QuadPart;
                r[6] = (uint64_t)(e->LastWriteTime.QuadPart / 10000000 - 11644473600);
                used += r[1];
                count++;
            }
            if (!e->NextEntryOffset) break;
            p += e->NextEntryOffset;
        }
    }
    return count;
}

// Whether files on the volume at `path` can have several names.
bool plat_folder_links(const uint8_t *path, size_t n) {
    wchar_t *w = full_path(path, n), root[MAX_PATH + 1];
    DWORD flags = 0;
    bool ok = w && GetVolumePathNameW(w, root, MAX_PATH) && GetVolumeInformationW(root, NULL, 0, NULL, NULL, &flags, NULL, 0);
    free(w);
    return ok && (flags & FILE_SUPPORTS_HARD_LINKS);
}

// The window's side answers this. A program without a window has no one to tell.
void plat_news(void);
void plat_no_news(void) {}
#pragma comment(linker, "/alternatename:plat_news=plat_no_news")
