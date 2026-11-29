/* rr_los_capture.c - Copy bounded physics data into reader-owned memory.
 *
 * A section the scene has not allocated yet (a map with no baked static tree,
 * a grid with no items) is copied as an empty list; the trace then has no
 * geometry of that kind to test. Only a present-but-unreadable object, or a
 * backing array replaced while it was copied, rejects a capture. That keeps the
 * snapshot obtainable in a scene whose bodies and grid mutate every tick.
 */
#include "rr_los_capture.h"
#include "rr_mem.h"
#include "rr_unity.h"
#include <stdlib.h>
#include <string.h>

#define LIMIT_NODES 1048576u
#define LIMIT_SHAPES 1048576u
#define LIMIT_HULLS 65536u

static int read_chunked(uint64_t at,void* out,size_t size) {
    if(!PL(at)||!out||!size)return 0;
    for(size_t offset=0;offset<size;) {
        size_t n=size-offset;if(n>0x10000)n=0x10000;
        if(!rr_read(at+offset,(char*)out+offset,n))return 0;
        offset+=n;
    }
    return 1;
}
static int class_has(uint64_t obj,const char* expected) {
    char name[96];return PL(obj) && u_class_name(rr_u64(obj),name,sizeof(name)) && strstr(name,expected)!=NULL;
}
/* Copy a managed array. A scene that has not allocated the backing array yet
 * yields an empty buffer; NULL means the array is present but unreadable. */
static void* read_array(uint64_t array,size_t stride,unsigned limit,int* count) {
    uint64_t n=0;*count=0;
    if(!PL(array))return calloc(1,1);
    if(!rr_read(array+U_ARR_LEN,&n,8)||n>limit||n>SIZE_MAX/stride)return NULL;
    if(n==0)return calloc(1,1);
    void* p=malloc((size_t)n*stride);if(!p)return NULL;
    if(!read_chunked(array+U_ARR_DATA,p,(size_t)n*stride)){free(p);return NULL;}
    *count=(int)n;return p;
}
/* Nodes of a PhysicsLinkedListData<T>. An absent list is empty; a present list
 * of another class is a layout mismatch and rejects the capture. */
