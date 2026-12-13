// Optional trail artwork. No simulation, renderer or gameplay random state is
// consumed here. Event times use the same clock as the stock temporary effects.
#include "trail_fx.h"
#include "ghost.h"
#include "client/esports.h"
#include "q2prox_particle_family.h"
#include "common/cmodel.h"

#define SETTINGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)
static cvar_t *rocket_style;
static cvar_t *rocket_radius;
static cvar_t *rocket_density;
static cvar_t *rocket_time;
static cvar_t *rocket_alpha;
static cvar_t *rocket_fire;
static cvar_t *rocket_fire_alpha;
static cvar_t *rocket_glow;
static cvar_t *rocket_bubbles;
static cvar_t *rocket_blast;
static cvar_t *rail_style;
static cvar_t *rail_width;
static cvar_t *rail_time;
static cvar_t *rail_alpha;
static cvar_t *rail_glow;
static cvar_t *rail_radius;
static cvar_t *rail_spacing;
static cvar_t *rail_pitch;
static cvar_t *rail_size;
static cvar_t *rail_speed;
static cvar_t *rail_shell_time;
static cvar_t *rail_shell_alpha;
static cvar_t *rail_flash;
static cvar_t *rail_mark;
static cvar_t *rail_mark_time;
static cvar_t *rail_sparks;
static cvar_t *rail_spark_size;
static cvar_t *rail_spark_time;
static cvar_t *rail_spark_speed;
static cvar_t *rail_core_r;
static cvar_t *rail_core_g;
static cvar_t *rail_core_b;
static cvar_t *rail_shell_r;
static cvar_t *rail_shell_g;
static cvar_t *rail_shell_b;
static cvar_t *rocket_smoke_r;
static cvar_t *rocket_smoke_g;
static cvar_t *rocket_smoke_b;
static cvar_t *rocket_custom;
static cvar_t *rocket_flame_r;
static cvar_t *rocket_flame_g;
static cvar_t *rocket_flame_b;

