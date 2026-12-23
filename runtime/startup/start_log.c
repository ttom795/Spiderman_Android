/* See start_log.h. Every line is written with its own open/write/close (O_APPEND), so it is in the file the
 * moment the call returns and survives any crash that follows; the Java side and native main() append to the
 * same file the same way (FileOutputStream append / stdio line buffering on an "a" stream). */
#include "start_log.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/system_properties.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#ifndef PORT_APP_NAME
#define PORT_APP_NAME "Spider-Man Recompiled"
#endif

#ifndef PORT_DIR
#define PORT_DIR "port"
#endif

extern const char *port_version(void);   /* main_android.c */

static char g_log[1200];
static char g_fallback[1200];   /* Android/data/<pkg>/files/log.txt (0.50.42) */
static int g_boot_attached;     /* this process's log was started by LaunchLog.boot (Java) and not yet used by ll_begin */
static struct timespec g_t0;

static void vput(const char *tag, const char *fmt, va_list ap) {
    if (!g_log[0]) return;
    char buf[16384];   /* GL / EGL extension lists can be several KB */
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    long ms = (long)((t.tv_sec - g_t0.tv_sec) * 1000 + (t.tv_nsec - g_t0.tv_nsec) / 1000000);
    int n = snprintf(buf, sizeof buf, "[%s +%ldms] ", tag, ms);
    if (n < 0) n = 0;
    int m = vsnprintf(buf + n, sizeof buf - n - 1, fmt, ap);
    if (m < 0) m = 0;
    n += m; if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    int fd = open(g_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (fd < 0 && g_fallback[0] && strcmp(g_log, g_fallback)) {   /* 0.50.42: the folder went away: keep logging */
        char note[1400];
        int k = snprintf(note, sizeof note, "[%s] (could not write %s, errno %d; logging here instead)\n", tag, g_log, errno);
        snprintf(g_log, sizeof g_log, "%s", g_fallback);
        fd = open(g_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (fd >= 0 && k > 0) { ssize_t w0 = write(fd, note, k); (void)w0; }
    }
    if (fd < 0) return;
    ssize_t w = write(fd, buf, n); (void)w;
    fsync(fd);   /* 0.50.42: on disk before the next step, even if the phone dies right after */
    close(fd);
}

void ll_line(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vput("start", fmt, ap); va_end(ap); }

static void prop(const char *label, const char *name) {
    char v[PROP_VALUE_MAX] = "";
    if (__system_property_get(name, v) > 0) ll_line("%s: %s", label, v);
}

/* "MemTotal:  11532288 kB" style lines */
static void meminfo(void) {
    FILE *f = fopen("/proc/meminfo", "r"); if (!f) return;
    char line[256]; long tot = -1, avail = -1, swap = -1;
    while (fgets(line, sizeof line, f)) {
        long v; if (sscanf(line, "MemTotal: %ld", &v) == 1) tot = v;
        else if (sscanf(line, "MemAvailable: %ld", &v) == 1) avail = v;
        else if (sscanf(line, "SwapTotal: %ld", &v) == 1) swap = v;
    }
    fclose(f);
    ll_line("RAM: total %ld MB, available %ld MB, swap %ld MB", tot / 1024, avail / 1024, swap / 1024);
    f = fopen("/proc/self/status", "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            long v; if (sscanf(line, "VmRSS: %ld", &v) == 1) { ll_line("process RSS: %ld MB", v / 1024); break; }
        }
        fclose(f);
    }
}

/* each core's ARM part number and max clock (big.LITTLE layout; the game pins threads by it) */
static void cpus(void) {
    long n = sysconf(_SC_NPROCESSORS_CONF), on = sysconf(_SC_NPROCESSORS_ONLN);
    char parts[64][16]; int np = 0;
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[256], hw[128] = "";
        while (fgets(line, sizeof line, f)) {
            char *c = strchr(line, ':'); if (!c) continue;
            char *v = c + 1; while (*v == ' ' || *v == '\t') v++;
            size_t l = strlen(v); while (l && (v[l-1] == '\n' || v[l-1] == '\r')) v[--l] = 0;
            if (!strncmp(line, "CPU part", 8) && np < 64) snprintf(parts[np++], sizeof parts[0], "%s", v);
            else if (!strncmp(line, "Hardware", 8)) snprintf(hw, sizeof hw, "%s", v);
            else if (!strncmp(line, "Features", 8) && np == 0) ll_line("CPU features: %s", v);
        }
        fclose(f);
        if (hw[0]) ll_line("CPU hardware: %s", hw);
    }
    char line[1024]; int o = snprintf(line, sizeof line, "CPU: %ld cores (%ld online):", n, on);
    for (long i = 0; i < n && i < 64 && o < (int)sizeof line - 40; i++) {
        char p[128]; long khz = 0;
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", i);
        FILE *q = fopen(p, "r"); if (q) { if (fscanf(q, "%ld", &khz) != 1) khz = 0; fclose(q); }
        o += snprintf(line + o, sizeof line - o, " %ld:%s@%ldMHz", i, i < np ? parts[i] : "?", khz / 1000);
    }
    ll_line("%s", line);
}

