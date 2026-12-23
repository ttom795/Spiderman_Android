/* What the start-up code asks Android for, from C through JNI (device.c). */
#ifndef PORT_DEVICE_H
#define PORT_DEVICE_H
#include <jni.h>

void jb_attach(JNIEnv *e, jobject context);   /* first: the application Context the calls below use */
void jb_files_dir(char *buf, int n);          /* app private dir */
void jb_ext_files_dir(char *buf, int n);      /* Android/data/<pkg>/files (log fallback) */
void jb_native_lib_dir(char *buf, int n);     /* ApplicationInfo.nativeLibraryDir (adrenotools hooks) */

/* Raw DER bytes of the APK's first signing certificate into buf (capacity
 * cap); returns the length, or 0 if it could not be read. */
int  jb_signing_cert(unsigned char *buf, int cap);

#endif
