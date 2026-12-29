/*
 * android_main.c - the title's entry on Android.
 *
 * A title is libmain.so there, loaded by SDL's Java activity, which calls
 * SDL_main on a thread of its own. The title's main.c is not changed: its
 * main() is compiled as recomp_title_main (cmake/android.cmake), and this
 * file gives it what a desktop process would already have.
 *
 *   - Output. An app's stdout and stderr go nowhere, so both are sent down a
 *     pipe to logcat (tag "xboxrecomp") and to xboxrecomp.log in the app's
 *     files folder, which `adb pull` can fetch. The logs of the five runs
 *     before are kept beside it, xboxrecomp.1.log the last (keep_logs).
 *   - Switches. An app has no environment to start it with, so the RECOMP_*
 *     switches are read from recomp_env.txt in the same folder, one
 *     KEY=VALUE a line (# starts a comment); `adb push` puts one there.
 *   - Folders. The game in <files>/game unless SetupActivity found it
 *     elsewhere (RECOMP_GAME_DIR, set before this runs), the per-user folder
 *     (settings, saves, caches) in <files>/user and E: in <files>/hdd,
 *     unless the file names others.
 *
 * <files> is the app's own external folder,
 * /storage/emulated/0/Android/data/<package>/files: it needs no permission,
 * adb can reach it, and uninstalling the app deletes it.
 */
#if defined(__ANDROID__)

#include <SDL3/SDL.h>
#include <jni.h>
#define SDL_MAIN_HANDLED   /* SDL_main is defined here, by hand */
#include <SDL3/SDL_main.h>
#include <android/log.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <time.h>
#include "recomp_config.h"
#include "platform/recomp_fault.h"
#include "hle_settings.h"
#include "touch_controls.h"
#include "platform/host_main.h"
#include "vr/vr_engine.h"

/* The title's main(), renamed where its main.c is compiled: in this library,
 * or, when the title is a library of its own (XBOXRECOMP_SPLIT_TITLE),
 * found in it when it is loaded (android_title.c). */
#if defined(XBOXRECOMP_SPLIT_TITLE)
int (*android_title_load(const char *path))(int, char **);
#else
extern int recomp_title_main(int argc, char **argv);
#endif

static FILE *g_log_file;
static int g_log_read = -1;             /* the pipe's end log_pump reads */

/* The log's last LOG_TAIL bytes, for a crash's report (crash_last.txt):
 * written by log_pump alone, read by the crash handler. */
#define LOG_TAIL 16384
static char g_tail[LOG_TAIL];
static volatile size_t g_tail_at;       /* the next byte's place */
static volatile int g_tail_full;
static volatile int g_pump_busy;        /* between a read and its write to the file */

static void tail_add(const char *p, size_t n)
{
    while (n--) {
        g_tail[g_tail_at] = *p++;
        if (++g_tail_at == LOG_TAIL) {
            g_tail_at = 0;
            g_tail_full = 1;
        }
    }
}

/* Copies the pipe to logcat, a line at a time, and to the log file. */
static void *log_pump(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buf[4096], line[1024];
    size_t used = 0;
    ssize_t n;

    while ((n = read(fd, buf, sizeof buf)) > 0) {
        ssize_t i;
        g_pump_busy = 1;
        if (g_log_file) {
            fwrite(buf, 1, (size_t)n, g_log_file);
            fflush(g_log_file);
        }
        tail_add(buf, (size_t)n);
        g_pump_busy = 0;
        for (i = 0; i < n; i++) {
            if (buf[i] == '\n' || used == sizeof line - 1) {
                line[used] = '\0';
                __android_log_write(ANDROID_LOG_INFO, "xboxrecomp", line);
                used = 0;
                if (buf[i] == '\n')
                    continue;
            }
            line[used++] = buf[i];
        }
    }
    return NULL;
}

/* The logs of the runs before this one, kept: xboxrecomp.1.log the last
 * run's, up to xboxrecomp.5.log. The log was opened afresh at every start,
 * so a session that was to be read afterwards was gone as soon as the game
 * was started again, if only to look at a menu. A megabyte or so each. */
#define LOGS_KEPT 5

static int keep_logs(const char *files)
{
    char from[1024], to[1024];
    int i, moved = 0;

    for (i = LOGS_KEPT; i >= 1; i--) {
        if (i == 1)
            snprintf(from, sizeof from, "%s/xboxrecomp.log", files);
        else
            snprintf(from, sizeof from, "%s/xboxrecomp.%d.log", files, i - 1);
        snprintf(to, sizeof to, "%s/xboxrecomp.%d.log", files, i);
        if (rename(from, to) == 0)      /* over the oldest; nothing there is no error */
            moved++;
    }
    return moved;
}