static void storage(const char *path, const char *label) {
    struct statvfs s;
    if (statvfs(path, &s) == 0)
        ll_line("%s free space: %llu MB of %llu MB", label, (unsigned long long)s.f_bavail * s.f_frsize >> 20,
                (unsigned long long)s.f_blocks * s.f_frsize >> 20);
    else ll_line("%s: statvfs failed (errno %d)", label, errno);
}


/* a file in dir by name, any case: size or -1 */
static long long ci_size(const char *dir, const char *name, char *found, int fn) {
    DIR *d = opendir(dir); if (!d) return -1;
    struct dirent *e; long long sz = -1;
    while ((e = readdir(d))) {
        if (strcasecmp(e->d_name, name)) continue;
        char p[1500]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st; if (stat(p, &st) == 0) sz = st.st_size;
        if (found) snprintf(found, fn, "%s", p);
        break;
    }
    closedir(d);
    return sz;
}

static void game_folder(const char *folder) {
    ll_line("game folder: %s", folder);
    if (access(folder, R_OK | X_OK)) ll_line("game folder NOT readable (errno %d)", errno);
    static const char *const FILES[] = { "Spider-Man.exe", "bink2w64.dll", "D3DCompiler_47.dll",
                                         "steam_api64.dll", "amd_ags_x64.dll" };
    for (unsigned i = 0; i < sizeof FILES / sizeof FILES[0]; i++) {
        long long sz = ci_size(folder, FILES[i], NULL, 0);
        if (sz >= 0) ll_line("  %s: %lld bytes", FILES[i], sz);
        else if (i < 2) ll_line("  %s: MISSING", FILES[i]);
    }
    /* top-level folders and their sizes (the data layout) */
    DIR *d = opendir(folder);
    if (!d) return;
    struct dirent *e; int nf = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1600]; snprintf(p, sizeof p, "%s/%s", folder, e->d_name);
        struct stat st; if (stat(p, &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            DIR *s2 = opendir(p); int n2 = 0; long long b2 = 0;
            if (s2) { struct dirent *e2; while ((e2 = readdir(s2))) { if (e2->d_name[0] == '.') continue;
                char q[1900]; snprintf(q, sizeof q, "%s/%s", p, e2->d_name); struct stat s3;
                if (!stat(q, &s3)) { n2++; b2 += s3.st_size; } } closedir(s2); }
            ll_line("  %s/: %d entries, %lld MB", e->d_name, n2, b2 >> 20);
        } else nf++;
    }
    closedir(d);
    ll_line("  %d files at the top level", nf);
}


/* LaunchLog.boot (Java, StartActivity) has already created this run's log before libmain.so was loaded and left
 * its path in <files>/log_path.txt; append to that file. fallback: the app's external files dir (no permission
 * needed). */
