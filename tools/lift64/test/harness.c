/* Host differential test for lift64: runs each picked function natively (the
 * original x86-64 bytes, mapped at the image's preferred base) and as lifted C,
 * from the same register state and the same memory, in separate forked children,
 * and compares every GPR, every XMM register, rsp, and the scratch buffers. */
#define _GNU_SOURCE
#include "../x64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

typedef struct { uint64_t va; void (*fn)(CPU *); int ninsn; } LiftedFn;
extern const LiftedFn g_lifted[];
extern const int g_nlifted;

typedef struct { uint64_t r[16]; Xmm x[16]; } Regs;
void tramp(Regs *in, Regs *out, uint64_t fn);
__asm__(
".text\n.globl tramp\ntramp:\n"
"  push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
"  mov %rsp, saved_rsp(%rip)\n mov %rsi, saved_out(%rip)\n mov %rdx, saved_fn(%rip)\n"
"  mov %rdi, %rax\n"
"  movdqu 128(%rax), %xmm0\n movdqu 144(%rax), %xmm1\n movdqu 160(%rax), %xmm2\n movdqu 176(%rax), %xmm3\n"
"  movdqu 192(%rax), %xmm4\n movdqu 208(%rax), %xmm5\n movdqu 224(%rax), %xmm6\n movdqu 240(%rax), %xmm7\n"
"  movdqu 256(%rax), %xmm8\n movdqu 272(%rax), %xmm9\n movdqu 288(%rax), %xmm10\n movdqu 304(%rax), %xmm11\n"
"  movdqu 320(%rax), %xmm12\n movdqu 336(%rax), %xmm13\n movdqu 352(%rax), %xmm14\n movdqu 368(%rax), %xmm15\n"
"  mov 8(%rax), %rcx\n mov 16(%rax), %rdx\n mov 24(%rax), %rbx\n mov 40(%rax), %rbp\n mov 48(%rax), %rsi\n"
"  mov 56(%rax), %rdi\n mov 64(%rax), %r8\n mov 72(%rax), %r9\n mov 80(%rax), %r10\n mov 88(%rax), %r11\n"
"  mov 96(%rax), %r12\n mov 104(%rax), %r13\n mov 112(%rax), %r14\n mov 120(%rax), %r15\n"
"  mov 32(%rax), %rsp\n mov 0(%rax), %rax\n"
"  call *saved_fn(%rip)\n"
"  mov %rax, tmp_rax(%rip)\n mov saved_out(%rip), %rax\n"
"  mov %rcx, 8(%rax)\n mov %rdx, 16(%rax)\n mov %rbx, 24(%rax)\n mov %rsp, 32(%rax)\n mov %rbp, 40(%rax)\n"
"  mov %rsi, 48(%rax)\n mov %rdi, 56(%rax)\n mov %r8, 64(%rax)\n mov %r9, 72(%rax)\n mov %r10, 80(%rax)\n"
"  mov %r11, 88(%rax)\n mov %r12, 96(%rax)\n mov %r13, 104(%rax)\n mov %r14, 112(%rax)\n mov %r15, 120(%rax)\n"
"  movdqu %xmm0, 128(%rax)\n movdqu %xmm1, 144(%rax)\n movdqu %xmm2, 160(%rax)\n movdqu %xmm3, 176(%rax)\n"
"  movdqu %xmm4, 192(%rax)\n movdqu %xmm5, 208(%rax)\n movdqu %xmm6, 224(%rax)\n movdqu %xmm7, 240(%rax)\n"
"  movdqu %xmm8, 256(%rax)\n movdqu %xmm9, 272(%rax)\n movdqu %xmm10, 288(%rax)\n movdqu %xmm11, 304(%rax)\n"
"  movdqu %xmm12, 320(%rax)\n movdqu %xmm13, 336(%rax)\n movdqu %xmm14, 352(%rax)\n movdqu %xmm15, 368(%rax)\n"
"  mov tmp_rax(%rip), %rcx\n mov %rcx, 0(%rax)\n"
"  mov saved_rsp(%rip), %rsp\n pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n ret\n"
".data\nsaved_rsp: .quad 0\nsaved_out: .quad 0\nsaved_fn: .quad 0\ntmp_rax: .quad 0\n.text\n");