void Trail_Init(void)
{
    rocket_style = Cvar_Get("cl_fxrocket_style", "0", SETTINGS);
    rocket_radius = Cvar_Get("cl_fxrocket_radius", "16", SETTINGS);
    rocket_density = Cvar_Get("cl_fxrocket_density", "1", SETTINGS);
    rocket_time = Cvar_Get("cl_fxrocket_time", "1.2", SETTINGS);
    rocket_alpha = Cvar_Get("cl_fxrocket_alpha", "0.55", SETTINGS);
    rocket_fire = Cvar_Get("cl_fxrocket_fire", "1", SETTINGS);
    rocket_fire_alpha = Cvar_Get("cl_fxrocket_fire_alpha", "1", SETTINGS);
    rocket_glow = Cvar_Get("cl_fxrocket_glow", "0.65", SETTINGS);
    rocket_bubbles = Cvar_Get("cl_fxrocket_bubbles", "1", SETTINGS);
    rocket_blast = Cvar_Get("cl_fxrocket_blast", "0", SETTINGS);
    rail_style = Cvar_Get("cl_fxrail_style", "0", SETTINGS);
    rail_width = Cvar_Get("cl_fxrail_width", "2", SETTINGS);
    rail_time = Cvar_Get("cl_fxrail_time", "1", SETTINGS);
    rail_alpha = Cvar_Get("cl_fxrail_alpha", "1", SETTINGS);
    rail_glow = Cvar_Get("cl_fxrail_glow", "0.65", SETTINGS);
    rail_radius = Cvar_Get("cl_fxrail_radius", "6", SETTINGS);
    rail_spacing = Cvar_Get("cl_fxrail_spacing", "28", SETTINGS);
    rail_pitch = Cvar_Get("cl_fxrail_pitch", "52", SETTINGS);
    rail_size = Cvar_Get("cl_fxrail_size", "2.5", SETTINGS);
    rail_speed = Cvar_Get("cl_fxrail_speed", "6", SETTINGS);
    rail_shell_time = Cvar_Get("cl_fxrail_shell_time", "0.8", SETTINGS);
    rail_shell_alpha = Cvar_Get("cl_fxrail_shell_alpha", "0.9", SETTINGS);
    rail_flash = Cvar_Get("cl_fxrail_flash", "0", SETTINGS);
    rail_mark = Cvar_Get("cl_fxrail_mark", "0", SETTINGS);
    rail_mark_time = Cvar_Get("cl_fxrail_mark_time", "0.6", SETTINGS);
    rail_sparks = Cvar_Get("cl_fxrail_sparks", "0", SETTINGS);
    rail_spark_size = Cvar_Get("cl_fxrail_spark_size", "2", SETTINGS);
    rail_spark_time = Cvar_Get("cl_fxrail_spark_time", "0.4", SETTINGS);
    rail_spark_speed = Cvar_Get("cl_fxrail_spark_speed", "90", SETTINGS);
    rail_core_r = Cvar_Get("cl_fxrail_core_r", "175", SETTINGS);
    rail_core_g = Cvar_Get("cl_fxrail_core_g", "242", SETTINGS);
    rail_core_b = Cvar_Get("cl_fxrail_core_b", "255", SETTINGS);
    rail_shell_r = Cvar_Get("cl_fxrail_shell_r", "30", SETTINGS);
    rail_shell_g = Cvar_Get("cl_fxrail_shell_g", "148", SETTINGS);
    rail_shell_b = Cvar_Get("cl_fxrail_shell_b", "255", SETTINGS);
    rocket_smoke_r = Cvar_Get("cl_fxrocket_smoke_r", "177", SETTINGS);
    rocket_smoke_g = Cvar_Get("cl_fxrocket_smoke_g", "184", SETTINGS);
    rocket_smoke_b = Cvar_Get("cl_fxrocket_smoke_b", "199", SETTINGS);
    rocket_custom = Cvar_Get("cl_fxrocket_custom", "0", SETTINGS);
    rocket_flame_r = Cvar_Get("cl_fxrocket_flame_r", "255", SETTINGS);
    rocket_flame_g = Cvar_Get("cl_fxrocket_flame_g", "129", SETTINGS);
    rocket_flame_b = Cvar_Get("cl_fxrocket_flame_b", "43", SETTINGS);
}

enum { RINGS=1, SPIRAL, HELIX, PLASMA, ELECTRIC, MINIMAL };
enum { SOFT=1, COMET, BLUE };
typedef struct {
    int time, style;
    vec3_t start, end, normal;
    bool wall;
} shot_t;
typedef struct {
    int time;
    vec3_t org, dir;
    bool wet;
    unsigned seed;
} puff_t;

static shot_t shots[32];
static puff_t puffs[1024], heads[96], bursts[32];
static int nshots, npuffs, nheads, nbursts;
static unsigned serial;
static trail_quad_t world[8192], example[1024];

typedef struct {
    trail_quad_t *quads;
    int count, limit;
    vec3_t eye, right, up;
    bool particles, entities;
    particle_family_policy_t smoke, fire, bubbles, explosion, spiral;
} canvas_t;

static float value(const cvar_t *cv, float low, float high)
{
    return isfinite(cv->value) ? Q_clipf(cv->value,low,high) : low;
}

static float opacity(const cvar_t *cv)
{
    return value(cv,0,1);
}

static float fade(float age, const cvar_t *cv)
{
    return max(0.f,1.f-age/value(cv,.1f,3));
}

static color_t rgb(int r, int g, int b)
{
    return (color_t){ .u32=MakeColor(r,g,b,255) };
}

static color_t channels(cvar_t *r, cvar_t *g, cvar_t *b)
{
    return rgb(Q_clip(r->integer,0,255),Q_clip(g->integer,0,255),Q_clip(b->integer,0,255));
}

