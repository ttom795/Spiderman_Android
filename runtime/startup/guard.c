/* See guard.h. Self-contained SHA-1 + SHA-256 (compact, public domain), a
 * case-insensitive file finder over real paths (all-files access is granted),
 * and the checks. The expected certificate hash is stored XOR-obfuscated so it
 * is not a plain string in the .so. */
#include "guard.h"
#include <unistd.h>
#include "device.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stddef.h>
#include <dirent.h>
#include <sys/stat.h>
#include <ctype.h>

/* ----------------------------------------------------------------- SHA-256 */
typedef struct { uint32_t s[8]; uint64_t n; unsigned char b[64]; int bl; } s256;
#define ROR(x,n) (((x)>>(n))|((x)<<(32-(n))))
static const uint32_t K256[64] = {
 0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
 0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
 0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
 0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
 0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
 0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
 0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
 0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
static void s256_tf(s256 *c, const unsigned char *p) {
    uint32_t w[64], a,b,cc,d,e,f,g,h,t1,t2;
    for (int i=0;i<16;i++) w[i]=(p[i*4]<<24)|(p[i*4+1]<<16)|(p[i*4+2]<<8)|p[i*4+3];
    for (int i=16;i<64;i++){uint32_t s0=ROR(w[i-15],7)^ROR(w[i-15],18)^(w[i-15]>>3);
        uint32_t s1=ROR(w[i-2],17)^ROR(w[i-2],19)^(w[i-2]>>10); w[i]=w[i-16]+s0+w[i-7]+s1;}
    a=c->s[0];b=c->s[1];cc=c->s[2];d=c->s[3];e=c->s[4];f=c->s[5];g=c->s[6];h=c->s[7];
    for (int i=0;i<64;i++){uint32_t S1=ROR(e,6)^ROR(e,11)^ROR(e,25),ch=(e&f)^((~e)&g);
        t1=h+S1+ch+K256[i]+w[i];uint32_t S0=ROR(a,2)^ROR(a,13)^ROR(a,22),mj=(a&b)^(a&cc)^(b&cc);
        t2=S0+mj;h=g;g=f;f=e;e=d+t1;d=cc;cc=b;b=a;a=t1+t2;}
    c->s[0]+=a;c->s[1]+=b;c->s[2]+=cc;c->s[3]+=d;c->s[4]+=e;c->s[5]+=f;c->s[6]+=g;c->s[7]+=h;
}
static void s256_init(s256 *c){c->s[0]=0x6a09e667;c->s[1]=0xbb67ae85;c->s[2]=0x3c6ef372;
    c->s[3]=0xa54ff53a;c->s[4]=0x510e527f;c->s[5]=0x9b05688c;c->s[6]=0x1f83d9ab;c->s[7]=0x5be0cd19;
    c->n=0;c->bl=0;}
static void s256_up(s256 *c,const unsigned char *p,size_t n){c->n+=n;
    while(n--){c->b[c->bl++]=*p++;if(c->bl==64){s256_tf(c,c->b);c->bl=0;}}}
static void s256_fin(s256 *c,unsigned char o[32]){unsigned char pad=0x80,z=0;uint64_t bits=c->n*8;
    s256_up(c,&pad,1);while(c->bl!=56)s256_up(c,&z,1);
    unsigned char L[8];for(int i=0;i<8;i++)L[i]=(bits>>(56-i*8))&0xff;s256_up(c,L,8);
    for(int i=0;i<8;i++){o[i*4]=c->s[i]>>24;o[i*4+1]=c->s[i]>>16;o[i*4+2]=c->s[i]>>8;o[i*4+3]=c->s[i];}}

/* ----------------------------------------------------------------- SHA-1 */
typedef struct { uint32_t s[5]; uint64_t n; unsigned char b[64]; int bl; } s1ctx;
static void s1_tf(s1ctx *c,const unsigned char *p){uint32_t w[80],a,b,cc,d,e,t;
    for(int i=0;i<16;i++)w[i]=(p[i*4]<<24)|(p[i*4+1]<<16)|(p[i*4+2]<<8)|p[i*4+3];
    for(int i=16;i<80;i++){t=w[i-3]^w[i-8]^w[i-14]^w[i-16];w[i]=(t<<1)|(t>>31);}
    a=c->s[0];b=c->s[1];cc=c->s[2];d=c->s[3];e=c->s[4];
    for(int i=0;i<80;i++){uint32_t f,k;
        if(i<20){f=(b&cc)|((~b)&d);k=0x5a827999;}
        else if(i<40){f=b^cc^d;k=0x6ed9eba1;}
        else if(i<60){f=(b&cc)|(b&d)|(cc&d);k=0x8f1bbcdc;}
        else{f=b^cc^d;k=0xca62c1d6;}
        t=((a<<5)|(a>>27))+f+e+k+w[i];e=d;d=cc;cc=(b<<30)|(b>>2);b=a;a=t;}
    c->s[0]+=a;c->s[1]+=b;c->s[2]+=cc;c->s[3]+=d;c->s[4]+=e;}
static void s1_init(s1ctx *c){c->s[0]=0x67452301;c->s[1]=0xefcdab89;c->s[2]=0x98badcfe;
    c->s[3]=0x10325476;c->s[4]=0xc3d2e1f0;c->n=0;c->bl=0;}
static void s1_up(s1ctx *c,const unsigned char *p,size_t n){c->n+=n;
    while(n--){c->b[c->bl++]=*p++;if(c->bl==64){s1_tf(c,c->b);c->bl=0;}}}
static void s1_fin(s1ctx *c,unsigned char o[20]){unsigned char pad=0x80,z=0;uint64_t bits=c->n*8;
    s1_up(c,&pad,1);while(c->bl!=56)s1_up(c,&z,1);
    unsigned char L[8];for(int i=0;i<8;i++)L[i]=(bits>>(56-i*8))&0xff;s1_up(c,L,8);
    for(int i=0;i<5;i++){o[i*4]=c->s[i]>>24;o[i*4+1]=c->s[i]>>16;o[i*4+2]=c->s[i]>>8;o[i*4+3]=c->s[i];}}

/* ----------------------------------------------------------------- helpers */
/* Case-insensitive lookup of 'name' in 'dir'; writes the full path to out. */
static int find_ci(const char *dir, const char *name, char *out, int n) {
    snprintf(out, n, "%s/%s", dir, name);
    struct stat st;
    if (stat(out, &st) == 0) return 1;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d))) {
        if (!strcasecmp(e->d_name, name)) { snprintf(out, n, "%s/%s", dir, e->d_name); found = 1; break; }
    }
    closedir(d);
    return found;
}

