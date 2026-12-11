// HUD-only reaction. Input, weapon direction and network commands are independent of this draw.
#include "client.h"
#include "frag_feed.h"
#include <float.h>

typedef struct {
    cvar_t *shake, *invert;
} target_settings_t;
static target_settings_t settings[2];
static cvar_t *draw_entities;
static byte *target_mask;
static float *target_depth;
static size_t target_capacity;

void CH_ShutdownTargets(void)
{
    Z_Free(target_mask); Z_Free(target_depth);
    target_mask=NULL;target_depth=NULL;target_capacity=0;
}

void CH_InitTargets(void)
{
    int flags=CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL;
    settings[0].shake=Cvar_Get("ch_target_shake","0",flags);
    settings[0].invert=Cvar_Get("ch_target_invert","0",flags);
    settings[1].shake=Cvar_Get("cl_zoom_ch_target_shake","0",flags);
    settings[1].invert=Cvar_Get("cl_zoom_ch_target_invert","0",flags);
    draw_entities=Cvar_FindVar("gl_drawentities");
}

float CH_MaxTargetShake(bool zoom)
{
    return Q_clipf(settings[zoom].shake->value, 0, 8);
}

bool CH_TargetEnabled(bool zoom)
{
    return settings[zoom].shake && (settings[zoom].shake->value>0 || settings[zoom].invert->integer);
}

typedef struct {
    vec3_t mins,maxs;
    bool enemy;
} target_box_t;

static bool is_enemy(const entity_t *e)
{
    int n=e->menu_model_number;
    if (e->model_group==MODEL_GROUP_MONSTERS) {
        const centity_state_t *s=&cl_entities[n].current;
        return s->modelindex>0 && s->modelindex<cl.csr.max_models &&
               !Q_stristr(cl.configstrings[cl.csr.models+s->modelindex],"/insane/");
    }
    int me=cl.frame.clientNum, other=n-1;
    if (e->model_group!=MODEL_GROUP_PLAYERS || other==me || other<0 || other>=cl.maxclients ||
        me<0 || me>=cl.maxclients) return false;
    return CL_PresentationOpponents(me,other);
}

static void view_ray(const crosshair_raster_t *r,float x,float y,vec3_t ray)
{
    VectorMA(r->axis[0],(x-r->cx)/r->fx,r->axis[1],ray);
    VectorMA(ray,(r->cy-y)/r->fy,r->axis[2],ray);
}

static float box_depth(const vec3_t eye,const vec3_t ray,const target_box_t *b,float far_depth)
{
    float near=0,far=far_depth;
    for (int i=0;i<3;i++) {
        if (fabsf(ray[i])<1e-8f) {
            if (eye[i]<b->mins[i] || eye[i]>b->maxs[i]) return far_depth;
        } else {
            float a=(b->mins[i]-eye[i])/ray[i],z=(b->maxs[i]-eye[i])/ray[i];
            near=max(near,min(a,z)); far=min(far,max(a,z));
            if (near>far) return far_depth;
        }
    }
    return near;
}

static bool box_on_screen(const crosshair_raster_t *r,const target_box_t *b)
{
    int all=31;
    for (int i=0;i<8;i++) {
        vec3_t p;
        for (int j=0;j<3;j++) p[j]=((i&(1<<j))?b->maxs[j]:b->mins[j])-r->eye[j];
        float z=DotProduct(p,r->axis[0]),x=DotProduct(p,r->axis[1])*r->fx,y=-DotProduct(p,r->axis[2])*r->fy;
        int clip=(z<=0) | ((x<(r->mask.left-r->cx)*z)<<1) | ((x>(r->mask.left+r->mask.w-r->cx)*z)<<2) |
                 ((y<(r->mask.top-r->cy)*z)<<3) | ((y>(r->mask.top+r->mask.h-r->cy)*z)<<4);
        all &= clip;
    }
    return !all;
}

