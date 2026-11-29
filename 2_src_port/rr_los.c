/* rr_los.c - Background line-of-sight snapshot management.
 * Capture the baked static geometry and the runtime layer, publish them under
 * an SRW lock, and return UNKNOWN while captures are unavailable, stale or tied
 * to a different world. Only this worker allocates or frees a capture.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "rr_los.h"
#include "rr_los_capture.h"
#include "rr_mem.h"
#include "rr_unity.h"
#include "menu_bridge.h"

#define RR_LOS_STATIC_FRESH_MS  5000u   /* baked map geometry stays valid */
#define RR_LOS_RUNTIME_FRESH_MS 600u    /* moving bodies, refreshed every 200 ms */
#define RR_LOS_STATIC_RECAP_MS  3000u   /* re-copy cadence of the static layers */
#define RR_LOS_RUNTIME_RECAP_MS 200u
#define RR_LOS_RETRY_MS         1000u

static SRWLOCK g_lock=SRWLOCK_INIT;
static RR_LOS_CAPTURE* g_static;
static RR_LOS_RUNTIME* g_runtime;
static uint64_t g_world_id,g_data_id;
static DWORD g_static_time,g_runtime_time;
static volatile LONG g_running;
static HANDLE g_thread;
static RR_LOS_DIAG g_diag;

static void clear_locked(void) {
    rr_los_capture_free(g_static);rr_los_runtime_free(g_runtime);
    g_static=NULL;g_runtime=NULL;g_world_id=g_data_id=0;g_static_time=g_runtime_time=0;
}
/* The physics scene the game itself simulates: BattleEntitiesModel (g_battle)
 * -> _physicsSceneModel (0x10) -> _data (PhysicsSceneModel+0x10). These are the
 * same objects rr_game.c resolves for the battle and world roots, so a stale or
 * foreign scene is rejected instead of copied. */
