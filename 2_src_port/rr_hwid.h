/* rr_hwid.h - machine identity layer (usermode only).
 *
 * Covers the values the game's device identifier is built from: the three
 * SMBIOS serials Unity reads through WMI, MachineGuid, ProductId, the volume
 * serial of the drive the game is installed on, and the MAC address of each
 * physical adapter. Nothing here needs the kernel driver, so it works with the
 * driver unmapped.
 *
 *
 * Every write is reversible: the values found on the first apply are saved to
 * hwid_orig.ini beside the executable, and restore writes them back. The MAC
 * override is removed rather than restored, which returns the adapter to its
 * hardware address.
 *
 * Elevation is required for the HKLM and boot-sector writes. Each entry point
 * returns 0 and sets rr_hwid_error() on the first failure; partial success is
 * possible because the vectors are independent.
 */
#ifndef RR_HWID_H
#define RR_HWID_H

#ifdef __cplusplus
extern "C" {
#endif

/* Build a new random identity in memory. Does not touch the machine. */
int rr_hwid_regenerate(void);

/* Write the current identity to the machine, saving originals first. */
int rr_hwid_apply(void);

/* Put the originals back and drop the MAC overrides. */
int rr_hwid_restore(void);

/* Allow the volume-serial write. OFF by default: it needs the volume locked
 * and dismounted, and a dismount invalidates every open handle on that drive,
 * which kills anything else living there (the game and this tooling usually
 * share one drive). It also only takes effect after a reboot, because Windows
 * caches the serial at mount, so there is no in-session benefit to weigh
 * against that risk. Pass --spoof-volume to accept it. */
void rr_hwid_allow_volume(int on);

/* Which volume serial apply() rewrites. Without a call the drive is resolved
 * from the running game's image path; 0 disables the volume write. The volume
 * serial belongs to the disk the game is installed on, not to the disk this
 * executable sits on. */
void rr_hwid_set_volume_drive(WCHAR letter);

/* Human-readable reason for the last failure, or "" when none. */
const char* rr_hwid_error(void);

/* The identity currently in memory, as "sys/bb/chassis/guid/vol/mac" text,
 * for a menu toast. Never empty once regenerate or apply has run. */
const char* rr_hwid_summary(void);

#ifdef __cplusplus
}
#endif
#endif /* RR_HWID_H */