static color_t tint(particle_family_policy_t policy, color_t fallback)
{
    if (!policy.custom) return fallback;
    return rgb(Q_rint(policy.reference[0]*255),Q_rint(policy.reference[1]*255),
               Q_rint(policy.reference[2]*255));
}

static float noise(unsigned seed)
{
    seed = (seed ^ (seed>>16)) * 0x7feb352du;
    seed = (seed ^ (seed>>15)) * 0x846ca68bu;
    return (seed>>8)*(2.f/16777216.f)-1.f;
}

static void basis(const vec3_t normal, vec3_t x, vec3_t y)
{
    vec3_t z={0,0,1};
    if (fabsf(normal[2])>.95f) VectorSet(z,1,0,0);
    CrossProduct(normal,z,x);
    VectorNormalize(x);
    CrossProduct(normal,x,y);
}

static trail_quad_t *quad(canvas_t *c, trail_tile_t tile, color_t color, float a)
{
    if (a<.002f || c->count>=c->limit) return NULL;
    trail_quad_t *q=&c->quads[c->count++];
    q->tile=tile;
    q->color=color;
    q->color.u8[3]=Q_rint(255*min(a,1.f));
    return q;
}

// Local axes allow real discs perpendicular to a ray and a wall-aligned mark.
static void disc(canvas_t *c, const vec3_t pos, const vec3_t x, const vec3_t y,
                 float radius, trail_tile_t tile, color_t color, float alpha)
{
    if (radius<=0) return;
    trail_quad_t *q=quad(c,tile,color,alpha);
    if (!q) return;
    for (int j=0;j<4;j++) {
        float s=(j==1 || j==2) ? radius : -radius;
        float t=j<2 ? radius : -radius;
        for (int i=0;i<3;i++)
            q->pos[j][i]=pos[i]+s*x[i]+t*y[i];
    }
}

static void sprite(canvas_t *c, const vec3_t p, float radius, trail_tile_t tile,
                   color_t color, float alpha)
{
    disc(c,p,c->right,c->up,radius,tile,color,alpha);
}

static void ribbon(canvas_t *c, const vec3_t a, const vec3_t b, float radius,
                   trail_tile_t tile, color_t color, float alpha)
{
    trail_quad_t *q=quad(c,tile,color,alpha);
    if (!q) return;
    vec3_t ray, eye, side;
    VectorSubtract(b,a,ray);
    VectorSubtract(c->eye,a,eye);
    CrossProduct(ray,eye,side);
    if (!VectorNormalize(side)) VectorCopy(c->right,side);
    VectorMA(a,-radius,side,q->pos[0]);
    VectorMA(a, radius,side,q->pos[1]);
    VectorMA(b, radius,side,q->pos[2]);
    VectorMA(b,-radius,side,q->pos[3]);
}

static void draw_hit(canvas_t *c, const shot_t *s, float age, color_t core, color_t shell)
{
    vec3_t x,y;
    basis(s->normal,x,y);
    float flash=value(rail_flash,0,2);
    if (age<.23f && flash>0) {
        float f=1-age/.23f;
        sprite(c,s->end,flash*(24+8*f),TRAIL_FLASH,shell,f);
        sprite(c,s->end,flash*9,TRAIL_DOT,core,f);
    }
    float f=fade(age,rail_mark_time);
    disc(c,s->end,x,y,(5+24*(1-f))*value(rail_mark,0,2),TRAIL_RING,shell,f);
    f=fade(age,rail_spark_time);
    if (f<=0) return;
    int count=Q_clip(rail_sparks->integer,0,32);
    for (int i=0;i<count;i++) {
        vec3_t v,a,b;
        float t=2.4f*i, speed=value(rail_spark_speed,10,250)*(.82f+.18f*noise(i+2));
        for (int j=0;j<3;j++)
            v[j]=speed*(x[j]*sinf(t)+y[j]*cosf(t)+s->normal[j]*(.5f+.35f*noise(i)));
        float tail=max(0.f,age-.045f);
        VectorMA(s->end,tail,v,a);
        VectorMA(s->end,age,v,b);
        a[2]-=75*tail*tail;
        b[2]-=75*age*age;
        ribbon(c,a,b,.5f*value(rail_spark_size,.1f,6),TRAIL_LINE,i&1 ? core : shell,f);
    }
}

