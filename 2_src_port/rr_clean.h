/* rr_clean.h - trace removal (usermode only).
 *
 * Removes the local artefacts a ban check can read back after the fact: this
 * title's Unity PlayerPrefs key and machine-wide quality value, its DevToDev
 * and Unity analytics device-id stores, its EOS device registration
 * (machine.id), its Sentry installation id, its Unity installer record, its
 * Steam cloud cache, its temp folder, its crash dumps and its prefetch
 * records.
 *
 * Only identity-bearing paths: shared vendor parents (LocalLow\Kefir,
 * HKCU\Software\Kefir, LocalLow\Unity, HKCU\Software\Unity), the Epic Games
 * store and the user's Epic launcher are left for their owners, and
 * %USERPROFILE%\AppData\LocalLow itself is never removed. No other
 * application's temp or prefetch data is touched.
 *
 * No driver and no reboot: this only deletes files and registry keys the
 * running game does not hold open. A file the game currently has mapped stays
 * and is counted as a failure, so call it with the game closed.
 *
 * Elevation is required for Prefetch; the rest runs unelevated.
 */
#ifndef RR_CLEAN_H
#define RR_CLEAN_H

#ifdef __cplusplus
extern "C" {
#endif

int rr_clean_traces(void);

/* "removed N, failed M, absent K" plus an elevation note, for a menu toast. */
const char* rr_clean_summary(void);

/* Empty: failures are per-item and already counted in the summary. */
const char* rr_clean_error(void);

/* EOS device-identity trees under %LOCALAPPDATA% (Epic Online Services and
 * EOSOverlay). Shared with the launcher's per-launch wipe so both use one path
 * list. Returns the number of items removed; never resets the counters. */
int rr_clean_wipe_eos(void);

#ifdef __cplusplus
}
#endif
#endif /* RR_CLEAN_H */