static bool unobstructed(const crosshair_raster_t *r,float x,float y,float depth,float half_w,float half_h)
{
    vec3_t dir,end,mins,maxs;
    view_ray(r,x,y,dir); VectorMA(r->eye,depth,dir,end);
    for (int i=0;i<3;i++) {
        maxs[i]=depth*(fabsf(r->axis[1][i])*half_w/r->fx+fabsf(r->axis[2][i])*half_h/r->fy);
        mins[i]=-maxs[i];
    }
    trace_t tr;
    CL_TraceWorldBrushes(&tr,r->eye,end,mins,maxs,MASK_SOLID);
    return tr.fraction==1 && !tr.startsolid;
}

// A clear swept ray certifies the whole tile. Only boundaries against a wall
// or moving brush need individual pixel rays.
static bool clip_model_to_world(crosshair_raster_t *r)
{
    crosshair_mask_t *m=&r->mask;
    bool any=false;
    float dx=m->w/m->width,dy=m->h/m->height;
    for (int j=0;j<m->height;j+=8) for (int i=0;i<m->width;i+=8) {
        int bottom=min(j+8,m->height),right=min(i+8,m->width);
        float far=0;
        for (int y=j;y<bottom;y++) for (int x=i;x<right;x++) {
            int k=y*m->width+x;
            if (m->enemy[k]) far=max(far,1.f/m->depth[k]);
        }
        if (!far) continue;
        if (unobstructed(r,m->left+(i+right)*.5f*dx,m->top+(j+bottom)*.5f*dy,far,(right-i)*.5f*dx,(bottom-j)*.5f*dy)) {
            any=true;continue;
        }
        for (int y=j;y<bottom;y++) for (int x=i;x<right;x++) {
            int k=y*m->width+x;
            if (m->enemy[k]) {
                m->enemy[k]=unobstructed(r,m->left+(x+.5f)*dx,m->top+(y+.5f)*dy,1.f/m->depth[k],0,0);
                any |= m->enemy[k];
            }
        }
    }
    return any;
}