static int sha1_file(const char *path, unsigned char out[20]) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    s1ctx c; s1_init(&c);
    unsigned char buf[65536]; size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) s1_up(&c, buf, r);
    fclose(f);
    s1_fin(&c, out);
    return 1;
}

static int readable(const char *path) { FILE *f = fopen(path, "rb"); if (f) { fclose(f); return 1; } return 0; }

/* Accepted SHA-1 of Spider-Man.exe: the build the recompiled code was made
 * from (PE32+ x86-64, Nixxes). Another build's code would not match the
 * recompiled functions, so it is refused with a clear message. */
static const unsigned char SM_SHA1[1][20] = {
    { 0xce,0x47,0x68,0x1b,0x0f,0xe8,0xfb,0xe1,0xe1,0x01,
      0x47,0xc5,0xe3,0x7d,0xe2,0x24,0x8b,0x34,0x1a,0x22 } };

/* Expected SHA-256 of the author's signing certificate, XOR-obfuscated with a
 * rolling key so it is not a plain constant in the binary. */
#define GKEY 0x5a
static const unsigned char SIG_X[32] = {
 0x5a,0x4c,0x61,0xfe,0xf9,0xb8,0x21,0xc6, 0x7c,0x1b,0x86,0x30,0x39,0x1c,0xd1,0x75,
 0x40,0x05,0x73,0xae,0xcb,0x6b,0xd1,0x46, 0xbd,0x4a,0xfd,0xcd,0x82,0xb9,0x08,0x72 };
static void expected_sig(unsigned char out[32]) { for (int i=0;i<32;i++) out[i]=SIG_X[i]^GKEY; }