// A separate billboard for every short segment leaves wedges of daylight
// on the outside of a bend. Share both edge vertices at the join. Very
// sharp turns get a bevel instead of an unbounded miter.
static void join_strand(trail_quad_t *prev, trail_quad_t *next, const vec3_t center)
{
    vec3_t offset;
    for (int j=0;j<3;j++)
        offset[j]=(prev->pos[2][j]-prev->pos[3][j]+next->pos[1][j]-next->pos[0][j])*.25f;
    VectorAdd(center,offset,prev->pos[2]);
    VectorSubtract(center,offset,prev->pos[3]);
    VectorCopy(prev->pos[2],next->pos[1]);
    VectorCopy(prev->pos[3],next->pos[0]);
}

static void draw_shot(canvas_t *c, const shot_t *s, float age, int budget)
{
    vec3_t dir,x,y;
    VectorSubtract(s->end,s->start,dir);
    float length=VectorNormalize(dir);
    if (length<.01f || !isfinite(length)) return;
    int style=s->style;
    color_t core=channels(rail_core_r,rail_core_g,rail_core_b);
    color_t shell=tint(c->spiral,channels(rail_shell_r,rail_shell_g,rail_shell_b));
    float a=fade(age,rail_time)*opacity(rail_alpha);
    float width=value(rail_width,.1f,8)*(style==MINIMAL ? .25f : .5f);
    if (c->entities && a>0) {
        if (style!=MINIMAL)
            ribbon(c,s->start,s->end,3+width*5,TRAIL_HALO,core,opacity(rail_glow)*a*.65f);
        ribbon(c,s->start,s->end,width,TRAIL_LINE,core,a);
    }
    if (!c->particles) return;
    if (s->wall) draw_hit(c,s,age,core,shell);
    float radius=value(rail_radius,0,32);
    a=fade(age,rail_shell_time)*opacity(rail_shell_alpha);
    if (style==MINIMAL || radius<=0 || a<=0 || !c->spiral.emit) return;
    basis(dir,x,y);
    float pitch=value(rail_pitch,12,160);
    float size=value(rail_size,.1f,8);
    if (style<=HELIX) radius+=age*value(rail_speed,0,48);
    float step=style==RINGS ? value(rail_spacing,4,100) :
               style==ELECTRIC ? 10.f : style==SPIRAL ? pitch/12 : min(pitch/22,5.f);
    // For very long beams, sample the entire segment within the per-shot cap.
    int strands=(style==HELIX || style==ELECTRIC) ? 2 : 1;
    int n=max(1,(int)min(ceilf(length/step),(float)(budget/strands)));
    unsigned tick=(unsigned)(age*22);
    for (int k=0;k<strands;k++) {
        vec3_t prev;
        VectorCopy(s->start,prev);
        trail_quad_t *last=NULL;
        for (int i=0;i<=n && c->count<c->limit;i++) {
            vec3_t p;
            float d=length*i/n;
            VectorMA(s->start,d,dir,p);
            // The first turn can fill the sight when viewed along one's
            // own beam. Fade only its outer artwork close to the camera.
            float ink=a*Q_clipf((Distance(p,c->eye)-16.f)/64.f,0.f,1.f);
            if (style==RINGS) {
                if (i<n) disc(c,p,x,y,radius/.76f,TRAIL_RING,shell,ink);
                continue;
            }
            float t=6.2831853f*d/pitch+age*4+k*3.14159265f;
            float u=cosf(t),v=sinf(t);
            color_t strand=k ? core : shell;
            if (style==PLASMA) {
                u*=.65f+.35f*sinf(t*3+age*12);
                v*=.65f+.35f*cosf(t*2-age*8);
            } else if (style==ELECTRIC) {
                unsigned seed=i*2+tick*197u+k*777u;
                u=noise(seed);
                v=noise(seed+1);
            }
            if (style!=ELECTRIC || (i>0 && i<n)) {
                VectorMA(p,u*radius,x,p);
                VectorMA(p,v*radius,y,p);
            }
            if (style==SPIRAL)
                sprite(c,p,size*.6f,TRAIL_DOT,shell,ink*(.85f+.15f*cosf(t)));
            else if (i>0) {
                int base=c->count;
                if (style==PLASMA)
                    ribbon(c,prev,p,size*(2.5f+sinf(t-age*16)),TRAIL_HALO,shell,ink);
                else
                    ribbon(c,prev,p,size*(style==HELIX ? .38f : .24f),TRAIL_LINE,strand,ink);
                trail_quad_t *next=c->count>base ? &c->quads[base] : NULL;
                if (last && next) join_strand(last,next,prev);
                last=next;
            }
            VectorCopy(p,prev);
        }
    }
}