static int source(uint64_t* world_out,uint64_t* data_out) {
    uint64_t world=game_world_addr(),battle=0,current_battle=0;
    game_scene_debug(&battle,NULL,NULL);
    if(!PL(world)||!u_is(battle,"BattleEntitiesModel")||rr_u64(battle+0x60)!=world)return 0;
    uint64_t scene=rr_u64(battle+0x10); /* BattleEntitiesModel._physicsSceneModel */
    if(!u_is(scene,"PhysicsSceneModel"))return 0;
    uint64_t data=rr_u64(scene+0x10); /* PhysicsSceneModel._data */
    if(!u_is(data,"PhysicsData"))return 0;
    game_scene_debug(&current_battle,NULL,NULL);
    if(world!=game_world_addr()||battle!=current_battle)return 0;
    *world_out=world;*data_out=data;return 1;
}
static void publish_state(BR_Config* cfg,int state) {
    g_diag.ready=state;
    InterlockedExchange((volatile LONG*)&cfg->telem_los_state,state);
}
static DWORD WINAPI los_worker(LPVOID unused) {
    (void)unused;
    DWORD last_static=0,last_runtime=0,last_full=0;
    while(InterlockedCompareExchange(&g_running,0,0)) {
        BR_Config* cfg=br_get();
        /* The occlusion colouring in rr_esp.c is gated on aa_los_on alone, so
           the aimbot master switch must not keep the snapshots off. */
        if(!cfg->aa_los_on) {
            int had;
            AcquireSRWLockExclusive(&g_lock);
            had=(g_static||g_runtime)?1:0;
            if(had)clear_locked();
            ReleaseSRWLockExclusive(&g_lock);
            if(had)last_static=last_runtime=last_full=0;
            publish_state(cfg,0);
            Sleep(100);continue;
        }
        uint64_t world=0,data=0;
        if(!source(&world,&data)) { publish_state(cfg,1);Sleep(100);continue; }
        uint64_t tree=rr_u64(data+0x18),nodes=PL(tree)?rr_u64(tree+0x10):0;

        /* Drop snapshots that belong to another scene or to a rebuilt baked
           tree. Contents and the root index may change freely: a copy stays
           self-consistent, while a replaced tree object or array does not. */
        RR_LOS_CAPTURE* drop_static=NULL;
        AcquireSRWLockExclusive(&g_lock);
        if(world!=g_world_id||data!=g_data_id) {
            clear_locked();g_world_id=world;g_data_id=data;
            last_static=last_runtime=last_full=0;
        }
        if(g_static&&(g_static->tree_identity!=tree||g_static->nodes_identity!=nodes)) {
            drop_static=g_static;g_static=NULL;g_static_time=0;last_static=0;
        }
        ReleaseSRWLockExclusive(&g_lock);
        rr_los_capture_free(drop_static);

        int has_static=0,has_runtime=0;
        AcquireSRWLockShared(&g_lock);
        has_static=g_static!=NULL;has_runtime=g_runtime!=NULL;
        ReleaseSRWLockShared(&g_lock);

        /* 1. Baked static layer: re-copied every few seconds. */
        DWORD now=GetTickCount();
        int static_done=0;
        if((!has_static&&(!last_static||now-last_static>=RR_LOS_RETRY_MS))||
           (has_static&&now-last_static>=RR_LOS_STATIC_RECAP_MS)) {
            last_static=now;static_done=1;
            DWORD t0=GetTickCount();
            RR_LOS_CAPTURE* cand=rr_los_capture_static(data);
            g_diag.static_attempts++;g_diag.static_ms=GetTickCount()-t0;
            uint64_t w2=0,d2=0;
            if(cand&&source(&w2,&d2)&&world==w2&&data==d2) {
                AcquireSRWLockExclusive(&g_lock);
                if(g_world_id==world&&g_data_id==data) {
                    RR_LOS_CAPTURE* old=g_static;g_static=cand;cand=old;
                    g_static_time=GetTickCount();g_diag.static_ok++;
                }
                ReleaseSRWLockExclusive(&g_lock);
            } else g_diag.static_fail++;
            rr_los_capture_free(cand);
        }

        /* 2. Runtime layer: the dynamic grid every 200 ms; the runtime-static
           half only when it was rebuilt or every few seconds. A cheap dynamic
           refresh also runs after a static capture so both layers are fresh at
           the same moment when readiness is evaluated. */
        now=GetTickCount();
        int need_full=!has_runtime||now-last_full>=RR_LOS_STATIC_RECAP_MS;
        if(need_full&&has_runtime) {
            /* The runtime-static half is expensive and usually unchanged;
               re-copy it only when its arrays were replaced. */
            RR_LOS_RUNTIME* held=NULL;
            AcquireSRWLockShared(&g_lock);
            held=g_runtime;
            ReleaseSRWLockShared(&g_lock);
            if(held&&rr_los_runtime_static_unchanged(held,data)){last_full=now;need_full=0;}
        }
        int due=!has_runtime||now-last_runtime>=RR_LOS_RUNTIME_RECAP_MS;
        if(due||static_done) {
            last_runtime=now;
            int refreshed=0;
            if(!need_full) {
                AcquireSRWLockExclusive(&g_lock);
                if(g_runtime&&g_world_id==world&&g_data_id==data) {
                    DWORD t0=GetTickCount();
                    refreshed=rr_los_runtime_refresh(g_runtime,data);
                    if(refreshed) {
                        g_runtime_time=GetTickCount();
                        g_diag.runtime_ms=GetTickCount()-t0;g_diag.refresh_ok++;
                    } else g_diag.refresh_fail++;
                }
                ReleaseSRWLockExclusive(&g_lock);
            }
            if(!refreshed) {
                last_full=GetTickCount();
                DWORD t0=GetTickCount();
                RR_LOS_RUNTIME* cand=rr_los_capture_runtime(data);
                g_diag.runtime_attempts++;g_diag.runtime_ms=GetTickCount()-t0;
                uint64_t w2=0,d2=0;
                if(cand&&source(&w2,&d2)&&world==w2&&data==d2) {
                    AcquireSRWLockExclusive(&g_lock);
                    if(g_world_id==world&&g_data_id==data) {
                        RR_LOS_RUNTIME* old=g_runtime;g_runtime=cand;cand=old;
                        g_runtime_time=GetTickCount();g_diag.runtime_ok++;
                    }
                    ReleaseSRWLockExclusive(&g_lock);
                } else g_diag.runtime_fail++;
                rr_los_runtime_free(cand);
            }
        }

        int ready=0,static_fresh=0,have_static=0;
        AcquireSRWLockShared(&g_lock);
        now=GetTickCount();
        have_static=g_static!=NULL;
        static_fresh=have_static&&g_world_id==world&&now-g_static_time<RR_LOS_STATIC_FRESH_MS;
        ready=static_fresh&&g_runtime&&now-g_runtime_time<RR_LOS_RUNTIME_FRESH_MS;
        ReleaseSRWLockShared(&g_lock);
        /* A slow runtime capture can age the static copy past its window; ask
           for a fresh one on the next tick instead of idling at "loading".
           A failed capture keeps the slower retry cadence above. */
        if(have_static&&!static_fresh)last_static=0;
        publish_state(cfg,ready?2:1);
        Sleep(40);
    }
    AcquireSRWLockExclusive(&g_lock);clear_locked();ReleaseSRWLockExclusive(&g_lock);
    return 0;
}
int rr_los_start(void) {
    if(InterlockedCompareExchange(&g_running,1,0)!=0)return 1;
    g_thread=CreateThread(NULL,0,los_worker,NULL,0,NULL);
    if(!g_thread){InterlockedExchange(&g_running,0);return 0;}return 1;
}
void rr_los_stop(void) {
    InterlockedExchange(&g_running,0);
    if(g_thread){WaitForSingleObject(g_thread,5000);CloseHandle(g_thread);g_thread=NULL;}
}
int rr_los_check(RR_V3 start,RR_V3 end) {
    int result=RR_LOS_UNKNOWN;
    AcquireSRWLockShared(&g_lock);
    DWORD now=GetTickCount();uint64_t world=game_world_addr();
    if(world && world==g_world_id && g_static && g_runtime &&
       now-g_static_time<RR_LOS_STATIC_FRESH_MS && now-g_runtime_time<RR_LOS_RUNTIME_FRESH_MS) {
        int a=rr_los_static_trace(&g_static->geometry,start,end);
        int b=a==RR_LOS_BLOCKED ? RR_LOS_BLOCKED : rr_los_runtime_trace(g_runtime,start,end);
        if(b==RR_LOS_BLOCKED)result=RR_LOS_BLOCKED;
        else if(a==RR_LOS_CLEAR && b==RR_LOS_CLEAR)result=RR_LOS_CLEAR;
    }
    ReleaseSRWLockShared(&g_lock);return result;
}
void rr_los_diag(RR_LOS_DIAG* out) {
    if(!out)return;
    AcquireSRWLockShared(&g_lock);
    *out=g_diag;
    out->static_nodes=g_static?g_static->geometry.node_count:0;
    out->static_bodies=g_static?g_static->geometry.body_count:0;
    out->runtime_static_nodes=g_runtime?g_runtime->static_node_count:0;
    out->runtime_items=g_runtime?g_runtime->dynamic_item_count:0;
    out->runtime_bodies=g_runtime?g_runtime->dynamic_body_count:0;
    ReleaseSRWLockShared(&g_lock);
}