/* XOR-deobfuscate (rolling key) so protected strings are not plain text in the
 * .so. Also used for the author-credit string (startup.c). noinline + a
 * volatile key stop the optimiser from constant-folding a call on a constant
 * encoded array back into the plain string (which would defeat the point). */
__attribute__((noinline)) const char *guard_deob(char *buf, const unsigned char *e, int n) {
    volatile unsigned char k = 0x5a;
    for (int i = 0; i < n; i++) buf[i] = (char)(e[i] ^ (unsigned char)(k + i * 7));
    buf[n] = 0;
    return buf;
}

/* ----------------------------------------------------------------- checks */
/* The folder-name / marker-file check was removed at TJ's request (0.27.7).
 * The signing-certificate check (guard_sig_state) stays. */
int guard_folder_blocked(const char *folder) {
    (void)folder;
    return 0;
}

int guard_sig_state(void) {
    unsigned char der[4096];
    int len = jb_signing_cert(der, sizeof der);
    if (len <= 0) return -1;                 /* could not read -> caller decides */
    s256 c; unsigned char got[32], want[32];
    s256_init(&c); s256_up(&c, der, (size_t)len); s256_fin(&c, got);
    expected_sig(want);
    return memcmp(got, want, 32) == 0 ? 1 : 0;
}

int guard_folder_ready(const char *folder, char *out, int n) {
    out[0] = 0;
    if (!folder || !*folder) { snprintf(out, n, "no folder chosen"); return 0; }
    struct stat st;
    if (stat(folder, &st) != 0 || !S_ISDIR(st.st_mode)) { snprintf(out, n, "folder not found"); return 0; }
    char p[1400];
    /* The user's own Spider-Man.exe is used directly (no exe bytes ship in the APK). */
    if (!find_ci(folder, "Spider-Man.exe", p, sizeof p)) { snprintf(out, n, "Spider-Man.exe missing"); return 0; }
    /* Hashing all 122 MB of Spider-Man.exe takes seconds on a slow SD card, and this runs on every
     * start. A match is remembered in <filesDir>/exe_ok keyed by the file's
     * path, size and modification time; the hash runs again only when the file changes. */
    { struct stat es; char key[1600] = "", cp[1100] = "";
      if (stat(p, &es) == 0) {
          snprintf(key, sizeof key, "%s|%lld|%lld", p, (long long)es.st_size, (long long)es.st_mtime);
          char fd[1024]; jb_files_dir(fd, sizeof fd);
          if (fd[0]) snprintf(cp, sizeof cp, "%s/exe_ok", fd);
      }
      int cached = 0;
      if (cp[0] && key[0]) {
          FILE *cf = fopen(cp, "r"); char line[1700];
          if (cf) { if (fgets(line, sizeof line, cf)) { line[strcspn(line, "\n")] = 0; cached = !strcmp(line, key); } fclose(cf); }
      }
      if (!cached) {
          unsigned char h[20];
          if (!sha1_file(p, h)) { snprintf(out, n, "cannot read Spider-Man.exe"); return 0; }
          int ok = 0;
          for (int i = 0; i < (int)(sizeof SM_SHA1 / sizeof SM_SHA1[0]); i++) ok |= !memcmp(h, SM_SHA1[i], 20);
          if (!ok) { if (cp[0]) unlink(cp); snprintf(out, n, "Spider-Man.exe is not the supported version"); return 0; }
          if (cp[0] && key[0]) { FILE *cf = fopen(cp, "w"); if (cf) { fprintf(cf, "%s\n", key); fclose(cf); } }
      } }
    if (!find_ci(folder, "bink2w64.dll", p, sizeof p)) { snprintf(out, n, "bink2w64.dll missing"); return 0; }
    /* The game's data: asset_archive/toc (the index) plus the g00s* archives it points to. */
    { char aa[1400], toc[1500];
      if (!find_ci(folder, "asset_archive", aa, sizeof aa)) { snprintf(out, n, "asset_archive folder missing"); return 0; }
      if (!find_ci(aa, "toc", toc, sizeof toc) || !readable(toc)) { snprintf(out, n, "asset_archive/toc missing"); return 0; }
      if (!find_ci(aa, "g00s000", toc, sizeof toc)) { snprintf(out, n, "asset_archive is incomplete (g00s000 missing)"); return 0; } }
    return 1;
}