static color_t fire_color(canvas_t *c)
{
    color_t base=rocket_custom->integer ? channels(rocket_flame_r,rocket_flame_g,rocket_flame_b) :
                 rocket_style->integer==BLUE ? rgb(56,158,255) : rgb(255,129,43);
    return tint(c->fire,base);
}

static float camera_fade(canvas_t *c, const vec3_t p, float radius)
{
    vec3_t delta;
    VectorSubtract(c->eye,p,delta);
    return Q_clipf((VectorLength(delta)-16-radius)/(42+radius),0,1);
}

static void cloud(canvas_t *c, const vec3_t p, float size, float angle, float alpha)
{
    if (alpha<=0 || !c->smoke.emit) return;
    color_t smoke=channels(rocket_smoke_r,rocket_smoke_g,rocket_smoke_b);
    vec3_t x,y;
    float cs=cosf(angle), sn=sinf(angle);
    for (int i=0;i<3;i++) {
        x[i]=cs*c->right[i]+sn*c->up[i];
        y[i]=cs*c->up[i]-sn*c->right[i];
    }
    disc(c,p,x,y,size,TRAIL_CLOUD,tint(c->smoke,smoke),alpha*camera_fade(c,p,size)*Q_clipf((Distance(c->eye,p)-42.f)/85.f,0.f,1.f));
}

static void draw_puff(canvas_t *c, const puff_t *p, float age)
{
    float f=fade(age,rocket_time);
    float j=noise(p->seed), k=noise(p->seed+17);
    vec3_t pos;
    VectorCopy(p->org,pos);
    if (p->wet) {
        if (!rocket_bubbles->integer || !c->bubbles.emit || age>=.85f) return;
        pos[0]+=j*3;
        pos[1]+=k*3;
        pos[2]+=age*(23+10*j);
        sprite(c,pos,1.8f+k,TRAIL_BUBBLE,tint(c->bubbles,rgb(180,225,255)),
               (1-age/.85f)*camera_fade(c,pos,2));
        return;
    }
    float radius=value(rocket_radius,0,32);
    if (f>0 && radius>0 && rocket_density->value>0 && c->smoke.emit) {
        pos[0]+=j*age*6;
        pos[1]+=k*age*6;
        pos[2]+=age*(8+5*j);
        cloud(c,pos,radius*(1-.33f*f)*(.94f+.06f*j),k*3+age*j,opacity(rocket_alpha)*f);
    }
    if (age<.28f && c->fire.emit && rocket_fire->value>0) {
        pos[2]+=age*(27*k-age*110);
        pos[1]+=age*24*j;
        sprite(c,pos,value(rocket_fire,0,2)*(1.5f+.5f*k),TRAIL_DOT,fire_color(c),
               opacity(rocket_fire_alpha)*(1-age/.28f)*camera_fade(c,pos,2));
    }
}