static void start_output(const char *files)
{
    char path[1024];
    int fds[2], kept;
    pthread_t thread;

    kept = keep_logs(files);
    snprintf(path, sizeof path, "%s/xboxrecomp.log", files);
    g_log_file = fopen(path, "w");
    if (g_log_file && kept)
        fprintf(g_log_file, "[ANDROID] the logs of the last %d run(s) are beside this one: "
                "xboxrecomp.1.log the last, to xboxrecomp.%d.log\n", kept, kept);
    if (pipe(fds) != 0)
        return;
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    g_log_read = fds[0];
    if (pthread_create(&thread, NULL, log_pump, (void *)(intptr_t)fds[0]) == 0)
        pthread_detach(thread);
}

static void put(int fd, const char *s)
{
    size_t n = strlen(s);
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w <= 0)
            return;
        s += w;
        n -= (size_t)w;
    }
}

/* After a crash's report (recomp_fault_set_after_crash), before the process
 * dies. The report went into the pipe, and the process would die before
 * log_pump had written it to the log file: it is given half a second to
 * catch up. Then crash_last.txt in the files folder (the working folder):
 * the build, where the game was, and the log's last lines. The next start
 * keeps it as crash_<when>.txt (keep_crash). In a signal handler, so
 * open/write, not stdio, for the file. */
static void after_crash(void)
{
    char head[768], where[96];
    struct timespec ten_ms = { 0, 10 * 1000 * 1000 };
    int k, fd;

    for (k = 0; k < 50 && g_log_read >= 0; k++) {
        int left = 0;
        if ((ioctl(g_log_read, FIONREAD, &left) != 0 || left <= 0) && !g_pump_busy)
            break;
        nanosleep(&ten_ms, NULL);
    }
    nanosleep(&ten_ms, NULL);
    fd = open("crash_last.txt", O_WRONLY | O_CREAT | O_TRUNC, 0660);
    if (fd < 0)
        return;
    xbox_vr_crash_where(where, sizeof where);
    snprintf(head, sizeof head,
             "The game crashed.\n\nBuild: %s %s (%s, %s)\nWhere: %s\n\n"
             "The log's last lines follow. The whole log is xboxrecomp.log until the game is started "
             "again, then xboxrecomp.1.log.\n\n",
             recomp_build_name()[0] ? recomp_build_name() : "not stamped", recomp_build_version(),
             recomp_build_commit()[0] ? recomp_build_commit() : "no commit", recomp_build_date(), where);
    put(fd, head);
    {
        size_t at = g_tail_at;
        ssize_t w;
        if (g_tail_full)
            w = write(fd, g_tail + at, LOG_TAIL - at);
        w = write(fd, g_tail, at);
        (void)w;
    }
    close(fd);
}

/* The last run's crash_last.txt, if it crashed, kept as crash_<when>.txt
 * (when it crashed), and named to the VR menu (RECOMP_LAST_CRASH: ABOUT). */
static void keep_crash(const char *files)
{
    char from[1024], to[1024], name[64];
    struct stat st;
    struct tm tm;
    time_t t;

    snprintf(from, sizeof from, "%s/crash_last.txt", files);
    if (stat(from, &st) != 0)
        return;
    t = st.st_mtime;
    localtime_r(&t, &tm);
    strftime(name, sizeof name, "crash_%Y-%m-%d_%H%M%S.txt", &tm);
    snprintf(to, sizeof to, "%s/%s", files, name);
    if (rename(from, to) != 0)
        return;
    setenv("RECOMP_LAST_CRASH", name, 1);
    fprintf(stderr, "[ANDROID] the last run crashed: its report is %s, its log xboxrecomp.1.log\n", name);
}

static char *trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

static void read_switches(const char *files)
{
    char path[1024], line[1024];
    FILE *f;

    snprintf(path, sizeof path, "%s/recomp_env.txt", files);
    if (!(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line), *eq;
        if (!*s || *s == '#' || !(eq = strchr(s, '=')))
            continue;
        *eq = '\0';
        setenv(trim(s), trim(eq + 1), 1);
        fprintf(stderr, "[ANDROID] %s=%s (recomp_env.txt)\n", trim(s), trim(eq + 1));
    }
    fclose(f);
}

