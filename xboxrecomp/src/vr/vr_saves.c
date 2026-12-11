/*
 * vr_saves.c -- the VR menu's SAVES page: the title's saves on the hard
 * disk, listed by name; one deleted to a folder it can be restored from;
 * all of them backed up to a dated folder and restored from one.
 *
 * A title's saves are E:\UDATA\<title id>\<folder>, each folder holding
 * SaveMeta.xbx (UTF-16, "Name=<the name the dashboard shows>"), the save's
 * image and the title's own files; beside them the title's TitleMeta.xbx
 * and TitleImage.xbx. E: is \Device\Harddisk0\Partition1, which the kernel
 * puts in hdd_dir or the game's folder (xbox_translate_path). What is kept
 * aside goes beside UDATA, in E:\VRSAVES\<title id>\:
 *
 *   deleted\<yyyymmdd-hhmmss>_<folder>   a deleted save, as it was
 *   backups\<yyyy-mm-dd_hhmmss>\         the whole UDATA\<title id> then
 *
 * Nothing here knows a title's own files. A save's folder name comes from
 * XAPI (XCreateSaveGame, from the save's name), so a save is put back in
 * the folder it came from, and none is copied under another name here:
 * that would need the title's naming and, for a title that signs its
 * files, its signature.
 *
 * Small files, a few at a time, so it is done there and then, on the
 * frame that asks.
 */
#include "vr_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config/recomp_config.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define SAVES_PATH 1024

static VrSavesHostPath g_host_path;     /* vr_saves_set_host_path */

void vr_saves_set_host_path(VrSavesHostPath fn)
{
    g_host_path = fn;
}

static struct {
    int     scanned, ok;
    char    live[SAVES_PATH];           /* E:\UDATA\<title id>, on the host */
    char    keep[SAVES_PATH];           /* E:\VRSAVES\<title id> */
    char    keep_root[SAVES_PATH];      /* E:\VRSAVES */
    VrSave  list[3][VR_SAVES_MAX];
    int     n[3];
} G;

/* ── the host's files, by UTF-8 paths ─────────────────────────────────── */

typedef void (*fs_each_fn)(void *ctx, const char *name, int is_dir, long long mtime);

#ifdef _WIN32
static int wide(const char *p, WCHAR *w, int n)
{
    return MultiByteToWideChar(CP_UTF8, 0, p, -1, w, n) > 0;
}

static long long ft_secs(FILETIME ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (long long)(u.QuadPart / 10000000ULL) - 11644473600LL;
}

static int fs_list(const char *dir, fs_each_fn fn, void *ctx)
{
    WCHAR w[SAVES_PATH];
    char pat[SAVES_PATH], name[MAX_PATH * 3];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    snprintf(pat, sizeof pat, "%s\\*", dir);
    if (!wide(pat, w, SAVES_PATH) || (h = FindFirstFileW(w, &fd)) == INVALID_HANDLE_VALUE)
        return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, (int)sizeof name, NULL, NULL) <= 0)
            continue;
        fn(ctx, name, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, ft_secs(fd.ftLastWriteTime));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return 1;
}

static int fs_mkdir(const char *p)
{
    WCHAR w[SAVES_PATH];
    return wide(p, w, SAVES_PATH) && (CreateDirectoryW(w, NULL) || GetLastError() == ERROR_ALREADY_EXISTS);
}

static int fs_exists(const char *p)
{
    WCHAR w[SAVES_PATH];
    return wide(p, w, SAVES_PATH) && GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
}

static int fs_move(const char *from, const char *to)
{
    WCHAR a[SAVES_PATH], b[SAVES_PATH];
    return wide(from, a, SAVES_PATH) && wide(to, b, SAVES_PATH) && MoveFileExW(a, b, 0);
}

static int fs_copy(const char *from, const char *to)
{
    WCHAR a[SAVES_PATH], b[SAVES_PATH];
    return wide(from, a, SAVES_PATH) && wide(to, b, SAVES_PATH) && CopyFileW(a, b, TRUE);
}

static int fs_unlink(const char *p)
{
    WCHAR w[SAVES_PATH];
    return wide(p, w, SAVES_PATH) && DeleteFileW(w);
}