static void draw_head(canvas_t *c, const puff_t *p, float seconds)
{
    float size=value(rocket_fire,0,2);
    if (!c->fire.emit || size<=0 || p->wet) return;
    color_t color=fire_color(c);
    float a=opacity(rocket_fire_alpha)*camera_fade(c,p->org,6);
    float len=(rocket_style->integer==SOFT ? 23 : rocket_style->integer==COMET ? 52 : 35);
    len*=size*(1+.11f*sinf(47*seconds)+.07f*sinf(73*seconds));
    vec3_t end;
    VectorMA(p->org,-len,p->dir,end);
    sprite(c,p->org,size*21,TRAIL_DOT,color,.65f*a*opacity(rocket_glow));
    ribbon(c,p->org,end,11*size,TRAIL_FLAME,color,a);
    VectorMA(p->org,-len*.68f,p->dir,end);
    ribbon(c,p->org,end,5*size,TRAIL_FLAME,rgb(255,248,224),.86f*a);
}

static void draw_burst(canvas_t *c, const puff_t *p, float age)
{
    float size=value(rocket_blast,0,2);
    if (size<=0 || !c->explosion.emit || age>1.5f) return;
    float f=max(0.f,1-age/.45f);
    for (int k=0;k<8;k++) {
        vec3_t pos;
        float t=2.4f*k;
        VectorCopy(p->org,pos);
        float r=(1-f)*size*(10+2*k);
        pos[0]+=r*cosf(t);
        pos[1]+=r*sinf(t);
        pos[2]+=size*(1-f)*(8+4*k)+age*9;
        if (k%2==0 && rocket_density->value>0)
            cloud(c,pos,size*value(rocket_radius,0,32)*(1+age),t+age,
                  opacity(rocket_alpha)*(1-age/1.5f));
        if (f>0 && c->fire.emit)
            sprite(c,pos,size*(8+13*f),TRAIL_DOT,tint(c->explosion,fire_color(c)),
                   opacity(rocket_fire_alpha)*f*camera_fade(c,pos,14));
    }
}

void Trail_Clear(void)
{
    nshots=npuffs=nheads=nbursts=0;
    serial=0;
    cl.refdef.num_trail_quads=0;
    cl.refdef.trail_quads=NULL;
}

static int selected(const cvar_t *cv, int maximum)
{
    if (!cv || cl_esports_mode==ESPORTS_MAXIMUM) return 0;
    return cv->integer>0 && cv->integer<=maximum ? cv->integer : 0;
}

bool Trail_Rail(const vec3_t start, const vec3_t end, bool wall_allowed)
{
    int style=selected(rail_style,MINIMAL);
    if (!style) return false;
    shot_t *s=&shots[nshots<(int)q_countof(shots) ? nshots++ : 0];
    *s=(shot_t){.time=cl.time,.style=style};
    VectorCopy(start,s->start);
    VectorCopy(end,s->end);
    // Rail events carry no normal. Only accept a BSP surface in the
    // immediate neighbourhood of the endpoint, never the player hull.
    if (wall_allowed && cl.bsp && (rail_mark->value>0 || rail_flash->value>0 || rail_sparks->integer>0)) {
        vec3_t dir,a,b;
        VectorSubtract(end,start,dir);
        if (!VectorNormalize(dir)) return true;
        VectorMA(end,-4,dir,a);
        VectorMA(end,4,dir,b);
        trace_t tr;
        CM_BoxTrace(&tr,a,b,vec3_origin,vec3_origin,cl.bsp->nodes,MASK_SOLID,cl.csr.extended);
        if (!tr.startsolid && tr.fraction<1 && tr.surface && !(tr.surface->flags&SURF_SKY)) {
            s->wall=true;
            VectorCopy(tr.plane.normal,s->normal);
            VectorMA(tr.endpos,.45f,s->normal,s->end);
        }
    }
    if (RocketDiag_Enabled())
        RocketDiag_Log("FX_RAIL", "style=%d wall=%d time=%d",style,s->wall,cl.time);
    return true;
}