static void default_dir(const char *name, const char *files, const char *leaf)
{
    char path[1024];
    const char *v = getenv(name);

    if (v && *v)
        return;
    snprintf(path, sizeof path, "%s/%s", files, leaf);
    mkdir(path, 0770);
    setenv(name, path, 1);
}

/* ---- the in-game menu (RecompActivity's side panel) -------------------
 *
 * The menu is Android's own views over the game; these are what it calls.
 * Opening it holds the title at its next Swap (host_set_suspended), as
 * leaving the app does. A setting is applied at once where the runtime can
 * change it while the title runs, and written to the title's settings file
 * either way, so the next start has it too; widescreen and the resolution
 * scale are read only at start.
 */

static int settings_file(char *path, size_t n, RecompSettings *s)
{
    if (!recomp_settings_path(recomp_config_title_id(), path, n))
        return 0;
    recomp_settings_read(path, s);          /* the defaults when there is none */
    return 1;
}

JNIEXPORT void JNICALL
Java_org_xboxrecomp_app_RecompActivity_nativeMenu(JNIEnv *env, jclass cls, jboolean open)
{
    (void)env;
    (void)cls;
    host_set_suspended(HOST_SUSPEND_MENU, open ? 1 : 0);
    fprintf(stderr, "[ANDROID] menu %s\n", open ? "open: the title is held" : "closed");
}

/* key=value;key=value..., what the menu shows. */
JNIEXPORT jstring JNICALL
Java_org_xboxrecomp_app_RecompActivity_nativeSettings(JNIEnv *env, jclass cls)
{
    char path[1024], out[512];
    RecompSettings st;

    (void)cls;
    recomp_settings_defaults(&st);
    settings_file(path, sizeof path, &st);
    snprintf(out, sizeof out,
             "fps_overlay=%d;frame_cap=%s;touch_controls=%s;touch_opacity=%.2f;"
             "touch_scale=%.2f;widescreen=%d;resolution_scale=%d",
             hle_fps_overlay(), hle_frame_cap(), recomp_touch_mode(),
             (double)recomp_touch_opacity(), (double)recomp_touch_scale(),
             st.widescreen, st.resolution_scale);
    return (*env)->NewStringUTF(env, out);
}

JNIEXPORT void JNICALL
Java_org_xboxrecomp_app_RecompActivity_nativeSet(JNIEnv *env, jclass cls, jstring jkey, jstring jvalue)
{
    const char *key = (*env)->GetStringUTFChars(env, jkey, NULL);
    const char *value = (*env)->GetStringUTFChars(env, jvalue, NULL);
    char path[1024];
    RecompSettings st;
    int have_file;

    (void)cls;
    recomp_settings_defaults(&st);
    have_file = settings_file(path, sizeof path, &st);
    if (!strcmp(key, "fps_overlay")) {
        hle_set_fps_overlay(atoi(value));
        st.fps_overlay = atoi(value) ? 1 : 0;
    } else if (!strcmp(key, "frame_cap")) {
        hle_set_frame_cap(value);
        snprintf(st.frame_cap, sizeof st.frame_cap, "%s", !strcmp(value, "off") ? "0" : value);
    } else if (!strcmp(key, "touch_controls")) {
        recomp_touch_configure(value, 0.0f, 0.0f);
        snprintf(st.touch_controls, sizeof st.touch_controls, "%s", value);
    } else if (!strcmp(key, "touch_opacity")) {
        recomp_touch_configure(NULL, (float)atof(value), 0.0f);
        st.touch_opacity = atof(value);
    } else if (!strcmp(key, "touch_scale")) {
        recomp_touch_configure(NULL, 0.0f, (float)atof(value));
        st.touch_scale = atof(value);
    } else if (!strcmp(key, "widescreen")) {
        recomp_settings_set_widescreen(&st, atoi(value) ? 1 : 0);
    } else if (!strcmp(key, "resolution_scale")) {
        st.resolution_scale = atoi(value) < 1 ? 1 : atoi(value) > 4 ? 4 : atoi(value);
    }
    /* The title is held while the menu is open: its frame is presented
     * again with the change, so it is seen behind the menu as it is made. */
    host_request_redraw();
    if (have_file && !recomp_settings_write(path, &st))
        fprintf(stderr, "[ANDROID] could not save %s\n", path);
    fprintf(stderr, "[ANDROID] setting %s = %s\n", key, value);
    (*env)->ReleaseStringUTFChars(env, jkey, key);
    (*env)->ReleaseStringUTFChars(env, jvalue, value);
}

/* ---- nothing can be drawn --------------------------------------------- */

