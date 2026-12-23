/* STUB-SUCCEED / STUB-FAIL entries of the Windows system DLLs (generated
 * from IMPORTS.md, then hand-tuned). One generic function per return kind;
 * the table says which kind each import gets. REUSE / NEW-REAL entries are
 * not here: they belong to the 64-bit kernel32/user32/advapi ports. */
#include "win64_shim.h"

static uint64_t k_TRUE(void)       { return 1; }
static uint64_t k_ZERO(void)       { return 0; }
static uint64_t k_ZERO_UI(void)    { return 0; }   /* UI/GDI call on a window the game never shows */
static void    *k_NULL(void)       { return NULL; }
static void    *k_HANDLE1(void)    { return (void *)(uintptr_t)1; }
static uint64_t k_TWO(void)        { return 2; }   /* ShellExecuteW: <= 32 means failure */
static int64_t  k_MINUS1(void)     { return -1; }
static BOOL     k_FALSE_NS(void)   { w64_set_last_error(ERROR_NOT_SUPPORTED); return FALSE; }
static BOOL     k_FALSE_PRIV(void) { w64_set_last_error(ERROR_PRIVILEGE_NOT_HELD); return FALSE; }

#define E(dll, name, kind) { dll, name, (W64Fn)k_##kind },
const W64Shim w64_win_stub_shims[] = {
    E("KERNEL32.dll", "CreateSymbolicLinkW", FALSE_PRIV)  /* FALSE, ERROR_PRIVILEGE_NOT_HELD */
    E("KERNEL32.dll", "PeekNamedPipe", FALSE_NS)  /* FALSE */
    E("KERNEL32.dll", "TerminateThread", FALSE_NS)  /* FALSE (never used at runtime) */
    E("KERNEL32.dll", "GetLargePageMinimum", ZERO)  /* 0 = no large pages */
    E("KERNEL32.dll", "ReadDirectoryChangesW", FALSE_NS)  /* FALSE (no hot reload) */
    E("KERNEL32.dll", "CancelIo", TRUE)  /* TRUE */
    E("KERNEL32.dll", "SetHandleInformation", TRUE)  /* TRUE */
    E("KERNEL32.dll", "SetThreadIdealProcessor", ZERO)  /* return 0 (hint) */
    E("KERNEL32.dll", "SetConsoleTitleA", TRUE)  /* TRUE */
    E("KERNEL32.dll", "OpenMutexW", NULL)  /* NULL (single-instance check: no other instance) */
    E("KERNEL32.dll", "CreateProcessW", FALSE_NS)  /* FALSE (crash reporter / helper programs) */
    E("KERNEL32.dll", "OpenProcess", NULL)  /* NULL */
    E("KERNEL32.dll", "AllocConsole", FALSE_NS)  /* FALSE */
    E("KERNEL32.dll", "GetConsoleScreenBufferInfoEx", FALSE_NS)  /* FALSE */
    E("KERNEL32.dll", "SetConsoleScreenBufferInfoEx", FALSE_NS)  /* FALSE */
    E("KERNEL32.dll", "SetConsoleWindowInfo", FALSE_NS)  /* FALSE */
    E("KERNEL32.dll", "SetCurrentConsoleFontEx", FALSE_NS)  /* FALSE */
    E("KERNEL32.dll", "SuspendThread", MINUS1)  /* (DWORD)-1 (crash handler / profiler only) */
    E("KERNEL32.dll", "SetCriticalSectionSpinCount", ZERO)  /* return 0 */
    E("KERNEL32.dll", "DeviceIoControl", FALSE_NS)  /* FALSE, ERROR_NOT_SUPPORTED */
    E("KERNEL32.dll", "SetProcessWorkingSetSize", TRUE)  /* TRUE, no-op ("SetProcessWorkingSetSize ... MB" log) */
    E("KERNEL32.dll", "GetGeoInfoA", ZERO)  /* 0 */
    E("KERNEL32.dll", "AddVectoredExceptionHandler", HANDLE1)  /* return a non-NULL cookie; handlers called only for lifted-code faults */
    E("KERNEL32.dll", "RemoveVectoredExceptionHandler", TRUE)  /* TRUE */
    E("KERNEL32.dll", "GetSystemFirmwareTable", ZERO)  /* 0 (no table) */
    E("KERNEL32.dll", "FreeConsole", TRUE)  /* TRUE */
    E("KERNEL32.dll", "SetConsoleScreenBufferSize", FALSE_NS)  /* FALSE */
    E("KERNEL32.dll", "GetConsoleWindow", NULL)  /* NULL */
    E("KERNEL32.dll", "VerifyVersionInfoW", TRUE)  /* TRUE for >= Win10 */
    E("USER32.dll", "RegisterClipboardFormatW", ZERO_UI)
    E("USER32.dll", "WindowFromPoint", ZERO_UI)
    E("USER32.dll", "FlashWindowEx", ZERO_UI)
    E("USER32.dll", "DialogBoxParamW", MINUS1)  /* -1 (no dialog); run with -nolauncher so the config dialog is skipped */
    E("USER32.dll", "EndDialog", ZERO_UI)
    E("USER32.dll", "GetDlgItem", ZERO_UI)
    E("USER32.dll", "SetWindowTextA", ZERO_UI)
    E("USER32.dll", "ClipCursor", ZERO_UI)
    E("USER32.dll", "SetClassLongPtrW", ZERO_UI)
    E("USER32.dll", "GetCursorInfo", ZERO_UI)
    E("USER32.dll", "SetWindowPlacement", ZERO_UI)
    E("USER32.dll", "DrawMenuBar", ZERO_UI)
    E("USER32.dll", "GetSystemMenu", ZERO_UI)
    E("USER32.dll", "CheckMenuItem", ZERO_UI)
    E("USER32.dll", "InsertMenuItemW", ZERO_UI)
    E("USER32.dll", "InvalidateRect", ZERO_UI)
    E("USER32.dll", "ActivateKeyboardLayout", ZERO_UI)
    E("USER32.dll", "LogicalToPhysicalPoint", ZERO_UI)
    E("USER32.dll", "PhysicalToLogicalPoint", ZERO_UI)
    E("USER32.dll", "GetRawInputDeviceList", ZERO)  /* 0 devices at boot */
    E("USER32.dll", "UnregisterClassW", ZERO_UI)
    E("USER32.dll", "SendInput", ZERO)  /* 0 */
    E("USER32.dll", "DrawTextW", ZERO_UI)
    E("USER32.dll", "SetActiveWindow", ZERO_UI)
    E("USER32.dll", "GetUpdateRect", ZERO_UI)
    E("USER32.dll", "DisplayConfigGetDeviceInfo", FALSE_NS)  /* ERROR_NOT_SUPPORTED (HDR off) */
    E("USER32.dll", "LoadBitmapW", ZERO_UI)
    E("USER32.dll", "LoadIconW", ZERO_UI)
    E("USER32.dll", "LoadImageW", ZERO_UI)
    E("USER32.dll", "CheckDlgButton", ZERO_UI)
    E("USER32.dll", "IsDlgButtonChecked", ZERO_UI)
    E("USER32.dll", "SendDlgItemMessageW", ZERO_UI)
    E("USER32.dll", "EnableWindow", ZERO_UI)
    E("USER32.dll", "SetPropA", ZERO_UI)
    E("USER32.dll", "GetPropA", ZERO_UI)
    E("USER32.dll", "GetWindowTextA", ZERO_UI)
    E("USER32.dll", "EnumChildWindows", ZERO_UI)
    E("USER32.dll", "EnumWindows", ZERO_UI)
    E("USER32.dll", "RealGetWindowClassA", ZERO_UI)
    E("USER32.dll", "GetLastInputInfo", ZERO_UI)
    E("USER32.dll", "RegisterDeviceNotificationW", HANDLE1)  /* dummy handle */
    E("USER32.dll", "SetWindowTextW", ZERO_UI)
    E("USER32.dll", "UnregisterDeviceNotification", TRUE)  /* TRUE */
    E("GDI32.dll", "GetTextExtentPointW", ZERO_UI)
    E("GDI32.dll", "CreateFontW", ZERO_UI)
    E("GDI32.dll", "BitBlt", ZERO_UI)
    E("ADVAPI32.dll", "LookupPrivilegeValueW", FALSE_NS)  /* FALSE */
    E("ADVAPI32.dll", "AdjustTokenPrivileges", FALSE_NS)  /* FALSE */
    E("ADVAPI32.dll", "OpenProcessToken", FALSE_NS)  /* FALSE (no SeLockMemoryPrivilege) */
    E("ADVAPI32.dll", "EventWriteTransfer", ZERO)
    E("ADVAPI32.dll", "EventUnregister", ZERO)
    E("ADVAPI32.dll", "EventRegister", ZERO)  /* ERROR_SUCCESS, handle 0 (ETW off) */
    E("SHELL32.dll", "ShellExecuteExW", FALSE_NS)  /* FALSE */
    E("SHELL32.dll", "ShellExecuteW", TWO)  /* (HINSTANCE)2 = failure */
    E("ole32.dll", "RevokeDragDrop", ZERO)  /* S_OK */
    E("ole32.dll", "ReleaseStgMedium", ZERO_UI)
    E("ole32.dll", "RegisterDragDrop", ZERO)  /* S_OK */
    E("UxTheme.dll", "EnableThemeDialogTexture", ZERO)  /* S_OK */
    { NULL, NULL, NULL }
};
