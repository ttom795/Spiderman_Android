/* StartActivity's native side: the checks that have to pass before the game starts.
 *
 *   nBegin        settings, launch log, and the APK's signing certificate (guard.c)
 *   nCheckFolder  the chosen game folder: the right files, and writable
 *   nCheckVulkan  the GPU driver offers Vulkan 1.3
 *   nReport       a new launch log in the game folder, with the device report
 */
#include <jni.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "device.h"
#include "guard.h"
#include "start_log.h"
#include "vkcheck.h"
#include "core/port_settings.h"

#define NATIVE(ret, name) JNIEXPORT ret JNICALL Java_com_tj_spidermandroid_StartActivity_##name

/* Author credit, XOR-obfuscated (see guard_deob) so it is not a
 * plain string in libmain.so. Decoded only to show it. */
static const unsigned char CRED_E[27] = { 0x1e,0x04,0x1e,0x0a,0x1a,0x12,0xf4,0xee,0xf6,0xb9,0xc2,0xde,0x8e,
                                          0xe1,0xd3,0xa1,0xb3,0xf1,0x8c,0xb0,0x8b,0x86,0x9d,0x95,0x71,0x66,0x7e };

static void get_str(JNIEnv *e, jstring s, char *out, size_t n) {
    out[0] = 0;
    const char *p = s ? (*e)->GetStringUTFChars(e, s, NULL) : NULL;
    if (p) { snprintf(out, n, "%s", p); (*e)->ReleaseStringUTFChars(e, s, p); }
}

/* 1 when <folder>/port can be created and a file in it written, renamed and deleted. */
static int folder_writable(const char *folder, int *err) {
    char d[1100], p[1200], q[1200];
    snprintf(d, sizeof d, "%s/port", folder);
    if (mkdir(d, 0777) != 0 && errno != EEXIST) { *err = errno; return 0; }
    snprintf(p, sizeof p, "%s/.write_test", d);
    snprintf(q, sizeof q, "%s/.write_test2", d);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) { *err = errno; return 0; }
    int ok = write(fd, "ok\n", 3) == 3;
    if (!ok) *err = errno;
    if (close(fd) != 0 && ok) { ok = 0; *err = errno; }
    if (ok && rename(p, q) != 0) { ok = 0; *err = errno; }
    unlink(p); unlink(q);
    return ok;
}

/* Returns guard_sig_state(): 0 = this APK is not signed by the key it was built with (nothing else may run). */
NATIVE(jint, nBegin)(JNIEnv *e, jclass cls, jobject context) {
    (void)cls;
    char files[1024], ext[1024];
    jb_attach(e, context);
    jb_files_dir(files, sizeof files);
    jb_ext_files_dir(ext, sizeof ext);
    ll_attach(files, ext);
    port_settings_apply();            /* before the first Vulkan driver load: Turnip reads TU_DEBUG then */
    int sig = guard_sig_state();
    ll_line("APK signing certificate: %s", sig == 1 ? "the key it was built with" : sig == 0 ? "NOT the key it was built with: nothing is started"
                                                                               : "could not be read (allowed)");
    return sig;
}

NATIVE(jstring, nCredit)(JNIEnv *e, jclass cls) {
    (void)cls;
    char b[40];
    return (*e)->NewStringUTF(e, guard_deob(b, CRED_E, 27));
}

/* null: the folder is ready; otherwise what is wrong with it. */
NATIVE(jstring, nCheckFolder)(JNIEnv *e, jclass cls, jstring jfolder) {
    (void)cls;
    char folder[1024], why[160];
    get_str(e, jfolder, folder, sizeof folder);
    if (guard_folder_blocked(folder)) return (*e)->NewStringUTF(e, "this folder cannot be used");
    if (!guard_folder_ready(folder, why, sizeof why)) {
        ll_line("folder check: %s: %s", folder, why);
        return (*e)->NewStringUTF(e, why);
    }
    int err = 0;
    if (!folder_writable(folder, &err)) {
        ll_line("folder check: cannot write to %s/port (errno %d: %s)", folder, err, strerror(err));
        return (*e)->NewStringUTF(e, "this folder cannot be written; move the game to internal storage");
    }
    return NULL;
}

/* null: Vulkan 1.3 or later; otherwise the version found ("" when the driver gave no GPU). */
NATIVE(jstring, nCheckVulkan)(JNIEnv *e, jclass cls, jstring jdir, jstring jlib) {
    (void)cls;
    char dir[1300], lib[256], v[32] = "";
    int major, minor;
    get_str(e, jdir, dir, sizeof dir);
    get_str(e, jlib, lib, sizeof lib);
    if (vkc_check(dir, lib, &major, &minor)) return NULL;
    if (major) snprintf(v, sizeof v, "%d.%d", major, minor);
    return (*e)->NewStringUTF(e, v);
}

NATIVE(void, nReport)(JNIEnv *e, jclass cls, jstring jfolder) {
    (void)cls;
    char folder[1024];
    get_str(e, jfolder, folder, sizeof folder);
    ll_begin(folder);
}