static void *cannot_draw_thread(void *arg)
{
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();

    if (env && act) {
        jclass cls = (*env)->GetObjectClass(env, act);
        jmethodID m = (*env)->GetMethodID(env, cls, "cannotDraw", "(Ljava/lang/String;)V");
        if (m) {
            jstring s = (*env)->NewStringUTF(env, (const char *)arg);
            (*env)->CallVoidMethod(env, act, m, s);
        }
        if ((*env)->ExceptionCheck(env))
            (*env)->ExceptionClear(env);
    }
    return NULL;
}

/* The renderer or the headset's session could not be made. A desktop title
 * runs on without its window; here that is a game that is only heard, that
 * nothing on the screen can close. So the setup screen says `why`
 * (RecompActivity.cannotDraw) and the process ends. Does not return. */
void android_cannot_draw(const char *why)
{
    extern void xbox_HostExit(const char *);
    static volatile int once;
    pthread_t th;

    if (__sync_lock_test_and_set(&once, 1))
        for (;;)
            pause();
    fprintf(stderr, "[ANDROID] closing: %s\n", why);
    fflush(NULL);
    /* Asked from a thread of its own: the caller may be one of the title's. */
    if (pthread_create(&th, NULL, cannot_draw_thread, (void *)why) == 0)
        pthread_join(th, NULL);
    /* The activity ends this process once the setup screen is asked for;
     * this is for when it could not. The log's last lines get out as well. */
    usleep(2500 * 1000);
    xbox_HostExit("nothing can be drawn");
    _exit(0);
}

__attribute__((visibility("default")))
int SDL_main(int argc, char *argv[])
{
    const char *files;

    SDL_SetMainReady();
    files = SDL_GetAndroidExternalStoragePath();
    if (!files) {
        __android_log_print(ANDROID_LOG_ERROR, "xboxrecomp",
                            "no external files folder: %s", SDL_GetError());
        return 1;
    }
    mkdir(files, 0770);
    start_output(files);
    fprintf(stderr, "[ANDROID] files folder %s\n", files);
    keep_crash(files);
    recomp_fault_set_after_crash(after_crash);
    read_switches(files);
    /* A Meta Quest: VR, before anything reads the renderer's settings. */
    xbox_vr_android_early(SDL_GetAndroidJNIEnv(), SDL_GetAndroidActivity());
    default_dir("RECOMP_GAME_DIR", files, "game");
    default_dir("RECOMP_USER_DIR", files, "user");
    /* E: (\Device\Harddisk0\Partition1) is the game's own folder on a
     * desktop, so a title's UDATA saves land beside it. Here the game may be
     * the player's ROM folder, shared with other programs: E: is the app's. */
    default_dir("RECOMP_HDD_DIR", files, "hdd");
    if (chdir(files) != 0)
        fprintf(stderr, "[ANDROID] chdir %s: %s\n", files, strerror(errno));
    if (getenv("RECOMP_ANDROID_PROBE")) {
        /* The on-device build's feasibility probe (android_build.c). */
        extern int android_probe(const char *files);
        int rc = android_probe(files);
        fprintf(stderr, "[ANDROID] probe finished: %d\n", rc);
        return rc;
    }
#if defined(XBOXRECOMP_SPLIT_TITLE)
    {
        char lib[1024];
        const char *v = getenv("RECOMP_ANDROID_TITLE_LIB");
        int (*title_main)(int, char **);

        if (v && *v) {
            snprintf(lib, sizeof lib, "%s", v);
        } else {
            /* Development: a libgame.so pushed into the files folder (adb
             * cannot reach the internal one) is copied in first, since
             * Android loads code only from the app's internal folder. */
            char pushed[1024];
            snprintf(lib, sizeof lib, "%s/libgame.so", SDL_GetAndroidInternalStoragePath());
            snprintf(pushed, sizeof pushed, "%s/libgame.so", files);
            if (access(pushed, R_OK) == 0) {
                char cmd[2200];
                snprintf(cmd, sizeof cmd, "/system/bin/cp '%s' '%s'", pushed, lib);
                fprintf(stderr, "[ANDROID] using the pushed %s\n", pushed);
                if (system(cmd) != 0)
                    fprintf(stderr, "[ANDROID] could not copy it in\n");
            }
        }
        title_main = android_title_load(lib);
        if (!title_main)
            return 1;
        return title_main(argc, argv);
    }
#else
    return recomp_title_main(argc, argv);
#endif
}

#endif /* __ANDROID__ */