static bool underwater(const vec3_t org)
{
    return cl.bsp && (CM_PointContents(org,cl.bsp->nodes,cl.csr.extended)&MASK_WATER);
}

bool Trail_Rocket(centity_t *ent, const vec3_t end)
{
    if (!selected(rocket_style,BLUE)) return false;
    vec3_t dir;
    VectorSubtract(end,ent->lerp_origin,dir);
    float length=VectorNormalize(dir);
    if (length>512 || ent->trailcount>=1024) ent->fx_residue=0;
    if (length>0 && length<=512) {
        if (nheads<(int)q_countof(heads)) {
            puff_t *head=&heads[nheads++];
            VectorCopy(end,head->org);
            VectorCopy(dir,head->dir);
            head->wet=underwater(end);
        }
        // Carry the untravelled part of a step across frames, even if the
        // projectile is locally predicted. No per-frame particle bursts.
        float density=value(rocket_density,0,2);
        float step=density>0 ? 11.f/density : 11.f;
        float d=ent->fx_residue;
        for (;d<length;d+=step) {
            unsigned seed=++serial;
            puff_t *p=&puffs[npuffs<(int)q_countof(puffs) ? npuffs++ : seed%(int)q_countof(puffs)];
            p->time=cl.time;
            p->seed=seed;
            VectorMA(ent->lerp_origin,d,dir,p->org);
            p->wet=underwater(p->org);
        }
        ent->fx_residue=d-length;
        ent->trailcount=max(100,ent->trailcount-max(1,(int)(10*length)));
    }
    VectorCopy(end,ent->lerp_origin);
    return true;
}

void Trail_Blast(const vec3_t pos)
{
    if (!selected(rocket_style,BLUE) || rocket_blast->value<=0 || underwater(pos)) return;
    puff_t *p=&bursts[nbursts<(int)q_countof(bursts) ? nbursts++ : 0];
    p->time=cl.time;
    VectorCopy(pos,p->org);
    if (RocketDiag_Enabled())
        RocketDiag_Log("FX_BURST", "style=%d time=%d",rocket_style->integer,cl.time);
}

static void policies(canvas_t *c, bool rocket)
{
    if (rocket) {
        c->smoke=CL_ParticleFamily_Resolve(PFAM_ROCKET_SMOKE);
        c->fire=CL_ParticleFamily_Resolve(PFAM_ROCKET_FIRE);
        c->bubbles=CL_ParticleFamily_Resolve(PFAM_BUBBLE_TRAIL);
        c->explosion=CL_ParticleFamily_Resolve(PFAM_EXPLOSION_ROCKET);
    } else {
        c->spiral=CL_ParticleFamily_Resolve(PFAM_RAIL_MODERN_SPIRAL);
    }
}

