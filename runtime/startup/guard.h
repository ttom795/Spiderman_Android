/* Native anti-tamper + folder checks at start-up. All refuse-to-start,
 * nothing destructive. The expected signing certificate is the one the build was
 * signed with (sign_key.h), and the APK's own signature is fetched natively
 * (device.c) so there is no Java gate to patch out. */
#ifndef LC_GUARD_H
#define LC_GUARD_H

/* 1 if the folder is a known piracy-repack path (refuse). */
int guard_folder_blocked(const char *folder);

/* APK signature: 1 = signed by the key it was built with (verified), 0 = a certificate
 * was read but does not match (tampered / re-signed), -1 = could not read one. */
int guard_sig_state(void);

/* Folder readiness like the old checkFolder: returns 1 when the game can start;
 * otherwise 0 and writes the first problem into out (capacity n). */
int guard_folder_ready(const char *folder, char *out, int n);

/* XOR-deobfuscate n bytes of e into buf (buf needs n+1 bytes); returns buf.
 * Used to keep protected / author-credit strings out of the binary as plain
 * text. */
const char *guard_deob(char *buf, const unsigned char *e, int n);

#endif