static void* read_list_nodes(uint64_t list,size_t stride,unsigned limit,int* count,uint64_t* array_identity) {
    *count=0;if(array_identity)*array_identity=0;
    if(!PL(list))return calloc(1,1);
    if(!class_has(list,"PhysicsLinkedListData"))return NULL;
    uint64_t array=rr_u64(list+0x10);if(array_identity)*array_identity=array;
    return read_array(array,stride,limit,count);
}
void rr_los_capture_free(RR_LOS_CAPTURE* c) {
    if(!c)return;
    RR_LOS_STATIC* s=&c->geometry;
    if(s->hull_data)for(int i=0;i<s->hull_data_count;++i)free(s->hull_data[i].planes);
    free(s->hull_data);free(s->hulls);free(s->capsules);free(s->triangles);free(s->boxes);free(s->bodies);free(s->nodes);free(c);
}
RR_LOS_CAPTURE* rr_los_capture_static(uint64_t data) {
    if(!class_has(data,"PhysicsData"))return NULL;
    RR_LOS_CAPTURE* c=(RR_LOS_CAPTURE*)calloc(1,sizeof(*c));if(!c)return NULL;
    RR_LOS_STATIC* s=&c->geometry;
    unsigned char* raw=NULL;
    int hull_count=0;
    uint64_t tree_array=0,body_array=0,shape_list[5]={0,0,0,0,0},shape_array[5]={0,0,0,0,0};
    c->physics_data=data;s->root=-1;
    uint64_t tree=rr_u64(data+0x18),shapes=rr_u64(data+0x20),bodies=rr_u64(data+0x28);
    /* BakedStaticTree (PhysicsData+0x18) and BakedStaticShapes (+0x20) are only
       allocated for a pre-baked map. Absent means an empty static layer. */
    if(PL(tree)) {
        if(!class_has(tree,"BVHTreeData"))goto fail;
        tree_array=rr_u64(tree+0x10);
        c->tree_identity=tree;c->nodes_identity=tree_array;
        s->root=rr_i32(tree+0x18);
        s->nodes=(RR_LOS_NODE*)read_array(tree_array,sizeof(*s->nodes),LIMIT_NODES,&s->node_count);
        if(!s->nodes)goto fail;
    }
    if(PL(shapes)) {
        if(!class_has(shapes,"PhysicsStaticShapesData"))goto fail;
        for(int i=0;i<5;++i)shape_list[i]=rr_u64(shapes+0x10+(uint64_t)i*8);
        s->boxes=(RR_LOS_BOX*)read_list_nodes(shape_list[0],sizeof(*s->boxes),LIMIT_SHAPES,&s->box_count,&shape_array[0]);
        s->triangles=(RR_LOS_TRI*)read_list_nodes(shape_list[1],sizeof(*s->triangles),LIMIT_SHAPES,&s->triangle_count,&shape_array[1]);
        s->capsules=(RR_LOS_CAPSULE*)read_list_nodes(shape_list[2],sizeof(*s->capsules),LIMIT_SHAPES,&s->capsule_count,&shape_array[2]);
        s->hulls=(RR_LOS_HULL*)read_list_nodes(shape_list[3],sizeof(*s->hulls),LIMIT_SHAPES,&s->hull_count,&shape_array[3]);
        raw=(unsigned char*)read_list_nodes(shape_list[4],96,LIMIT_HULLS,&hull_count,&shape_array[4]);
        if(!s->boxes||!s->triangles||!s->capsules||!s->hulls||!raw)goto fail;
        s->hull_data=(RR_LOS_HULL_DATA*)calloc(hull_count?(size_t)hull_count:1,sizeof(*s->hull_data));
        if(!s->hull_data)goto fail;
        s->hull_data_count=hull_count;
        for(int i=0;i<hull_count;++i) {
            const unsigned char* h=raw+(size_t)i*96;uint64_t planes=0;int n=0,faces=0;
            memcpy(&faces,h+8,4);memcpy(&planes,h+0x40,8);memcpy(&n,h+0x48,4);
            if(!PL(planes)||n<4||n>1024||faces!=n)continue;
            RR_LOS_PLANE* p=(RR_LOS_PLANE*)malloc((size_t)n*sizeof(*p));if(!p)continue;
            if(!read_chunked(planes,p,(size_t)n*sizeof(*p))){free(p);continue;}
            s->hull_data[i].planes=p;s->hull_data[i].count=n;
        }
    } else {
        s->boxes=(RR_LOS_BOX*)calloc(1,1);s->triangles=(RR_LOS_TRI*)calloc(1,1);
        s->capsules=(RR_LOS_CAPSULE*)calloc(1,1);s->hulls=(RR_LOS_HULL*)calloc(1,1);
        if(!s->boxes||!s->triangles||!s->capsules||!s->hulls)goto fail;
    }
    s->bodies=(RR_LOS_BODY*)read_list_nodes(bodies,sizeof(*s->bodies),LIMIT_SHAPES,&s->body_count,&body_array);
    if(!s->bodies)goto fail;
    free(raw);raw=NULL;
    if(s->root < -1 || s->root>=s->node_count)goto fail;
    /* Reject a scene or backing array that changed during capture. Contents may
       change freely: the copy stays self-consistent, while a replaced array
       would make it describe nothing. */
    if(rr_u64(data+0x18)!=tree || rr_u64(data+0x20)!=shapes || rr_u64(data+0x28)!=bodies)goto fail;
    if(PL(tree) && rr_u64(tree+0x10)!=tree_array)goto fail;
    if(PL(bodies) && rr_u64(bodies+0x10)!=body_array)goto fail;
    for(int i=0;i<5;++i)
        if(PL(shape_list[i]) && rr_u64(shape_list[i]+0x10)!=shape_array[i])goto fail;
    return c;
fail:
    free(raw);
    rr_los_capture_free(c);
    return NULL;
}

typedef char runtime_body_size[sizeof(RR_LOS_RUNTIME_BODY)==204?1:-1];
typedef char runtime_item_size[sizeof(RR_LOS_GRID_ITEM)==40?1:-1];
typedef char runtime_box_size[sizeof(RR_LOS_RUNTIME_BOX)==28?1:-1];
typedef char runtime_local_size[sizeof(RR_LOS_LOCAL_TRANSFORM)==28?1:-1];

