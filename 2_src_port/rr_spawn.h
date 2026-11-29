/* rr_spawn.h - window-level hiding for this process.
 *
 * This header deliberately declares one function. It used to declare a
 * process-creation helper and a DLL injector; neither had a caller and both
 * are removed, so nothing in this build opens another process for memory or
 * thread work.
 */
#ifndef RR_SPAWN_H
#define RR_SPAWN_H

#ifdef __cplusplus
extern "C" {
#endif

/* Strip this process's top-level windows of their taskbar and Alt-Tab entry by
 * setting WS_EX_TOOLWINDOW and hiding them. Returns 1 when a window was
 * changed, 0 when every window already carried the flag.
 *
 * This does NOT remove the process from the process list: the transport has no
 * such operation, because unlinking ActiveProcessLinks trips PatchGuard
 * (0x109). A caller must not treat 1 as "the process is hidden".
 */
int rr_hide_my_process(void);

#ifdef __cplusplus
}
#endif
#endif /* RR_SPAWN_H */