void Trail_Render(refdef_t *fd, bool entities, bool particles)
{
    fd->num_trail_quads=0;
    fd->trail_quads=NULL;
    if (!(nheads || npuffs || nbursts || nshots)) return;
    if (!selected(rocket_style,BLUE) || !particles) npuffs=nheads=nbursts=0;
    if (!selected(rail_style,MINIMAL)) nshots=0;
    bool balanced=cl_esports_mode==ESPORTS_BALANCED;
    canvas_t c={.quads=world,.limit=balanced ? 3072 : (int)q_countof(world),
                .entities=entities,.particles=particles};
    VectorCopy(fd->vieworg,c.eye);
    AngleVectors(fd->viewangles,NULL,c.right,c.up);
    if (nheads || npuffs || nbursts) {
        policies(&c,true);
        if (cl_disable_particles->integer&NOPART_ROCKET_TRAIL) nheads=npuffs=0;
        if ((cl_disable_particles->integer&NOPART_ROCKET_EXPLOSION) ||
            (cl_disable_explosions->integer&NOEXP_ROCKET)) nbursts=0;
        int live=0;
        for (int i=0;i<npuffs;i++) {
            puff_t *p=&puffs[i];
            float age=(cl.time-p->time)*.001f;
            if (age<0 || age>(p->wet ? .85f : max(.28f,value(rocket_time,.1f,3)))) continue;
            draw_puff(&c,p,age);
            if (live!=i) puffs[live]=*p;
            live++;
        }
        npuffs=live;
        for (int i=0;i<nheads;i++) draw_head(&c,&heads[i],(cl.time%60000)*.001f);
        nheads=0;
        for (int i=nbursts-1;i>=0;i--) {
            float age=(cl.time-bursts[i].time)*.001f;
            if (age<0 || age>1.5f) bursts[i]=bursts[--nbursts];
            else draw_burst(&c,&bursts[i],age);
        }
    }
    if (nshots) {
        policies(&c,false);
        for (int i=nshots-1;i>=0;i--) {
            float age=(cl.time-shots[i].time)*.001f;
            if (age<0 || age>3 || shots[i].style!=rail_style->integer)
                shots[i]=shots[--nshots];
            else draw_shot(&c,&shots[i],age,balanced ? 256 : 768);
        }
    }
    if (RocketDiag_Enabled() && c.count)
        RocketDiag_Log("FX_FRAME", "time=%d shots=%d puffs=%d bursts=%d quads=%d",
                       cl.time,nshots,npuffs,nbursts,c.count);
    fd->num_trail_quads=c.count;
    fd->trail_quads=world;
}

// Synthetic events never touch the world lists. A shallow oblique camera
// reveals the plane of the rings even on a small preview.
bool Trail_Preview(bool rocket, unsigned realtime, int x, int y, int w, int h)
{
    int style=rocket ? selected(rocket_style,BLUE) : selected(rail_style,MINIMAL);
    if (!style) return false;
    canvas_t c={.quads=example,.limit=(int)q_countof(example),.right={0,-1,0},.up={0,0,1},
                .entities=true,.particles=true};
    policies(&c,rocket);
    shot_t s={.start={208,120,-6},.end={406,-197,5},.style=style,
              .wall=true,.normal={-.8f,.6f,0}};
    if (rocket) {
        vec3_t dir;
        VectorSubtract(s.end,s.start,dir);
        float len=VectorNormalize(dir), t=(realtime%(rocket_blast->value>0 ? 2000 : 1500))*.001f;
        float travel=min(t/1.5f,1.f)*len;
        float step=11.f/max(.1f,value(rocket_density,0,2));
        if (rocket_density->value<=0) step=11;
        puff_t p={0};
        VectorCopy(dir,p.dir);
        for (float d=0;d<travel;d+=step) {
            VectorMA(s.start,d,dir,p.org);
            p.seed++;
            draw_puff(&c,&p,t-d*1.5f/len);
        }
        VectorMA(s.start,travel,dir,p.org);
        if (t<1.5f) draw_head(&c,&p,t);
        else draw_burst(&c,&p,t-1.5f);
    } else {
        float period=max(value(rail_time,.1f,3),value(rail_shell_time,.1f,3));
        if (rail_mark->value>0) period=max(period,value(rail_mark_time,.1f,3));
        // Keep a visible sample while tuning even the shortest lifetimes.
        float phase=(realtime%1800)*(.74f/1800.f);
        draw_shot(&c,&s,phase*period,768);
    }
    R_DrawTrailPreview(example,c.count,x+w*.5f,y+h*.5f,min(w/398.f,h/90.f));
    return true;
}