static int fs_rmdir(const char *p)
{
    WCHAR w[SAVES_PATH];
    return wide(p, w, SAVES_PATH) && RemoveDirectoryW(w);
}

static FILE *fs_open(const char *p)
{
    WCHAR w[SAVES_PATH];
    return wide(p, w, SAVES_PATH) ? _wfopen(w, L"rb") : NULL;
}

#define SEP "\\"
#else
static int fs_list(const char *dir, fs_each_fn fn, void *ctx)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        char p[SAVES_PATH];
        struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (stat(p, &st) != 0)
            continue;
        fn(ctx, e->d_name, S_ISDIR(st.st_mode), (long long)st.st_mtime);
    }
    closedir(d);
    return 1;
}

static int fs_mkdir(const char *p) { return mkdir(p, 0775) == 0 || errno == EEXIST; }
static int fs_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
static int fs_move(const char *from, const char *to) { return !fs_exists(to) && rename(from, to) == 0; }
static int fs_unlink(const char *p) { return unlink(p) == 0; }
static int fs_rmdir(const char *p) { return rmdir(p) == 0; }
static FILE *fs_open(const char *p) { return fopen(p, "rb"); }

static int fs_copy(const char *from, const char *to)
{
    FILE *a, *b;
    char buf[16384];
    size_t got;
    int ok = 1;

    if (fs_exists(to) || !(a = fopen(from, "rb")))
        return 0;
    if (!(b = fopen(to, "wb"))) {
        fclose(a);
        return 0;
    }
    while ((got = fread(buf, 1, sizeof buf, a)) > 0)
        if (fwrite(buf, 1, got, b) != got) {
            ok = 0;
            break;
        }
    if (ferror(a))
        ok = 0;
    fclose(a);
    if (fclose(b) != 0)
        ok = 0;
    return ok;
}

#define SEP "/"
#endif

/* A folder's files and folders, by name (a few levels at most: a save's
 * folder holds files, the title's folder save folders). */
#define FS_NAMES 160
typedef struct { int n; char name[FS_NAMES][64]; int dir[FS_NAMES]; long long t[FS_NAMES]; } FsNames;

static void names_add(void *ctx, const char *name, int is_dir, long long mtime)
{
    FsNames *f = (FsNames *)ctx;
    if (f->n >= FS_NAMES || strlen(name) >= sizeof f->name[0])
        return;
    snprintf(f->name[f->n], sizeof f->name[0], "%s", name);
    f->dir[f->n] = is_dir;
    f->t[f->n] = mtime;
    f->n++;
}

static int tree_copy(const char *from, const char *to, int depth)
{
    FsNames *f;
    int i, ok;

    if (depth > 4 || !fs_mkdir(to) || !(f = (FsNames *)calloc(1, sizeof *f)))
        return 0;
    ok = fs_list(from, names_add, f);
    for (i = 0; ok && i < f->n; i++) {
        char a[SAVES_PATH], b[SAVES_PATH];
        snprintf(a, sizeof a, "%s" SEP "%s", from, f->name[i]);
        snprintf(b, sizeof b, "%s" SEP "%s", to, f->name[i]);
        ok = f->dir[i] ? tree_copy(a, b, depth + 1) : fs_copy(a, b);
        if (!ok)
            fprintf(stderr, "[VR] saves: could not copy %s to %s\n", a, b);
    }
    free(f);
    return ok;
}

static int tree_remove(const char *dir, int depth)
{
    FsNames *f;
    int i, ok;

    if (depth > 4 || !(f = (FsNames *)calloc(1, sizeof *f)))
        return 0;
    ok = fs_list(dir, names_add, f);
    for (i = 0; ok && i < f->n; i++) {
        char p[SAVES_PATH];
        snprintf(p, sizeof p, "%s" SEP "%s", dir, f->name[i]);
        ok = f->dir[i] ? tree_remove(p, depth + 1) : fs_unlink(p);
    }
    free(f);
    return ok && fs_rmdir(dir);
}

/* ── the lists ────────────────────────────────────────────────────────── */

