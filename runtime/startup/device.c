/* The few things the start-up code asks Android for (see device.h), called from C through JNI on the
 * application Context, so no Java class of ours is involved in the signature check.
 * All lookups are defensive: on any exception it is cleared and the call fails safe. */
#include <jni.h>
#include <stdio.h>
#include <string.h>
#include "device.h"

static JavaVM *g_vm;
static jobject g_ctx;

void jb_attach(JNIEnv *e, jobject context) {
    (*e)->GetJavaVM(e, &g_vm);
    if (g_ctx) (*e)->DeleteGlobalRef(e, g_ctx);
    g_ctx = (*e)->NewGlobalRef(e, context);
}
/* only called on Java threads (StartActivity's), so the thread is always attached */
static JNIEnv *env(void) {
    JNIEnv *e = NULL;
    (*g_vm)->GetEnv(g_vm, (void **)&e, JNI_VERSION_1_6);
    return e;
}
static jobject ctx(void) { return g_ctx; }

static void clear_ex(JNIEnv *e) {
    if ((*e)->ExceptionCheck(e)) { (*e)->ExceptionClear(e); }
}

static const char *pkg_name(JNIEnv *e) {
    static char buf[128];
    buf[0] = 0;
    jclass cCtx = (*e)->GetObjectClass(e, ctx());
    jmethodID m = (*e)->GetMethodID(e, cCtx, "getPackageName", "()Ljava/lang/String;");
    jstring s = m ? (jstring)(*e)->CallObjectMethod(e, ctx(), m) : NULL;
    clear_ex(e);
    if (s) {
        const char *p = (*e)->GetStringUTFChars(e, s, NULL);
        if (p) { strncpy(buf, p, sizeof buf - 1); (*e)->ReleaseStringUTFChars(e, s, p); }
        (*e)->DeleteLocalRef(e, s);
    }
    (*e)->DeleteLocalRef(e, cCtx);
    return buf;
}

static void file_abspath(JNIEnv *e, jobject file, char *buf, int n) {
    buf[0] = 0;
    if (!file) return;
    jclass cFile = (*e)->GetObjectClass(e, file);
    jmethodID m = (*e)->GetMethodID(e, cFile, "getAbsolutePath", "()Ljava/lang/String;");
    jstring s = m ? (jstring)(*e)->CallObjectMethod(e, file, m) : NULL;
    clear_ex(e);
    if (s) {
        const char *p = (*e)->GetStringUTFChars(e, s, NULL);
        if (p) { strncpy(buf, p, n - 1); buf[n - 1] = 0; (*e)->ReleaseStringUTFChars(e, s, p); }
        (*e)->DeleteLocalRef(e, s);
    }
    (*e)->DeleteLocalRef(e, cFile);
}

void jb_files_dir(char *buf, int n) {
    JNIEnv *e = env();
    jclass cCtx = (*e)->GetObjectClass(e, ctx());
    jmethodID m = (*e)->GetMethodID(e, cCtx, "getFilesDir", "()Ljava/io/File;");
    jobject f = m ? (*e)->CallObjectMethod(e, ctx(), m) : NULL;
    clear_ex(e);
    file_abspath(e, f, buf, n);
    if (f) (*e)->DeleteLocalRef(e, f);
    (*e)->DeleteLocalRef(e, cCtx);
}