void ll_attach(const char *files_dir, const char *fallback_dir) {
    clock_gettime(CLOCK_MONOTONIC, &g_t0);
    if (fallback_dir && fallback_dir[0]) snprintf(g_fallback, sizeof g_fallback, "%s/log.txt", fallback_dir);
    char p[1200]; snprintf(p, sizeof p, "%s/log_path.txt", files_dir ? files_dir : "");
    FILE *f = fopen(p, "r");
    if (f) {
        char line[1200] = "";
        if (fgets(line, sizeof line, f)) {
            size_t l = strlen(line); while (l && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = 0;
            if (line[0]) { snprintf(g_log, sizeof g_log, "%s", line); g_boot_attached = 1; }
        }
        fclose(f);
    }
    if (!g_log[0] && g_fallback[0]) snprintf(g_log, sizeof g_log, "%s", g_fallback);
    ll_line("native start-up code ready; page size %ld", sysconf(_SC_PAGESIZE));
}

void ll_begin(const char *folder) {
    char dir[1100];
    snprintf(dir, sizeof dir, "%s/" PORT_DIR, folder);
    mkdir(dir, 0777);
    char want[1200]; snprintf(want, sizeof want, "%s/log.txt", dir);
    if (g_boot_attached && !strcmp(want, g_log)) {
        /* first game start of this app start: keep the [boot] / [start] lines written so far */
        g_boot_attached = 0;
        ll_line("---- launch report ----");
    } else {
        char was[1200]; snprintf(was, sizeof was, "%s", g_log);
        g_boot_attached = 0;
        snprintf(g_log, sizeof g_log, "%s", want);
        char prev[1200]; snprintf(prev, sizeof prev, "%s/log_prev.txt", dir);
        unlink(prev);   /* 0.50.45: no log_prev.txt any more; remove a leftover one */
        int fd = open(g_log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (fd < 0) {
            /* the game folder cannot be written: keep the log in the app's own folder */
            snprintf(g_log, sizeof g_log, "%s", g_fallback[0] ? g_fallback : was);
            ll_line("could not create %s (errno %d); the launch log continues here", want, errno);
        } else close(fd);
        if (was[0] && strcmp(was, g_log)) ll_line("(this app start's earlier lines are in %s)", was);
    }

    time_t now = time(NULL); char ts[64]; struct tm tm; localtime_r(&now, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S %Z", &tm);
    ll_line("==== " PORT_APP_NAME " %s launch log, %s ====", port_version(), ts);
    ll_line("Each part of the start-up adds lines here: [start], then [java] (game activity), then the game's own"
            " lines. The last line is the last step reached.");
    prop("manufacturer", "ro.product.manufacturer");
    prop("model", "ro.product.model");
    prop("device", "ro.product.device");
    prop("SoC", "ro.soc.model");
    prop("SoC maker", "ro.soc.manufacturer");
    prop("board", "ro.board.platform");
    prop("hardware", "ro.hardware");
    prop("Android", "ro.build.version.release");
    prop("API level", "ro.build.version.sdk");
    prop("security patch", "ro.build.version.security_patch");
    prop("build", "ro.build.fingerprint");
    prop("ABI list", "ro.product.cpu.abilist");
    prop("EGL driver", "ro.hardware.egl");
    prop("Vulkan driver", "ro.hardware.vulkan");
    prop("OpenGL ES version (system)", "ro.opengles.version");
    prop("GPU driver package", "ro.gfx.driver.0");
    prop("ANGLE as system GL", "persist.graphics.egl");
    prop("memory tagging (MTE)", "arm64.memtag.process.app");
    prop("16 KB page boot", "ro.boot.hardware.cpu.pagesize");
    { struct utsname u; if (uname(&u) == 0) ll_line("kernel: %s %s %s", u.sysname, u.release, u.machine); }
    ll_line("page size: %ld", sysconf(_SC_PAGESIZE));
    cpus();
    meminfo();
    storage(folder, "game folder");
    game_folder(folder);
}