/* ---- minimal runtime for lifted code ---- */
static sigjmp_buf g_fail;
static const char *g_why;
void rt_call(CPU *c, uint64_t t) { (void)c; (void)t; g_why = "rt_call"; siglongjmp(g_fail, 1); }
void rt_trap(CPU *c, uint64_t at, const char *why) { (void)c; (void)at; g_why = why; siglongjmp(g_fail, 1); }
void rt_cpuid(CPU *c) { (void)c; }
uint64_t rt_rdtsc(void) { return 0; }

#define STACK_SIZE (1u << 20)
#define NBUF 4
#define BUF_SIZE (64u << 10)
#define SENTINEL 0x7FFF00001234ull
typedef struct { int status; Regs out; uint64_t bufhash[NBUF]; uint64_t stackhash; } Result;

static uint8_t *g_stack, *g_buf[NBUF];
static uint64_t fnv(const uint8_t *p, size_t n) { uint64_t h = 1469598103934665603ull; while (n--) h = (h ^ *p++) * 1099511628211ull; return h; }
static uint64_t rnd(void) { static uint64_t s = 88172645463325252ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }

static void run(int native, const LiftedFn *lf, const Regs *in, Result *res) {
    pid_t p = fork();
    if (p == 0) {
        alarm(2);
        Regs out; memset(&out, 0, sizeof out);
        if (native) {
            tramp((Regs *)in, &out, lf->va);
        } else {
            CPU c; memset(&c, 0, sizeof c);
            memcpy(c.r, in->r, sizeof c.r); memcpy(c.xmm, in->x, sizeof c.xmm);
            c.r[4] -= 8; *(uint64_t *)(uintptr_t)c.r[4] = SENTINEL;
            c.mxcsr = 0x1F80;
            if (sigsetjmp(g_fail, 1)) { res->status = 3; _exit(0); }
            lf->fn(&c);
            memcpy(out.r, c.r, sizeof c.r); memcpy(out.x, c.xmm, sizeof c.xmm);
        }
        res->out = out;
        for (int k = 0; k < NBUF; k++) res->bufhash[k] = fnv(g_buf[k], BUF_SIZE);
        res->status = 1;
        _exit(0);
    }
    int st; waitpid(p, &st, 0);
    if (res->status != 1 && res->status != 3) res->status = WIFSIGNALED(st) ? 100 + WTERMSIG(st) : 2;
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    int trials = argc > 2 ? atoi(argv[2]) : 200;
    char p[1024]; unsigned long long base, size;
    snprintf(p, sizeof p, "%s/image.base", dir);
    FILE *f = fopen(p, "r"); if (!f || fscanf(f, "%llu %llu", &base, &size) != 2) { perror("image.base"); return 1; } fclose(f);
    /* identity mapping: the image at its preferred ImageBase */
    void *m = mmap((void *)(uintptr_t)base, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m != (void *)(uintptr_t)base) { perror("mmap image"); return 1; }
    snprintf(p, sizeof p, "%s/image.bin", dir);
    f = fopen(p, "rb"); if (!f || fread(m, 1, size, f) != size) { perror("image.bin"); return 1; } fclose(f);
    g_stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int k = 0; k < NBUF; k++) g_buf[k] = mmap(NULL, BUF_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Result *R = mmap(NULL, 2 * sizeof(Result), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);

    int fn_pass = 0, fn_fail = 0, fn_skip = 0; long agree = 0, differ = 0, both_fault = 0, lifted_only_fault = 0, native_only_fault = 0;
    for (int fi = 0; fi < g_nlifted; fi++) {
        const LiftedFn *lf = &g_lifted[fi];
        int bad = 0, good = 0;
        for (int t = 0; t < trials; t++) {
            Regs in;
            for (int k = 0; k < NBUF; k++) for (uint32_t j = 0; j < BUF_SIZE; j += 8) *(uint64_t *)(g_buf[k] + j) = rnd() & (t & 1 ? 0xFFFFull : ~0ull);
            for (int k = 0; k < 16; k++) {
                uint64_t r = rnd();
                switch (r % 4) {
                case 0: in.r[k] = r % 64; break;
                case 1: in.r[k] = (uint64_t)(uintptr_t)g_buf[(r >> 8) % NBUF] + ((r >> 16) % 1024) * 16; break;   /* 16-aligned: SSE memory operands fault natively when misaligned */
                case 2: in.r[k] = r >> (r % 64); break;
                default: in.r[k] = (uint64_t)(uintptr_t)g_buf[(r >> 8) % NBUF] + 16384; break;
                }
                for (int j = 0; j < 4; j++) in.x[k].f[j] = (float)((int64_t)(rnd() % 20000) - 10000) / 64.0f;
            }
            in.r[4] = ((uint64_t)(uintptr_t)g_stack + STACK_SIZE - 0x100) & ~15ull;   /* 16-aligned at the call */
            memset(R, 0, 2 * sizeof(Result));
            run(1, lf, &in, &R[0]);
            run(0, lf, &in, &R[1]);
            int nok = R[0].status == 1, lok = R[1].status == 1;
            if (!nok && !lok) { both_fault++; continue; }
            if (nok != lok) { if (nok) lifted_only_fault++; else native_only_fault++; bad++;
                if (bad <= 1) printf("  %llX: native status %d, lifted status %d\n", (unsigned long long)lf->va, R[0].status, R[1].status);
                continue; }
            int same = 1;
            for (int k = 0; k < 16; k++) if (R[0].out.r[k] != R[1].out.r[k]) { same = 0;
                if (bad < 1) printf("  %llX: r%d native %llx lifted %llx\n", (unsigned long long)lf->va, k,
                                    (unsigned long long)R[0].out.r[k], (unsigned long long)R[1].out.r[k]); }
            for (int k = 0; k < 16; k++) if (memcmp(&R[0].out.x[k], &R[1].out.x[k], 16)) { same = 0;
                if (bad < 1) printf("  %llX: xmm%d differs (%g %g %g %g vs %g %g %g %g)\n", (unsigned long long)lf->va, k,
                    R[0].out.x[k].f[0], R[0].out.x[k].f[1], R[0].out.x[k].f[2], R[0].out.x[k].f[3],
                    R[1].out.x[k].f[0], R[1].out.x[k].f[1], R[1].out.x[k].f[2], R[1].out.x[k].f[3]); }
            for (int k = 0; k < NBUF; k++) if (R[0].bufhash[k] != R[1].bufhash[k]) { same = 0;
                if (bad < 1) printf("  %llX: buffer %d differs\n", (unsigned long long)lf->va, k); }
            if (same) { agree++; good++; } else { differ++; bad++; }
        }
        if (bad) fn_fail++; else if (good) fn_pass++; else fn_skip++;
        printf("%-12llX %4d insns  %s  (%d agreeing runs, %d mismatches)\n", (unsigned long long)lf->va, lf->ninsn,
               bad ? "FAIL" : good ? "pass" : "skip (faults natively on every input)", good, bad);
    }
    printf("\nfunctions: %d pass, %d fail, %d skipped; runs: %ld agree, %ld differ, %ld lifted-only fault, %ld native-only fault, %ld both fault\n",
           fn_pass, fn_fail, fn_skip, agree, differ, lifted_only_fault, native_only_fault, both_fault);
    return fn_fail != 0;
}
