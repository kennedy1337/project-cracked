/* rr_los_capture.h - Owned static/runtime captures and their cleanup functions.
 *
 * A capture is a snapshot of the game's physics data. Sections the scene has
 * not allocated (a map with no baked static tree, a grid with no items yet)
 * are captured as empty lists, never as a failure: the trace then simply has
 * no geometry of that kind to test. Only a present-but-unreadable object or a
 * backing array replaced while it was copied rejects a capture.
 */
#ifndef RR_LOS_CAPTURE_H
#define RR_LOS_CAPTURE_H
#include <stdint.h>
#include "rr_los_geom.h"

/* The capture is a private read-only copy; the original game is never modified.
 * tree_identity is PhysicsData.BakedStaticTree and nodes_identity is its Nodes
 * array; a rebuild replaces the array, so both must still match for the copy
 * to describe the live scene. */
typedef struct {
    RR_LOS_STATIC geometry;
    uint64_t physics_data, tree_identity, nodes_identity;
} RR_LOS_CAPTURE;
RR_LOS_CAPTURE* rr_los_capture_static(uint64_t physics_data);
void rr_los_capture_free(RR_LOS_CAPTURE* capture);

/* RigidBodyData (0xC8) and the shapes the runtime layer stores inline. */
typedef struct { int type; uint8_t enabled,pad0[3]; int fields[8]; uint8_t shape,pad1[3]; int id; float pos[3],rot[4]; uint8_t tail[128]; } RR_LOS_RUNTIME_BODY;
typedef struct { int links; float min[3],max[3]; int body; uint8_t used,pad[3]; int next; } RR_LOS_GRID_ITEM;
typedef struct { float width,height,length; uint8_t surface,pad[3]; int hit; float restitution,friction; } RR_LOS_RUNTIME_BOX;
typedef struct { float pos[3],rot[4]; } RR_LOS_LOCAL_TRANSFORM;
typedef struct { float size_x,size_z; int nx,nz; float* heights; float offset_min[3],offset_max[3]; } RR_LOS_TERRAIN;

/* Live identities of the runtime layer. The static half (tree, shapes, boxes,
 * local transforms, terrain) is re-copied only when one of these pointers
 * changes; the dynamic half is re-read every refresh. */
typedef struct {
    uint64_t tree,tree_nodes,shapes,bodies,bodies_nodes;
    uint64_t box_list,box_nodes,box_local_ids,locals_list,locals_nodes,terrain_list,terrain_nodes;
    uint64_t grid,items,items_nodes,dynbodies,dynbodies_nodes;
} RR_LOS_RUNTIME_ID;

typedef struct {
    RR_LOS_RUNTIME_ID ident;
    RR_LOS_NODE* static_nodes; int static_node_count,static_root;
    RR_LOS_RUNTIME_BODY* static_bodies; int static_body_count;
    RR_LOS_RUNTIME_BOX* boxes; int box_count;
    int* box_local_ids; int box_local_count;
    RR_LOS_LOCAL_TRANSFORM* locals; int local_count;
    RR_LOS_TERRAIN* terrains; int terrain_count;
    RR_LOS_GRID_ITEM* dynamic_items; int dynamic_item_count;
    RR_LOS_RUNTIME_BODY* dynamic_bodies; int dynamic_body_count;
} RR_LOS_RUNTIME;

/* Full copy of both layers; 0 when the object is not PhysicsData. */
RR_LOS_RUNTIME* rr_los_capture_runtime(uint64_t physics_data);
void rr_los_runtime_free(RR_LOS_RUNTIME* runtime);

/* Read the live identities without copying geometry. */
int rr_los_runtime_identify(uint64_t physics_data, RR_LOS_RUNTIME_ID* out);

/* 1 while the runtime-static layer captured in `runtime` still describes the
 * live scene (its arrays were neither reallocated nor replaced). */
int rr_los_runtime_static_unchanged(const RR_LOS_RUNTIME* runtime, uint64_t physics_data);

/* Re-read only the dynamic grid items and bodies into `runtime`. Return 0 when
 * the arrays were reallocated (a full capture is needed) or a read failed; the
 * capture is left untouched on failure. */
int rr_los_runtime_refresh(RR_LOS_RUNTIME* runtime, uint64_t physics_data);

int rr_los_runtime_trace(const RR_LOS_RUNTIME* runtime, RR_V3 start, RR_V3 end);
#endif
