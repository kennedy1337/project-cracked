/* menu_bridge.h - Shared integer settings, limits, colors and menu telemetry.
 * BR_SETTINGS is the schema used for declarations, defaults and validation.
 */
#ifndef MENU_BRIDGE_H
#define MENU_BRIDGE_H

#ifdef __cplusplus
extern "C" {
#endif

#define BR_MAGIC 0x57444D31u
#define BR_VERSION 17u
#define BR_COLOR_COUNT 17

/* Dedicated palette entries for role-based player chams and vehicle chams.
 * Slots 10-13 were already part of BR_Config, so the shared layout is unchanged.
 */
#define BR_COLOR_CITIZEN_CHAMS 10
#define BR_COLOR_VEHICLE_CHAMS 11
#define BR_COLOR_COP_CHAMS 12
#define BR_COLOR_CRIMINAL_CHAMS 13
/* Drawn when line of sight proves the player is behind geometry: on screen but
 * not shootable, so it must not keep the "targetable" colour. */
#define BR_COLOR_OCCLUDED 14
/* Cham colours by line-of-sight state. When cham_vis_color is on these
 * replace the per-role colour, so a cham states whether the target is
 * actually shootable instead of only which role it is. */
#define BR_COLOR_CHAM_VISIBLE 15
#define BR_COLOR_CHAM_HIDDEN  16
/* Retain the old name as an alias for source compatibility. */
#define BR_COLOR_PLAYER_CHAMS BR_COLOR_CITIZEN_CHAMS

    /* Shared schema for the WebView, defaults and on-disk settings.
     * Each entry is a field, default, minimum and maximum. */
/* cham_distance is in centimetres: the skinned body mesh is the most expensive
 * per-player draw (~3200 triangles skinned per vertex), and a lobby of 20
 * pushed the draw path past 10 ms. Past this range the box and skeleton
 * still mark the player, which is all that is legible at that size. */
#define BR_SETTINGS(X) \
    X(enabled, 1, 0, 1) \
    X(show_box, 1, 0, 1) \
    X(show_skeleton, 1, 0, 1) \
    X(show_name, 1, 0, 1) \
    X(show_armor, 1, 0, 1) \
    X(show_distance, 1, 0, 1) \
    X(show_weapon, 1, 0, 1) \
    X(show_head, 1, 0, 1) \
    X(show_self, 0, 0, 1) \
    X(show_clan, 1, 0, 1) \
    X(show_police, 1, 0, 1) \
    X(cham_on, 0, 0, 1) \
    X(max_distance, 30000, 0, 200000) \
    X(skel_distance, 15000, 0, 200000) \
    X(cham_distance, 9000, 0, 200000) \
    X(line_w, 1, 1, 4) \
    X(radar_on, 1, 0, 1) \
    X(radar_range, 150, 25, 500) \
    X(aa_on, 0, 0, 1) \
    X(aa_show_fov, 1, 0, 1) \
    X(aa_fov_px, 150, 30, 600) \
    X(aa_key, 0x12, 1, 254) \
    X(aa_smooth, 5, 1, 10) \
    X(aa_snap, 0, 0, 1) \
    X(aa_autofire, 0, 0, 1) \
    X(aa_lead_ms, 150, 0, 300) \
    X(aa_lead_cap, 22, 1, 300) \
    X(aa_no_spread, 1, 0, 1) \
    X(exp_no_recoil, 1, 0, 1) \
    X(exp_recoil_strength, 80, 10, 100) \
    X(exp_fast_scan, 1, 0, 1) \
    X(exp_aspect_on, 0, 0, 1) \
    X(exp_aspect_x1000, 1333, 500, 5000) \
    X(cham_vis_color, 1, 0, 1) \
    X(ll_hook, 0, 0, 1) \
    X(stream_proof, 1, 0, 1) \
    X(aa_bullet_speed, 800, 0, 3000) \
    X(aa_aim_cal, 100, 10, 2000) \
    X(aa_dist, 0, 0, 1000) \
    X(aa_target_clan, 0, 0, 1) \
    X(aa_target_police, 0, 0, 1) \
    X(aa_bone, 0, 0, 9) \
    X(aa_human, 1, 0, 1) \
    X(aa_head_pct, 75, 40, 100) \
    X(aa_jitter, 2, 0, 20) \
    X(aa_los_on, 0, 0, 1) \
    X(aa_closest_first, 0, 0, 1) \
    X(aa_deadzone, 0, 0, 120) \
    X(aa_silent, 0, 0, 1) \
    X(aa_silent_fov, 400, 30, 2000) \
    X(aa_silent_mode, 0, 0, 1) \
    X(show_oof, 0, 0, 1) \
    X(oof_range, 30000, 0, 200000) \
    X(aa_mode, 0, 0, 1) \
    X(aa_activation, 0, 0, 2) \
    X(aa_fill, 0, 0, 1) \
    X(aa_gradient_fill, 0, 0, 1) \
    X(aa_spin, 0, 0, 1) \
    X(aa_opacity, 18, 0, 100) \
    X(aa_spin_speed, 90, 0, 360) \
    X(aa_camera_fov, 0, 0, 120) \
    X(show_loot, 0, 0, 1) \
    X(show_loot_nodes, 0, 0, 1) \
    X(loot_tier_none, 1, 0, 1) \
    X(loot_tier_common, 1, 0, 1) \
    X(loot_tier_uncommon, 1, 0, 1) \
    X(loot_tier_rare, 1, 0, 1) \
    X(loot_tier_epic, 1, 0, 1) \
    X(loot_tier_legendary, 1, 0, 1) \
    X(loot_tier_exotic, 1, 0, 1) \
    X(vehicle_chams, 0, 0, 1) \
    X(show_containers, 0, 0, 1) \
    X(show_doors, 0, 0, 1) \
    X(show_dropped_loot, 0, 0, 1) \
    X(show_vehicle_loot, 0, 0, 1) \
    X(fast_reveal, 1, 0, 1) \
    X(radar_world, 0, 0, 1) \
    X(show_crouch, 0, 0, 1) \
    X(show_health, 0, 0, 1) \
    X(show_vehicle_markers, 0, 0, 1) \
    X(show_vehicle_occupants, 0, 0, 1)

    typedef struct BR_Config {
        unsigned int magic, version;
#define BR_DECLARE(field, initial, minimum, maximum) int field;
        BR_SETTINGS(BR_DECLARE)
#undef BR_DECLARE
            struct { unsigned char rgb[3]; } color[BR_COLOR_COUNT];

        int menu_open;
        int telem_targets;
        int telem_game_pid;
        int telem_cham_n;
        int telem_los_state; /* 0 off, 1 loading/stale, 2 ready */
        int telem_players;   /* live roster size, excluding loot and vehicles */
        int telem_police;    /* how many of them are police */

#ifdef RR_PORT_DIAGNOSTICS
        int show_vehicles;
#endif
    } BR_Config;

    /* Unrecognized values use the same no-rarity bucket as the loot renderer. */
    static int br_loot_rarity_visible(const BR_Config* config, int rarity) {
        switch (rarity) {
        case 1: return config->loot_tier_common;
        case 2: return config->loot_tier_uncommon;
        case 3: return config->loot_tier_rare;
        case 4: return config->loot_tier_epic;
        case 5: return config->loot_tier_legendary;
        case 6: return config->loot_tier_exotic;
        default: return config->loot_tier_none;
        }
    }

    BR_Config* br_get(void);
    int br_config_set(BR_Config* config, const char* key, int value);
    int br_config_save(void);
    int br_config_load(void);

    int br_start_menu(void);
    void br_stop_menu(void);
    void br_set_menu_visible(int visible);
    void br_request_toggle(void);

#ifdef __cplusplus
}
#endif
#endif