void CH_BeginTarget(bool zoom, const crosshair_sample_t *s,int center_x,int center_y)
{
    if (!draw_entities) draw_entities=Cvar_FindVar("gl_drawentities");
    const target_settings_t *opt=&settings[zoom];
    float amplitude=CH_MaxTargetShake(zoom);
    bool inverse=opt->invert->integer!=0;
    if ((!amplitude && !inverse) || !s->style || !((color_t){.u32=s->color}).u8[3] || !cl.bsp || !cl.frame.valid ||
        !cl.refdef.width || !cl.refdef.height || (draw_entities && !draw_entities->integer)) return;
    if (!s->design_scale && !s->pic) return;
    const refdef_t *fd=&cl.refdef;
    float scale=s->hud_scale;
    float cx=(center_x+s->x)/scale,cy=(center_y+s->y)/scale;
    float w=s->design_scale ? (2*CH_DesignReach(&s->design)+3)*s->design_scale/scale : s->width/scale;
    float h=s->design_scale ? w : s->height/scale;
    if (w<=0 || h<=0) return;
    crosshair_raster_t r={0};
    r.cx=fd->x+fd->width*.5f; r.cy=fd->y+fd->height*.5f;
    r.fx=fd->width/(2*tanf(fd->fov_x*(float)M_PI/360));r.fy=fd->height/(2*tanf(fd->fov_y*(float)M_PI/360));
    VectorCopy(fd->vieworg,r.eye);AngleVectors(fd->viewangles,r.axis[0],r.axis[1],r.axis[2]);
    float pad=2+ceilf(amplitude/scale);
    r.mask.left=floorf(cx-w*.5f-pad);r.mask.top=floorf(cy-h*.5f-pad);
    r.mask.w=ceilf(cx+w*.5f+pad)-r.mask.left; r.mask.h=ceilf(cy+h*.5f+pad)-r.mask.top;
    static target_box_t boxes[MAX_ENTITIES];
    int count=0;bool box_candidate=false,mesh_candidate=false;
    for (int i=0;i<fd->num_entities && count<MAX_ENTITIES;i++) {
        const entity_t *e=&fd->entities[i];
        int n=e->menu_model_number;
        if (n<=0 || n>=MAX_EDICTS || n==cl.frame.clientNum+1 || (e->flags & (RF_VIEWERMODEL|RF_WEAPONMODEL)) ||
            ((e->flags&RF_TRANSLUCENT) && e->alpha<=0)) continue;
        bool enemy=is_enemy(e);
        if (inverse && enemy && !mesh_candidate) mesh_candidate=R_CrosshairModelMightCover(e,&r);
        if (!amplitude) continue;
        const centity_t *ce=&cl_entities[n];
        if (!ce->current.solid || ce->current.solid==PACKED_BSP) continue;
        target_box_t *b=&boxes[count];
        VectorAdd(ce->lerp_origin,ce->mins,b->mins);VectorAdd(ce->lerp_origin,ce->maxs,b->maxs);
        if (!box_on_screen(&r,b)) continue;
        b->enemy=enemy;box_candidate|=enemy;count++;
    }
    if (box_candidate) {
        static struct { bool ready; qhandle_t pic; crosshair_design_t shape; byte weights[CH_WEIGHT_GRID*CH_WEIGHT_GRID]; } cached[2];
        if (!s->design_scale || !cached[zoom].ready || s->pic!=cached[zoom].pic || memcmp(&s->design,&cached[zoom].shape,sizeof(s->design))) {
            cached[zoom].shape=s->design; cached[zoom].pic=s->pic;cached[zoom].ready=true;
            R_CrosshairWeights(s->design_scale?&s->design:NULL,s->pic,cached[zoom].weights);
        }
        int total=0,hit=0;
        for (int j=0;j<CH_WEIGHT_GRID;j++) for (int i=0;i<CH_WEIGHT_GRID;i++) {
            int weight=cached[zoom].weights[j*CH_WEIGHT_GRID+i];
            if (!weight) continue;
            total+=weight;
            float x=cx+((i+.5f)/CH_WEIGHT_GRID-.5f)*w,y=cy+((j+.5f)/CH_WEIGHT_GRID-.5f)*h;
            vec3_t ray; view_ray(&r,x,y,ray);
            float nearest=FLT_MAX;bool hostile=false;
            for (int k=0;k<count;k++) {
                float z=box_depth(r.eye,ray,&boxes[k],nearest);
                if (z<nearest) {nearest=z;hostile=boxes[k].enemy;}
            }
            if (hostile && unobstructed(&r,x,y,nearest,0,0)) hit+=weight;
        }
        if (hit && total) {
            float a=amplitude*hit/total*.7071f;
            float t=(cls.realtime%10000)*.001f;
            R_SetCrosshairMotion(a*sinf(t*2*M_PIf*11),a*sinf(t*2*M_PIf*13+.8f));
        }
    }
    if (!mesh_candidate) return;
    int content_w,content_h;
    R_GetPresentationRect(NULL,NULL,&content_w,&content_h);
    float right=min(r.mask.left+r.mask.w,(float)content_w),bottom=min(r.mask.top+r.mask.h,(float)content_h);
    r.mask.left=max(r.mask.left,0.f);r.mask.top=max(r.mask.top,0.f);
    r.mask.w=right-r.mask.left;r.mask.h=bottom-r.mask.top;
    if (r.mask.w<1 || r.mask.h<1) return;
    r.mask.width=(int)r.mask.w;r.mask.height=(int)r.mask.h;
    size_t area=(size_t)r.mask.width*r.mask.height;
    if (area>target_capacity) {
        target_mask=Z_Realloc(target_mask,area);target_depth=Z_Realloc(target_depth,area*sizeof(*target_depth));
        target_capacity=area;
    }
    memset(target_mask,0,area);memset(target_depth,0,area*sizeof(*target_depth));
    r.mask.enemy=target_mask;r.mask.depth=target_depth;
    for (int i=0;i<fd->num_entities;i++) {
        entity_t *e=&fd->entities[i];
        if (e->menu_model_number>0) R_RasterCrosshairModel(e,&r,is_enemy(e));
        else if (e->flags & RF_WEAPONMODEL && e->model_group==MODEL_GROUP_VIEWWEAPON)
            R_RasterCrosshairModel(e,&r,false);
    }
    if (clip_model_to_world(&r)) R_SetCrosshairMask(&r.mask);
}