void jb_native_lib_dir(char *buf, int n) {
    JNIEnv *e = env();
    buf[0] = 0;
    jclass cCtx = (*e)->GetObjectClass(e, ctx());
    jmethodID m = (*e)->GetMethodID(e, cCtx, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;");
    jobject ai = m ? (*e)->CallObjectMethod(e, ctx(), m) : NULL;
    clear_ex(e);
    if (ai) {
        jclass cAi = (*e)->GetObjectClass(e, ai);
        jfieldID f = (*e)->GetFieldID(e, cAi, "nativeLibraryDir", "Ljava/lang/String;");
        jstring s = f ? (jstring)(*e)->GetObjectField(e, ai, f) : NULL;
        clear_ex(e);
        if (s) { const char *c = (*e)->GetStringUTFChars(e, s, NULL); if (c) { snprintf(buf, n, "%s", c); (*e)->ReleaseStringUTFChars(e, s, c); } (*e)->DeleteLocalRef(e, s); }
        (*e)->DeleteLocalRef(e, cAi); (*e)->DeleteLocalRef(e, ai);
    }
    (*e)->DeleteLocalRef(e, cCtx);
}

void jb_ext_files_dir(char *buf, int n) {
    JNIEnv *e = env();
    buf[0] = 0;
    jclass cCtx = (*e)->GetObjectClass(e, ctx());
    jmethodID m = (*e)->GetMethodID(e, cCtx, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;");
    jobject f = m ? (*e)->CallObjectMethod(e, ctx(), m, (jstring)NULL) : NULL;
    clear_ex(e);
    if (f) { file_abspath(e, f, buf, n); (*e)->DeleteLocalRef(e, f); }
    (*e)->DeleteLocalRef(e, cCtx);
}

int jb_signing_cert(unsigned char *buf, int cap) {
    JNIEnv *e = env();
    int out = 0;
    const char *pkg = pkg_name(e);
    jclass cCtx = (*e)->GetObjectClass(e, ctx());
    jmethodID mPm = (*e)->GetMethodID(e, cCtx, "getPackageManager", "()Landroid/content/pm/PackageManager;");
    jobject pm = (*e)->CallObjectMethod(e, ctx(), mPm);
    if (!pm) { clear_ex(e); (*e)->DeleteLocalRef(e, cCtx); return 0; }

    jclass cPm = (*e)->GetObjectClass(e, pm);
    jmethodID mGpi = (*e)->GetMethodID(e, cPm, "getPackageInfo",
        "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;");
    jstring jpkg = (*e)->NewStringUTF(e, pkg);
    jobject pi = (*e)->CallObjectMethod(e, pm, mGpi, jpkg, 0x08000000 /* GET_SIGNING_CERTIFICATES */);
    clear_ex(e);
    if (pi) {
        jclass cPi = (*e)->GetObjectClass(e, pi);
        jfieldID fSi = (*e)->GetFieldID(e, cPi, "signingInfo", "Landroid/content/pm/SigningInfo;");
        jobject si = fSi ? (*e)->GetObjectField(e, pi, fSi) : NULL;
        if (si) {
            jclass cSi = (*e)->GetObjectClass(e, si);
            jmethodID mMulti = (*e)->GetMethodID(e, cSi, "hasMultipleSigners", "()Z");
            jboolean multi = mMulti ? (*e)->CallBooleanMethod(e, si, mMulti) : 0;
            jmethodID mSigs = (*e)->GetMethodID(e, cSi,
                multi ? "getApkContentsSigners" : "getSigningCertificateHistory",
                "()[Landroid/content/pm/Signature;");
            jobjectArray arr = mSigs ? (jobjectArray)(*e)->CallObjectMethod(e, si, mSigs) : NULL;
            clear_ex(e);
            if (arr && (*e)->GetArrayLength(e, arr) > 0) {
                jobject sig = (*e)->GetObjectArrayElement(e, arr, 0);
                jclass cSig = (*e)->GetObjectClass(e, sig);
                jmethodID mBytes = (*e)->GetMethodID(e, cSig, "toByteArray", "()[B");
                jbyteArray der = mBytes ? (jbyteArray)(*e)->CallObjectMethod(e, sig, mBytes) : NULL;
                clear_ex(e);
                if (der) {
                    jsize len = (*e)->GetArrayLength(e, der);
                    if (len > 0 && len <= cap) {
                        (*e)->GetByteArrayRegion(e, der, 0, len, (jbyte *)buf);
                        out = (int)len;
                    }
                    (*e)->DeleteLocalRef(e, der);
                }
                (*e)->DeleteLocalRef(e, cSig);
                (*e)->DeleteLocalRef(e, sig);
            }
            if (arr) (*e)->DeleteLocalRef(e, arr);
            (*e)->DeleteLocalRef(e, cSi);
            (*e)->DeleteLocalRef(e, si);
        }
        (*e)->DeleteLocalRef(e, cPi);
        (*e)->DeleteLocalRef(e, pi);
    }
    (*e)->DeleteLocalRef(e, jpkg);
    (*e)->DeleteLocalRef(e, cPm);
    (*e)->DeleteLocalRef(e, pm);
    (*e)->DeleteLocalRef(e, cCtx);
    return out;
}
