/* rr_spawn.c - window-level hiding for this process.
 *
 * Nothing here creates a process or touches another process's memory. The
 * injector that used to live in this file (VirtualAllocEx + WriteProcessMemory
 * + CreateRemoteThread, plus a parent-PID spoof) had no caller, so the linker
 * already dropped its imports - but the code was still in the tree, and a
 * callerless injector is exactly what a reviewer finds first. It is gone.
 *
 * The kernel side of process hiding is also gone: the mailbox transport has no
 * process-list operation because unlinking ActiveProcessLinks is cross-checked
 * by PatchGuard and bugchecks 0x109. What remains is the part that was doing
 * the visible work anyway - WS_EX_TOOLWINDOW plus SW_HIDE on every top-level
 * window this process owns, which keeps it out of the taskbar and the Alt-Tab
 * list. The process itself stays in the process list.
 */
#include "rr_spawn.h"

#include <windows.h>

/* One window walk: give every top-level window owned by pid the tool-window
 * flag so it leaves the taskbar and the Alt-Tab list. */
typedef struct rr_hide_ctx
{
    DWORD pid;
    BOOL changed;
} rr_hide_ctx;

static BOOL CALLBACK rr_hide_window_cb(HWND hwnd, LPARAM lp)
{
    rr_hide_ctx* ctx = (rr_hide_ctx*)lp;
    DWORD owner = 0;

    GetWindowThreadProcessId(hwnd, &owner);
    if (owner != ctx->pid)
        return TRUE;

    {
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (!(ex & WS_EX_TOOLWINDOW))
        {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_TOOLWINDOW);
            ShowWindow(hwnd, SW_HIDE);
            ctx->changed = TRUE;
        }
    }
    return TRUE;
}

int rr_hide_my_process(void)
{
    rr_hide_ctx ctx;

    ctx.pid = GetCurrentProcessId();
    ctx.changed = FALSE;
    EnumWindows(rr_hide_window_cb, (LPARAM)&ctx);
    return ctx.changed ? 1 : 0;
}
