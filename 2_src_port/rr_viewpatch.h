/* rr_viewpatch.h - patch weapon and loot *view description* assets in place.
 *
 * The engine does not read spread and recoil from the held item at fire time;
 * it reads them from ScriptableObject assets loaded once per battle:
 *
 *   BattleUpdater  +0xE8  -> BattleScreenContent
 *   BattleScreenContent +0x1A0 -> WeaponViewDescriptions
 *   WeaponViewDescriptions +0x18 -> List<WeaponViewDescription>
 *     List +0x10 = _items array, +0x18 = _size, elements at array+0x20
 *   WeaponViewDescription +0x178 -> WeaponFireViewDescription
 *     +0x18 -> SpriteRecoilViewDescription
 *     +0x28 -> WeaponSpreadViewDescription
 *   BattleScreenContent +0x540 -> InventoryRevealViewDescriptions
 *
 * All offsets above are from this build's own field-offset registration table
 * (rr-port-dump/fields.csv), not from a rival binary. Because the targets are
 * assets they stay patched once written, so a slow re-apply is enough and the
 * per-frame cost is nil.
 *
 * Originals are saved before the first write and restored when the feature is
 * switched off, so toggling never requires a restart.
 */
#ifndef RR_VIEWPATCH_H
#define RR_VIEWPATCH_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Resolve BattleScreenContent once and cache it. Safe to call every tick: the
 * search only runs again after a scene change or when the cache is empty.
 * Returns the BattleScreenContent address, or 0. */
uint64_t rr_viewpatch_bsc(void);

/* Apply or restore the patches for the current configuration. Call from the
 * discovery thread; it is cheap when nothing changed. */
void rr_viewpatch_tick(void);

/* Drop every cached address and restore nothing. Call after re-attaching to a
 * relaunched game, before the next tick. */
void rr_viewpatch_reset(void);

/* 1 when the last tick found at least one patchable weapon description. */
int rr_viewpatch_ready(void);

/* Counts for the status line: weapons seen, spread patched, recoil patched. */
void rr_viewpatch_stats(int* weapons, int* spread, int* recoil);

/* Write the discovery chain to viewpatch.log once. Diagnostics only. */
void rr_viewpatch_diag(void);

#ifdef __cplusplus
}
#endif

#endif /* RR_VIEWPATCH_H */