void rr_los_runtime_free(RR_LOS_RUNTIME* r) {
    if(!r)return;
    if(r->terrains)for(int i=0;i<r->terrain_count;++i)free(r->terrains[i].heights);
    free(r->terrains);
    free(r->static_nodes);free(r->static_bodies);free(r->boxes);free(r->box_local_ids);
    free(r->locals);free(r->dynamic_items);free(r->dynamic_bodies);free(r);
}

/* Live identities of both runtime layers (PhysicsData 0x38..0x68). */
static void ident_read(uint64_t data,RR_LOS_RUNTIME_ID* id) {
    memset(id,0,sizeof(*id));
    id->tree=rr_u64(data+0x38);id->shapes=rr_u64(data+0x40);id->bodies=rr_u64(data+0x48);
    id->grid=rr_u64(data+0x58);id->dynbodies=rr_u64(data+0x68);
    if(PL(id->tree))id->tree_nodes=rr_u64(id->tree+0x10);
    if(PL(id->bodies))id->bodies_nodes=rr_u64(id->bodies+0x10);
    if(PL(id->shapes)) {
        id->box_list=rr_u64(id->shapes+0x20);
        id->locals_list=rr_u64(id->shapes+0x60);
        id->terrain_list=rr_u64(id->shapes+0x48);
    }
    if(PL(id->box_list)) {
        id->box_nodes=rr_u64(id->box_list+0x10);
        id->box_local_ids=rr_u64(id->box_list+0x18);
    }
    if(PL(id->locals_list))id->locals_nodes=rr_u64(id->locals_list+0x10);
    if(PL(id->terrain_list))id->terrain_nodes=rr_u64(id->terrain_list+0x10);
    if(PL(id->grid))id->items=rr_u64(id->grid+0x38);
    if(PL(id->items))id->items_nodes=rr_u64(id->items+0x10);
    if(PL(id->dynbodies))id->dynbodies_nodes=rr_u64(id->dynbodies+0x10);
}
int rr_los_runtime_identify(uint64_t data,RR_LOS_RUNTIME_ID* out) {
    if(!out||!class_has(data,"PhysicsData"))return 0;
    ident_read(data,out);return 1;
}
int rr_los_runtime_static_unchanged(const RR_LOS_RUNTIME* r,uint64_t data) {
    RR_LOS_RUNTIME_ID live;
    if(!r||!rr_los_runtime_identify(data,&live))return 0;
    return live.tree==r->ident.tree && live.tree_nodes==r->ident.tree_nodes &&
           live.shapes==r->ident.shapes && live.bodies==r->ident.bodies &&
           live.bodies_nodes==r->ident.bodies_nodes && live.box_list==r->ident.box_list &&
           live.box_nodes==r->ident.box_nodes && live.box_local_ids==r->ident.box_local_ids &&
           live.locals_list==r->ident.locals_list && live.locals_nodes==r->ident.locals_nodes &&
           live.terrain_list==r->ident.terrain_list && live.terrain_nodes==r->ident.terrain_nodes;
}
/* Dynamic grid items and bodies. The item's own Used flag decides whether it is
 * live, so no cross-field walk (Root/Count/Next) can fail on mid-tick churn. */