/* SaveMeta.xbx's Name, as ASCII (others '?'). */
static void meta_name(const char *dir, char *out, size_t n)
{
    char p[SAVES_PATH];
    unsigned char b[512];
    size_t got, i, k = 0;
    char line[256];
    FILE *f;

    out[0] = 0;
    snprintf(p, sizeof p, "%s" SEP "SaveMeta.xbx", dir);
    if (!(f = fs_open(p)))
        return;
    got = fread(b, 1, sizeof b, f);
    fclose(f);
    i = got >= 2 && b[0] == 0xFF && b[1] == 0xFE ? 2 : 0;
    for (; i + 1 < got; i += 2) {
        unsigned c = b[i] | (unsigned)b[i + 1] << 8;
        if (c == '\r' || c == '\n' || k + 1 >= sizeof line) {
            line[k] = 0;
            if (!strncmp(line, "Name=", 5)) {
                snprintf(out, n, "%s", line + 5);
                return;
            }
            k = 0;
            continue;
        }
        line[k++] = c >= 32 && c < 127 ? (char)c : '?';
    }
    line[k] = 0;
    if (!strncmp(line, "Name=", 5))
        snprintf(out, n, "%s", line + 5);
}

/* The newest of a folder's files: when the save was last written. */
static long long newest(const char *dir, int *files)
{
    FsNames *f = (FsNames *)calloc(1, sizeof *f);
    long long t = 0;
    int i;

    *files = 0;
    if (!f)
        return 0;
    fs_list(dir, names_add, f);
    for (i = 0; i < f->n; i++)
        if (!f->dir[i]) {
            (*files)++;
            if (f->t[i] > t)
                t = f->t[i];
        }
    free(f);
    return t;
}

