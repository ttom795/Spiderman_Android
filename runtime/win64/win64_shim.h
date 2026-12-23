/* Win64 shim ABI for the 64-bit Spider-Man runtime (draft, IMPORTS thread).
 * Guest pointers ARE host pointers: the recompiled x86-64 code runs in the host
 * address space, so a shim receives real pointers and writes through them.
 * Every shim is a plain C function with the Win32 prototype, named
 * w64_<Function>; the table at the end of each file maps "dll!name" to it.
 * How the lifter passes rcx/rdx/r8/r9/stack args to these (direct call with
 * the same C signature, or a CPU* adapter) is the lifter's choice; nothing
 * here depends on it. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef int32_t  BOOL;     typedef uint32_t DWORD;   typedef int32_t  LONG;
typedef int32_t  HRESULT;  typedef uint16_t WCHAR;   typedef uint64_t ULONG_PTR;
typedef void    *HANDLE;   typedef void    *HMODULE; typedef void    *HWND;
typedef const WCHAR *LPCWSTR; typedef WCHAR *LPWSTR; typedef const char *LPCSTR;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;

#define TRUE  1
#define FALSE 0
#define S_OK          ((HRESULT)0)
#define E_NOTIMPL     ((HRESULT)0x80004001)
#define E_FAIL        ((HRESULT)0x80004005)
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define ERROR_SUCCESS          0u
#define ERROR_NOT_SUPPORTED    50u
#define ERROR_NO_DATA          232u
#define ERROR_NO_MORE_ITEMS    259u
#define ERROR_PRIVILEGE_NOT_HELD 1314u
#define ERROR_MOD_NOT_FOUND    126u

typedef void (*W64Fn)(void);
typedef struct { const char *dll; const char *name; W64Fn fn; } W64Shim;

/* Provided by the runtime (kernel32 side). */
void w64_set_last_error(DWORD e);
void w64_log(const char *fmt, ...);
/* Log a stub's first call only, so the log shows which optional paths the game touched. */
#define W64_ONCE(name) do { static int seen_; if (!seen_) { seen_ = 1; w64_log("stub: %s", name); } } while (0)
#define W64_SHIM(dll, fn) { dll, #fn, (W64Fn)w64_##fn }