static int read_dynamic(RR_LOS_RUNTIME* r,const RR_LOS_RUNTIME_ID* id) {
    RR_LOS_GRID_ITEM* items=NULL;RR_LOS_RUNTIME_BODY* bodies=NULL;
    int item_count=0,body_count=0;
    if(PL(id->items)) {
        if(!class_has(id->items,"PhysicsLinkedListData"))return 0;
        items=(RR_LOS_GRID_ITEM*)read_array(id->items_nodes,sizeof(*items),LIMIT_SHAPES,&item_count);
        if(!items)return 0;
    } else items=(RR_LOS_GRID_ITEM*)calloc(1,1);
    if(PL(id->dynbodies)) {
        if(!class_has(id->dynbodies,"PhysicsLinkedListData")){free(items);return 0;}
        bodies=(RR_LOS_RUNTIME_BODY*)read_array(id->dynbodies_nodes,sizeof(*bodies),LIMIT_SHAPES,&body_count);
        if(!bodies){free(items);return 0;}
    } else bodies=(RR_LOS_RUNTIME_BODY*)calloc(1,1);
    if(!items||!bodies){free(items);free(bodies);return 0;}
    if((PL(id->items) && rr_u64(id->items+0x10)!=id->items_nodes) ||
       (PL(id->dynbodies) && rr_u64(id->dynbodies+0x10)!=id->dynbodies_nodes)) {
        free(items);free(bodies);return 0;
    }
    free(r->dynamic_items);free(r->dynamic_bodies);
    r->dynamic_items=items;r->dynamic_item_count=item_count;
    r->dynamic_bodies=bodies;r->dynamic_body_count=body_count;
    r->ident.items=id->items;r->ident.items_nodes=id->items_nodes;
    r->ident.dynbodies=id->dynbodies;r->ident.dynbodies_nodes=id->dynbodies_nodes;
    return 1;
}
int rr_los_runtime_refresh(RR_LOS_RUNTIME* r,uint64_t data) {
    RR_LOS_RUNTIME_ID live;
    if(!r||!rr_los_runtime_identify(data,&live))return 0;
    if(live.items!=r->ident.items || live.items_nodes!=r->ident.items_nodes ||
       live.dynbodies!=r->ident.dynbodies || live.dynbodies_nodes!=r->ident.dynbodies_nodes)return 0;
    return read_dynamic(r,&live);
}
RR_LOS_RUNTIME* rr_los_capture_runtime(uint64_t data) {
    if(!class_has(data,"PhysicsData"))return NULL;
    RR_LOS_RUNTIME_ID id;
    if(!rr_los_runtime_identify(data,&id))return NULL;
    RR_LOS_RUNTIME* r=(RR_LOS_RUNTIME*)calloc(1,sizeof(*r));if(!r)return NULL;
    unsigned char* rawterrain=NULL;uint8_t* terrain_needed=NULL;int terrain_count=0;
    r->ident=id;r->static_root=-1;
    /* RuntimeStaticTree/Shapes/Bodies (0x38/0x40/0x48) hold geometry added after
       load. Any of them may be absent; only a wrong class is an error. */
    if(PL(id.tree)) {
        if(!class_has(id.tree,"BVHTreeData"))goto fail;
        r->static_root=rr_i32(id.tree+0x18);
        r->static_nodes=(RR_LOS_NODE*)read_array(id.tree_nodes,sizeof(*r->static_nodes),LIMIT_NODES,&r->static_node_count);
        if(!r->static_nodes)goto fail;
    } else {
        r->static_nodes=(RR_LOS_NODE*)calloc(1,1);
        if(!r->static_nodes)goto fail;
    }
    r->static_bodies=(RR_LOS_RUNTIME_BODY*)read_list_nodes(id.bodies,sizeof(*r->static_bodies),LIMIT_SHAPES,&r->static_body_count,NULL);
    if(!r->static_bodies)goto fail;
    if(PL(id.shapes)) {
        if(!class_has(id.shapes,"PhysicsShapesData"))goto fail;
        if(PL(id.box_list)) {
            if(!class_has(id.box_list,"PhysicsShapeLinkedListData"))goto fail;
            r->boxes=(RR_LOS_RUNTIME_BOX*)read_array(id.box_nodes,sizeof(*r->boxes),LIMIT_SHAPES,&r->box_count);
            r->box_local_ids=(int*)read_array(id.box_local_ids,sizeof(int),LIMIT_SHAPES,&r->box_local_count);
            if(!r->boxes||!r->box_local_ids)goto fail;
        } else {
            r->boxes=(RR_LOS_RUNTIME_BOX*)calloc(1,1);
            r->box_local_ids=(int*)calloc(1,1);
            if(!r->boxes||!r->box_local_ids)goto fail;
        }
        r->locals=(RR_LOS_LOCAL_TRANSFORM*)read_list_nodes(id.locals_list,sizeof(*r->locals),LIMIT_SHAPES,&r->local_count,NULL);
        if(!r->locals)goto fail;
        rawterrain=(unsigned char*)read_list_nodes(id.terrain_list,96,65536,&terrain_count,NULL);
        if(!rawterrain)goto fail;
        r->terrains=(RR_LOS_TERRAIN*)calloc(terrain_count?(size_t)terrain_count:1,sizeof(*r->terrains));
        if(!r->terrains)goto fail;
        r->terrain_count=terrain_count;
        terrain_needed=(uint8_t*)calloc(terrain_count?(size_t)terrain_count:1,1);
        if(!terrain_needed)goto fail;
        for(int i=0;i<r->static_node_count;++i) {
            RR_LOS_NODE* node=&r->static_nodes[i];
            if(node->left>=0||node->right>=0||node->body<0||node->body>=r->static_body_count)continue;
            RR_LOS_RUNTIME_BODY* b=&r->static_bodies[node->body];
            if(b->enabled&&b->fields[1]==i&&b->shape==7&&b->id>=0&&b->id<terrain_count)terrain_needed[b->id]=1;
        }
        for(int i=0;i<terrain_count;++i) {
            if(!terrain_needed[i])continue;
            const unsigned char* p=rawterrain+(size_t)i*96;RR_LOS_TERRAIN* t=&r->terrains[i];uint64_t heights=0;int count=0;
            memcpy(&t->size_x,p,4);memcpy(&t->size_z,p+4,4);memcpy(&t->nx,p+8,4);memcpy(&t->nz,p+12,4);memcpy(&heights,p+0x18,8);
            memcpy(t->offset_min,p+0x40,12);memcpy(t->offset_max,p+0x4c,12);
            if(t->nx<2||t->nz<2||t->nx>8192||t->nz>8192||(uint64_t)t->nx*t->nz>16777216u)continue;
            t->heights=(float*)read_array(heights,sizeof(float),16777216u,&count);
            if(count!=t->nx*t->nz){free(t->heights);t->heights=NULL;}
        }
    } else {
        r->boxes=(RR_LOS_RUNTIME_BOX*)calloc(1,1);
        r->box_local_ids=(int*)calloc(1,1);
        r->locals=(RR_LOS_LOCAL_TRANSFORM*)calloc(1,1);
        r->terrains=(RR_LOS_TERRAIN*)calloc(1,1);
        if(!r->boxes||!r->box_local_ids||!r->locals||!r->terrains)goto fail;
    }
    free(terrain_needed);terrain_needed=NULL;
    free(rawterrain);rawterrain=NULL;
    if(!read_dynamic(r,&id))goto fail;
    if(r->static_node_count>0 && (r->static_root<0||r->static_root>=r->static_node_count))goto fail;
    /* Reject a layer whose arrays were replaced while being copied. Body
       contents, the tree root and the grid's used-list legitimately change
       every tick and must not invalidate the snapshot. A short
       LocalTransformIds array is not fatal either: runtime_box() answers
       UNKNOWN for a box whose local transform is missing. */
    if(rr_u64(data+0x38)!=id.tree||rr_u64(data+0x40)!=id.shapes||rr_u64(data+0x48)!=id.bodies||
       rr_u64(data+0x58)!=id.grid||rr_u64(data+0x68)!=id.dynbodies)goto fail;
    if(PL(id.tree)&&rr_u64(id.tree+0x10)!=id.tree_nodes)goto fail;
    if(PL(id.bodies)&&rr_u64(id.bodies+0x10)!=id.bodies_nodes)goto fail;
    if(PL(id.shapes)&&(rr_u64(id.shapes+0x20)!=id.box_list||rr_u64(id.shapes+0x60)!=id.locals_list||
       rr_u64(id.shapes+0x48)!=id.terrain_list))goto fail;
    if(PL(id.box_list)&&(rr_u64(id.box_list+0x10)!=id.box_nodes||rr_u64(id.box_list+0x18)!=id.box_local_ids))goto fail;
    if(PL(id.locals_list)&&rr_u64(id.locals_list+0x10)!=id.locals_nodes)goto fail;
    if(PL(id.terrain_list)&&rr_u64(id.terrain_list+0x10)!=id.terrain_nodes)goto fail;
    return r;
fail:
    free(terrain_needed);free(rawterrain);
    rr_los_runtime_free(r);
    return NULL;
}