static long long stamp_secs(const char *s)
{
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    /* yyyymmdd-hhmmss or yyyy-mm-dd_hhmmss */
    if (sscanf(s, "%4d%2d%2d-%2d%2d%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
               &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6 &&
        sscanf(s, "%4d-%2d-%2d_%2d%2d%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
               &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6)
        return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    tm.tm_isdst = -1;
    return (long long)mktime(&tm);
}

static void stamp_now(char *out, size_t n, int dashes)
{
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    if (!tm) {
        snprintf(out, n, "%lld", (long long)now);
        return;
    }
    strftime(out, n, dashes ? "%Y-%m-%d_%H%M%S" : "%Y%m%d-%H%M%S", tm);
}

static int by_name(const void *a, const void *b)
{
    return strcmp(((const VrSave *)a)->name, ((const VrSave *)b)->name);
}

static int by_folder_desc(const void *a, const void *b)
{
    return strcmp(((const VrSave *)b)->folder, ((const VrSave *)a)->folder);
}

static void scan_list(int which, const char *dir)
{
    FsNames *f = (FsNames *)calloc(1, sizeof *f);
    int i;

    G.n[which] = 0;
    if (!f)
        return;
    fs_list(dir, names_add, f);
    for (i = 0; i < f->n && G.n[which] < VR_SAVES_MAX; i++) {
        VrSave *s = &G.list[which][G.n[which]];
        char p[SAVES_PATH];
        if (!f->dir[i])
            continue;
        memset(s, 0, sizeof *s);
        snprintf(s->folder, sizeof s->folder, "%.47s", f->name[i]);
        snprintf(p, sizeof p, "%s" SEP "%s", dir, f->name[i]);
        if (which == VR_SAVES_BACKUPS) {
            FsNames *g = (FsNames *)calloc(1, sizeof *g);
            int k;
            if (g) {
                fs_list(p, names_add, g);
                for (k = 0; k < g->n; k++)
                    s->count += g->dir[k];
                free(g);
            }
            s->when = stamp_secs(s->folder);
        } else {
            const char *id = which == VR_SAVES_DELETED && strchr(s->folder, '_') ? strchr(s->folder, '_') + 1
                                                                                  : s->folder;
            snprintf(s->id, sizeof s->id, "%.15s", id);
            meta_name(p, s->name, sizeof s->name);
            s->when = newest(p, &s->count);
            if (which == VR_SAVES_DELETED)
                s->deleted = stamp_secs(s->folder);
        }
        G.n[which]++;
    }
    free(f);
    qsort(G.list[which], (size_t)G.n[which], sizeof(VrSave), which == VR_SAVES_LIVE ? by_name : by_folder_desc);
}

/* The host folders, from the kernel's rules, once (once the title has
 * started: its id and the translation are there by then). */
static int saves_where(void)
{
    char xp[96];
    uint32_t id = recomp_config_title_id();
    static int done;

    if (done)
        return G.ok;
    if (!id || !g_host_path)
        return 0;
    done = 1;
    snprintf(xp, sizeof xp, "\\Device\\Harddisk0\\Partition1\\UDATA\\%08x", id);
    if (!g_host_path(xp, G.live, sizeof G.live))
        return 0;
    snprintf(xp, sizeof xp, "\\Device\\Harddisk0\\Partition1\\VRSAVES");
    if (!g_host_path(xp, G.keep, sizeof G.keep))
        return 0;
    snprintf(G.keep_root, sizeof G.keep_root, "%s", G.keep);
    {
        size_t len = strlen(G.keep);
        snprintf(G.keep + len, sizeof G.keep - len, SEP "%08x", id);
    }
    G.ok = 1;
    fprintf(stderr, "[VR] saves: %s (kept aside in %s)\n", G.live, G.keep);
    return 1;
}

static void keep_dir(char *out, size_t n, const char *sub)
{
    fs_mkdir(G.keep_root);  /* E:\VRSAVES, then E:\VRSAVES\<title id> */
    fs_mkdir(G.keep);
    snprintf(out, n, "%s" SEP "%s", G.keep, sub);
}

int vr_saves_scan(void)
{
    char p[SAVES_PATH];

    G.n[0] = G.n[1] = G.n[2] = 0;
    if (!saves_where())
        return 0;
    scan_list(VR_SAVES_LIVE, G.live);
    snprintf(p, sizeof p, "%s" SEP "deleted", G.keep);
    scan_list(VR_SAVES_DELETED, p);
    snprintf(p, sizeof p, "%s" SEP "backups", G.keep);
    scan_list(VR_SAVES_BACKUPS, p);
    G.scanned = 1;
    return 1;
}

int vr_saves_count(int which)
{
    return which >= 0 && which < 3 ? G.n[which] : 0;
}

const VrSave *vr_saves_get(int which, int i)
{
    return which >= 0 && which < 3 && i >= 0 && i < G.n[which] ? &G.list[which][i] : NULL;
}

/* ── what the page does ───────────────────────────────────────────────── */

int vr_saves_delete(int i)
{
    const VrSave *s = vr_saves_get(VR_SAVES_LIVE, i);
    char from[SAVES_PATH], to[SAVES_PATH], dir[SAVES_PATH], stamp[24];
    int ok;

    if (!s || !G.ok)
        return 0;
    snprintf(from, sizeof from, "%s" SEP "%s", G.live, s->folder);
    keep_dir(dir, sizeof dir, "deleted");
    fs_mkdir(dir);
    stamp_now(stamp, sizeof stamp, 0);
    snprintf(to, sizeof to, "%s" SEP "%s_%s", dir, stamp, s->folder);
    ok = fs_move(from, to);
    fprintf(stderr, "[VR] saves: %s (%s) %s\n", s->name, s->folder,
            ok ? "deleted (kept aside, can be restored)" : "could not be moved aside");
    vr_saves_scan();
    return ok;
}

int vr_saves_undelete(int i)
{
    const VrSave *s = vr_saves_get(VR_SAVES_DELETED, i);
    char from[SAVES_PATH], to[SAVES_PATH], dir[SAVES_PATH];
    int ok;

    if (!s || !G.ok)
        return 0;
    snprintf(to, sizeof to, "%s" SEP "%s", G.live, s->id);
    if (fs_exists(to)) {
        fprintf(stderr, "[VR] saves: %s not restored: its folder %s is in use\n", s->name, s->id);
        return -1;
    }
    keep_dir(dir, sizeof dir, "deleted");
    snprintf(from, sizeof from, "%s" SEP "%s", dir, s->folder);
    fs_mkdir(G.live);
    ok = fs_move(from, to);
    fprintf(stderr, "[VR] saves: %s (%s) %s\n", s->name, s->id, ok ? "restored" : "could not be restored");
    vr_saves_scan();
    return ok;
}

int vr_saves_backup(void)
{
    char dir[SAVES_PATH], to[SAVES_PATH], stamp[24];
    int ok, k;

    if (!G.ok || !fs_exists(G.live))
        return 0;
    keep_dir(dir, sizeof dir, "backups");
    fs_mkdir(dir);
    stamp_now(stamp, sizeof stamp, 1);
    snprintf(to, sizeof to, "%s" SEP "%s", dir, stamp);
    for (k = 2; fs_exists(to) && k < 10; k++)       /* twice in a second */
        snprintf(to, sizeof to, "%s" SEP "%s-%d", dir, stamp, k);
    ok = tree_copy(G.live, to, 0);
    fprintf(stderr, "[VR] saves: backed up to %s: %s\n", to, ok ? "done" : "FAILED");
    vr_saves_scan();
    return ok;
}

/* COLLECT LOGS (ABOUT): what to send with a report of a problem, in one new
 * folder beside the logs: the log now and the last run's, every crash
 * report, the switches file and the VR menu's choices. */
static void collect_one(void *ctx, const char *name, int is_dir, long long mtime)
{
    const char *to = (const char *)ctx;
    char dst[SAVES_PATH];

    (void)mtime;
    if (is_dir || strncmp(name, "crash_", 6) || !strstr(name, ".txt"))
        return;
    snprintf(dst, sizeof dst, "%s" SEP "%s", to, name);
    fs_copy(name, dst);
}

int vr_saves_collect_logs(char *dir, size_t n)
{
    static const char *const files[] = { "xboxrecomp.log", "xboxrecomp.1.log", "recomp_env.txt" };
    char to[SAVES_PATH], dst[SAVES_PATH], src[SAVES_PATH], user[SAVES_PATH], stamp[24];
    FsNames *got;
    int k, copied = 0;

    fs_mkdir("reports");
    stamp_now(stamp, sizeof stamp, 1);
    snprintf(to, sizeof to, "reports" SEP "%s", stamp);
    if (!fs_mkdir(to))
        return 0;
    for (k = 0; k < (int)(sizeof files / sizeof files[0]); k++) {
        snprintf(dst, sizeof dst, "%s" SEP "%s", to, files[k]);
        copied += fs_copy(files[k], dst);
    }
    fs_list(".", collect_one, to);
    if (recomp_config_user_dir(user, sizeof user)) {
        snprintf(src, sizeof src, "%s" SEP "vr_menu.conf", user);
        snprintf(dst, sizeof dst, "%s" SEP "vr_menu.conf", to);
        copied += fs_copy(src, dst);
    }
    /* What is there now, crash reports included. */
    if ((got = (FsNames *)calloc(1, sizeof *got)) != NULL) {
        fs_list(to, names_add, got);
        copied = got->n;
        free(got);
    }
    snprintf(dir, n, "reports/%s", stamp);
    fprintf(stderr, "[VR] collect logs: %d file(s) in %s\n", copied, to);
    return copied;
}

int vr_saves_restore(int i)
{
    const VrSave *b = vr_saves_get(VR_SAVES_BACKUPS, i);
    char from[SAVES_PATH], dir[SAVES_PATH], folder[sizeof b->folder];
    int ok;

    if (!b || !G.ok)
        return 0;
    snprintf(folder, sizeof folder, "%s", b->folder);  /* the list changes below */
    keep_dir(dir, sizeof dir, "backups");
    snprintf(from, sizeof from, "%s" SEP "%s", dir, folder);
    /* What is there now first, so the restore can be undone; nothing is
     * removed unless that worked. */
    if (fs_exists(G.live)) {
        if (!vr_saves_backup()) {
            fprintf(stderr, "[VR] saves: not restored: what is there now could not be backed up\n");
            return 0;
        }
        if (!tree_remove(G.live, 0)) {
            fprintf(stderr, "[VR] saves: not restored: %s could not be cleared\n", G.live);
            vr_saves_scan();
            return 0;
        }
    }
    ok = tree_copy(from, G.live, 0);
    fprintf(stderr, "[VR] saves: backup %s restored: %s\n", folder, ok ? "done" : "FAILED");
    vr_saves_scan();
    return ok;
}

/* ── for a title's own pages (xbox_vr.h) ──────────────────────────────────
 *
 * A title that lists its own saves on a page of its own (TimeSplitters 2's
 * MapMaker maps, each a save) finds them here, deletes one as this page
 * does (aside, restorable from it), and keeps copies where the player can
 * reach them. Called from the title's thread, at a press. */

int xbox_vr_saves_dir(char *out, size_t n)
{
    if (!out || !saves_where())
        return 0;
    snprintf(out, n, "%s", G.live);
    return 1;
}

int xbox_vr_saves_trash(const char *folder)
{
    char from[SAVES_PATH], to[SAVES_PATH], dir[SAVES_PATH], stamp[24];
    int ok;

    if (!folder || !*folder || strchr(folder, '/') || strchr(folder, '\\') || strstr(folder, "..") ||
        !saves_where())
        return 0;
    snprintf(from, sizeof from, "%s" SEP "%s", G.live, folder);
    if (!fs_exists(from))
        return 0;
    keep_dir(dir, sizeof dir, "deleted");
    fs_mkdir(dir);
    stamp_now(stamp, sizeof stamp, 0);
    snprintf(to, sizeof to, "%s" SEP "%s_%s", dir, stamp, folder);
    ok = fs_move(from, to);
    fprintf(stderr, "[VR] saves: %s %s\n", folder,
            ok ? "deleted (kept aside, can be restored)" : "could not be moved aside");
    if (G.scanned)
        vr_saves_scan();
    return ok;
}

int xbox_vr_player_dir(const char *sub, char *out, size_t n)
{
    char root[SAVES_PATH], p[SAVES_PATH];
    int k;

    if (!sub || !out)
        return 0;
    for (k = 0; k < 3; k++) {
        const char *e = NULL;
        root[0] = 0;
        if (k == 0) {
#if defined(__ANDROID__)
            e = getenv("EXTERNAL_STORAGE");
            snprintf(root, sizeof root, "%s", e && *e ? e : "/storage/emulated/0");
#elif defined(_WIN32)
            e = getenv("USERPROFILE");
            if (e && *e)
                snprintf(root, sizeof root, "%s\\Documents", e);
#else
            e = getenv("HOME");
            if (e && *e)
                snprintf(root, sizeof root, "%s/Documents", e);
#endif
        } else if (k == 1) {
            if (!recomp_config_user_dir(root, sizeof root))
                root[0] = 0;
        }
        if (!root[0])
            continue;
        snprintf(p, sizeof p, "%s" SEP "%s", root, sub);
        {
            char *c;
            for (c = p + strlen(root); *c; c++)
                if (*c == '/' || *c == '\\')
                    *c = SEP[0];
        }
        if (recomp_make_dirs(p)) {
            /* Writable? (shared storage without the permission is not.) */
            char probe[SAVES_PATH + 16];
            FILE *f;
            snprintf(probe, sizeof probe, "%s" SEP ".probe", p);
            if ((f = (FILE *)xbox_vr_files_open(probe, "wb")) != NULL) {
                fclose(f);
                fs_unlink(probe);
                snprintf(out, n, "%s", p);
                return 1;
            }
        }
    }
    return 0;
}

int xbox_vr_files_list(const char *dir, xbox_vr_file_fn fn, void *ctx)
{
    return dir && fn ? fs_list(dir, (fs_each_fn)fn, ctx) : 0;
}

void *xbox_vr_files_open(const char *path, const char *mode)
{
    if (!path || !mode)
        return NULL;
#ifdef _WIN32
    {
        WCHAR w[SAVES_PATH], m[8];
        int i;
        for (i = 0; mode[i] && i < 7; i++)
            m[i] = (WCHAR)mode[i];
        m[i] = 0;
        return wide(path, w, SAVES_PATH) ? (void *)_wfopen(w, m) : NULL;
    }
#else
    return fopen(path, mode);
#endif
}

int xbox_vr_files_remove(const char *path)
{
    return path ? fs_unlink(path) : 0;
}
