/* Q2PRO-X authored procedural foliage. GPL-2.0-or-later.
 * Botanical silhouettes, asymmetric trailing vines and pinnate fern fronds.
 * Indexed solid silhouettes: no camera-facing cards or alpha-cut rectangles.
 */
#include "shared/surface_foliage.h"
#include <float.h>

void Q2PX_FoliageTangent(const vec3_t n, vec3_t tangent)
{
    vec3_t axis = {0, 0, 0};
    int least = fabsf(n[0]) < fabsf(n[1]) ? 0 : 1;
    if (fabsf(n[2]) < fabsf(n[least])) least = 2;
    axis[least] = 1;
    CrossProduct(axis, n, tangent);
    VectorNormalize(tangent);
}

static bool vertex(q2px_foliage_mesh_t *m, const vec3_t p,
                   float u, float v, float bark, float flex)
{
    if (m->num_vertices == Q2PX_FOLIAGE_MAX_VERTS) return false;
    q2px_foliage_vertex_t *o = &m->vertices[m->num_vertices++];
    VectorCopy(p, o->position);
    VectorClear(o->normal);
    o->uv[0] = u; o->uv[1] = v; o->bark = bark; o->flex = flex;
    AddPointToBounds(p, m->mins, m->maxs);
    return true;
}

static bool triangle(q2px_foliage_mesh_t *m, int a, int b, int c)
{
    if (m->num_indices + 3 > Q2PX_FOLIAGE_MAX_INDICES) return false;
    m->indices[m->num_indices++] = (uint16_t)a;
    m->indices[m->num_indices++] = (uint16_t)b;
    m->indices[m->num_indices++] = (uint16_t)c;
    vec3_t e0, e1, n;
    VectorSubtract(m->vertices[b].position, m->vertices[a].position, e0);
    VectorSubtract(m->vertices[c].position, m->vertices[a].position, e1);
    CrossProduct(e0, e1, n);
    VectorAdd(m->vertices[a].normal, n, m->vertices[a].normal);
    VectorAdd(m->vertices[b].normal, n, m->vertices[b].normal);
    VectorAdd(m->vertices[c].normal, n, m->vertices[c].normal);
    return true;
}

static bool stem(q2px_foliage_mesh_t *m, const vec3_t a, const vec3_t b,
                 float radius, float fa, float fb)
{
    vec3_t along, right, up;
    VectorSubtract(b, a, along);
    if (VectorNormalize(along) < 0.0001f) return true;
    Q2PX_FoliageTangent(along, right);
    CrossProduct(along, right, up);
    const int base = m->num_vertices;
    for (int end = 0; end < 2; end++) for (int side = 0; side < 6; side++) {
        float angle = side * (2.0f * M_PIf / 6);
        vec3_t p;
        const float r = radius * (end ? 0.80f : 1.0f);
        VectorMA(end ? b : a, cosf(angle) * r, right, p);
        VectorMA(p, sinf(angle) * r, up, p);
        if (!vertex(m, p, side / 6.0f, (float)end, 1, end ? fb : fa)) return false;
    }
    for (int side = 0; side < 6; side++) {
        int next = (side + 1) % 6;
        if (!triangle(m, base + side, base + next, base + 6 + next)
         || !triangle(m, base + side, base + 6 + next, base + 6 + side)) return false;
    }
    return true;
}

static float leaf_profile(int shape, float t)
{
    float s = sinf(M_PIf * t);
    switch (shape % 6) {
    case 0: return s * (1.25f - 0.6f * t);                         /* cordate */
    case 1: return s * (0.76f + 0.24f * cosf(6 * M_PIf * t));      /* lobed ivy */
    case 2: return s * s * (1.4f - 0.7f * t);                     /* lanceolate */
    case 3: return s * (0.65f + 0.55f * t);                       /* obovate */
    case 4: return s * (0.9f + 0.1f * cosf(10 * M_PIf * t));      /* serrated */
    default:return sqrtf(fmaxf(s, 0)) * (1 - t) * 1.6f;           /* broad basal */
    }
}

static bool leaf(q2px_foliage_mesh_t *m, const vec3_t root, float angle,
                 float length, float width, float tilt, int shape, int segments,
                 float flex)
{
    vec3_t along = {sinf(angle) * cosf(tilt), cosf(angle) * cosf(tilt), sinf(tilt)};
    VectorNormalize(along);
    vec3_t side = {cosf(angle), -sinf(angle), 0}, lift;
    CrossProduct(side, along, lift); VectorNormalize(lift);
    const int base = m->num_vertices;
    for (int row = 0; row <= segments; row++) {
        float t = (float)row / segments;
        /* Keep a narrow finite base/tip; repeated coincident strip vertices
         * would produce degenerate triangles and undefined normals. */
        float w = width * fmaxf(leaf_profile(shape, t), 0.012f);
        for (int col = -1; col <= 1; col++) {
            vec3_t p;
            float cup = fabsf((float)col) * width * 0.16f * sinf(M_PIf * t);
            float curl = length * (0.10f + 0.025f * (shape % 3)) * t * t;
            VectorMA(root, length * t, along, p);
            VectorMA(p, col * w, side, p);
            VectorMA(p, curl - cup, lift, p);
            if (!vertex(m, p, (float)col, t, 0, flex)) return false;
        }
    }
    for (int row = 0; row < segments; row++) for (int col = 0; col < 2; col++) {
        int a = base + row * 3 + col;
        if (!triangle(m, a, a + 1, a + 4) || !triangle(m, a, a + 4, a + 3)) return false;
    }
    return true;
}

static float shape_random(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15;
    x *= 0x846ca68bU; x ^= x >> 16;
    return (x & 0xffffff) / 16777216.0f;
}

static float varied(float base, float value, float diversity)
{
    return base + (value - base) * diversity;
}

float Q2PX_SurfaceObjectScale(int kind,float size,float unit,float spread)
{
    if(!isfinite(size)||!isfinite(unit)||!isfinite(spread))return 0;
    unit=Q_clipf(unit,0,1);spread=Q_clipf(spread,0,1);
    if(kind==Q2PX_OBJECT_RUBBLE)return size*exp2f((-4+7*unit)*spread);
    if(kind==Q2PX_OBJECT_SOIL)return size*exp2f((-1+2*unit)*spread);
    return size*(1+(-0.35f+0.6f*unit)*spread);
}

/* Five-column curved leaf mesh. Missing cells form real holes/notches and
 * incomplete tips, while the midrib keeps the remaining leaf connected. */
static bool fallen_leaf(q2px_foliage_mesh_t *m,const vec3_t root,float angle,
                        float length,float width,float tilt,int shape,
                        int quality,uint32_t id,float diversity)
{
    int rows=7+quality*2,first=m->num_vertices;
    /* Intact leaves dominate real litter; damage is an occasional accent. */
    int damage=shape_random(id+71)<0.06f*diversity?1+(id%3):0;
    float end=damage==2?0.66f+shape_random(id+72)*0.14f:1;
    vec3_t along={sinf(angle)*cosf(tilt),cosf(angle)*cosf(tilt),sinf(tilt)};
    vec3_t side={cosf(angle),-sinf(angle),0},up;
    CrossProduct(side,along,up);VectorNormalize(up);
    for(int row=0;row<=rows;row++) {
        float t=row/(float)rows*end;
        float w=width*fmaxf(leaf_profile(shape,t),0.012f);
        for(int col=-2;col<=2;col++) {
            float u=col*.5f;
            float ragged=damage?1-diversity*0.32f*(.5f+.5f*sinf(t*49+id%13+col*7)):1;
            vec3_t p;
            VectorMA(root,t*length,along,p);VectorMA(p,u*w*ragged,side,p);
            VectorMA(p,length*(.08f+.06f*shape_random(id+73))*t*t
                -width*.16f*fabsf(u)*sinf(M_PIf*t),up,p);
            if(!vertex(m,p,u,t,0,shape_random(id+74)*6.28f))return false;
        }
    }
    for(int row=0;row<rows;row++)for(int col=0;col<4;col++) {
        float t=(row+.5f)/rows;
        bool notch=damage==1 && ((col==0 && t>.27f && t<.46f)||(col==3 && t>.62f && t<.77f));
        bool hole=damage==3 && col==1 && t>.37f && t<.56f;
        if(notch||hole)continue;
        int a=first+row*5+col;
        if(!triangle(m,a,a+1,a+6)||!triangle(m,a,a+6,a+5))return false;
    }
    return true;
}

/* Closed irregular low mounds. Rock faces retain hard facet normals; earth
 * shares ring normals. Every mound has a flat sealed base on its support.
 * Independent radii/lean/ring height avoid scaled copies of one primitive. */
static bool mound(q2px_foliage_mesh_t *m, const vec3_t center, float radius,
                  float height, uint32_t id, int quality, bool earth,
                  float diversity)
{
    int sides=earth?10+quality*2:6+quality;
    int rings=earth?3+quality:2;
    int first=m->num_vertices;
    for(int ring=0;ring<rings;ring++) for(int side=0;side<sides;side++) {
        float t=ring/(float)rings;
        float angle=2*M_PIf*side/sides;
        float irregular=varied(1,0.78f+0.38f*shape_random(id+side*173u),diversity);
        float r=radius*irregular*(earth?sqrtf(1-t*t):1-0.46f*t);
        vec3_t p={center[0]+cosf(angle)*r,center[1]+sinf(angle)*r,center[2]};
        p[0]+=t*radius*diversity*(shape_random(id+31)-0.5f)*0.48f;
        p[1]+=t*radius*diversity*(shape_random(id+32)-0.5f)*0.48f;
        p[2]+=height*t*varied(1,0.80f+0.30f*shape_random(id+side*53u),diversity);
        if(!vertex(m,p,cosf(angle)*r,sinf(angle)*r,1,0))return false;
    }
    vec3_t top={center[0]+radius*diversity*(shape_random(id+31)-0.5f)*0.48f,
                center[1]+radius*diversity*(shape_random(id+32)-0.5f)*0.48f,
                center[2]+height};
    int peak=m->num_vertices;
    if(!vertex(m,top,0,0,1,0))return false;
    int bottom=m->num_vertices;
    if(!vertex(m,center,0,0,1,0))return false;
    int index_start=m->num_indices;
    for(int side=0;side<sides;side++) {
        int next=(side+1)%sides;
        if(!triangle(m,bottom,first+next,first+side))return false;
        for(int ring=0;ring<rings-1;ring++) {
            int a=first+ring*sides+side,b=first+ring*sides+next;
            if(!triangle(m,a,b,b+sides)||!triangle(m,a,b+sides,a+sides))return false;
        }
        if(!triangle(m,first+(rings-1)*sides+side,first+(rings-1)*sides+next,peak))return false;
    }
    if(!earth) {
        /* Duplicate only the stone's face corners for exact planar normals. */
        int end=m->num_indices;
        for(int i=index_start;i<end;i+=3) {
            q2px_foliage_vertex_t corners[3];
            for(int j=0;j<3;j++)corners[j]=m->vertices[m->indices[i+j]];
            vec3_t a,b,n;
            VectorSubtract(corners[1].position,corners[0].position,a);
            VectorSubtract(corners[2].position,corners[0].position,b);CrossProduct(a,b,n);VectorNormalize(n);
            for(int j=0;j<3;j++) {
                int v=m->num_vertices;
                if(!vertex(m,corners[j].position,corners[j].uv[0],corners[j].uv[1],1,0))return false;
                VectorCopy(n,m->vertices[v].normal);m->indices[i+j]=(uint16_t)v;
            }
        }
    }
    for(int i=first;i<m->num_vertices;i++)m->vertices[i].flex=shape_random(id+74)*6.28f;
    return true;
}

static bool ground_mesh(int kind,int variant,int quality,float diversity,
                        float clumping,q2px_foliage_mesh_t *m)
{
    uint32_t identity=(variant+1)*9973u;
    int count=1+(int)floorf(clumping*(kind==Q2PX_OBJECT_LEAVES?14:6)+0.0001f);
    for(int part=0;part<count;part++) {
        uint32_t h=identity+part*3571u;
        float angle=shape_random(h)*2*M_PIf;
        float spread=part?sqrtf(part/(float)count)*0.80f:0;
        vec3_t center={cosf(angle)*spread,sinf(angle)*spread,0};
        float scale=varied(0.40f,0.21f+shape_random(h+1)*0.39f,diversity);
        if(!part)scale*=1.25f;
        if(kind==Q2PX_OBJECT_LEAVES) {
            int start=m->num_vertices;
            float length=scale*1.7f;
            float tilt=varied(0.015f,-0.06f+shape_random(h+2)*0.17f,diversity);
            int shape=diversity>shape_random(h+3)?(variant+part)%6:0;
            if(!fallen_leaf(m,center,angle,length,length*varied(.34f,.22f+shape_random(h+4)*.25f,diversity),
                            tilt,shape,quality,h,diversity))return false;
            /* Each curled leaf rests at its lowest point, never below support. */
            float low=FLT_MAX;
            for(int i=start;i<m->num_vertices;i++)low=fminf(low,m->vertices[i].position[2]);
            for(int i=start;i<m->num_vertices;i++)m->vertices[i].position[2]-=low;
        } else {
            float height=scale*varied(kind==Q2PX_OBJECT_SOIL?.48f:.95f,
                (kind==Q2PX_OBJECT_SOIL?.25f:.40f)+shape_random(h+2)*.8f,diversity);
            if(!mound(m,center,scale,height,h,quality,kind==Q2PX_OBJECT_SOIL,diversity))return false;
        }
    }
    /* Recompute after support correction of curled leaves. */
    ClearBounds(m->mins,m->maxs);
    for(int i=0;i<m->num_vertices;i++) {
        AddPointToBounds(m->vertices[i].position,m->mins,m->maxs);
        if(VectorNormalize(m->vertices[i].normal)<0.00001f)VectorSet(m->vertices[i].normal,0,0,1);
    }
    return m->num_vertices>0 && m->num_indices>0;
}

bool Q2PX_FoliageBuildMesh(int kind, int variant, int quality,
                         float diversity, float clumping, q2px_foliage_mesh_t *m)
{
    if (!m || kind < 0 || kind >= Q2PX_OBJECT_KINDS || variant < 0 || variant >= Q2PX_FOLIAGE_VARIANTS
     || quality < 0 || quality > 3 || !isfinite(diversity) || !isfinite(clumping)
     || diversity < 0 || diversity > 1 || clumping < 0 || clumping > 1) return false;
    memset(m, 0, sizeof(*m)); ClearBounds(m->mins, m->maxs);
    /* Seven samples at Ultra plus the two bent edges/midrib. More branches and
     * pinnae use the existing bounded mesh budget, not additional draw calls. */
    const int segments = 4 + quality;
    if (diversity == 0) variant = 0;
    if(kind>=Q2PX_OBJECT_RUBBLE)return ground_mesh(kind,variant,quality,diversity,clumping,m);
    const uint32_t identity = (variant + 1) * 1777u;
    if (!kind) {
        /* Every branch grows from one crown. At full clumping every object is
         * a six-vine colony, never an isolated twig. Three of twelve structures
         * have long runners, up to four times the short structure's length. */
        int branches = 1 + (int)floorf(5 * clumping + 0.0001f);
        float length = varied(1.45f, variant >= 9 ? 3.8f + shape_random(identity) * 1.8f
                                                : 1.15f + shape_random(identity) * 1.15f, diversity);
        for (int branch = 0; branch < branches; branch++) {
            uint32_t h = identity + branch * 2137u;
            float branch_length = length * varied(1, 0.55f + 0.60f * shape_random(h + 1), diversity);
            float spread = varied(0, shape_random(h + 2) * 2 - 1, diversity);
            if (branches > 1) spread += (branch / (float)(branches - 1) - 0.5f) * 1.25f;
            float phase = shape_random(h + 3) * 2 * M_PIf;
            int nodes = Q_clip((int)ceilf(branch_length * 4.3f), 7, 12);
            vec3_t previous = {0, 0, 0.025f};
            for (int node = 1; node <= nodes; node++) {
                float t = node / (float)nodes;
                vec3_t p = {spread * (0.3f * t + 0.35f * sinf(t * 2))
                              + diversity * 0.16f * t * sinf(t * 7 + phase),
                            -t * branch_length,
                            0.025f + sinf(t * M_PIf * 0.8f) * varied(0.13f, 0.06f + 0.22f * shape_random(h + 4), diversity)};
                if (!stem(m, previous, p, 0.008f * (1 - t * 0.65f), 0, t * 0.15f)) return false;
                for (int side = -1; side <= 1; side += 2) {
                    uint32_t n = h + node * 89u + (side > 0) * 37u;
                    vec3_t petiole;
                    VectorCopy(p, petiole);
                    petiole[0] += side * varied(0.055f, 0.025f + 0.08f * shape_random(n), diversity);
                    petiole[1] += side * 0.04f;
                    petiole[2] += 0.035f;
                    float size = varied(0.30f, 0.20f + 0.26f * shape_random(n + 1), diversity) * (1 - 0.30f * t * t);
                    int shape = diversity > shape_random(n + 2) ? (variant + node + (side > 0)) % 6 : 0;
                    if (!stem(m, p, petiole, 0.003f, 0, 0)
                     || !leaf(m, petiole, side * varied(1.30f, 0.8f + shape_random(n + 3) * 1.05f, diversity),
                              size, size * varied(0.46f, 0.30f + shape_random(n + 4) * 0.26f, diversity),
                              varied(0.25f, -0.1f + shape_random(n + 5) * 0.65f, diversity), shape, segments, t * 0.2f)) return false;
                }
                VectorCopy(p, previous);
            }
        }
    } else {
        /* True pinnate fronds: a low arching rachis with closely spaced pairs
         * of tapered pinnae, broad at the middle, narrowing to the terminal tip.
         * Varied crown asymmetry, frond maturity, droop, length and pinna shape. */
        int fronds = 6 + (int)(diversity * (variant % 4));
        for (int frond = 0; frond < fronds; frond++) {
            uint32_t h = identity + frond * 2371u;
            float angle = frond * (2 * M_PIf / fronds)
                + diversity * (shape_random(h) - 0.5f) * 0.85f;
            float reach = varied(1.25f, 0.72f + 1.1f * shape_random(h + 1), diversity);
            float height = varied(0.92f, 0.42f + 0.85f * shape_random(h + 2), diversity);
            float droop = varied(0.20f, 0.04f + 0.48f * shape_random(h + 3), diversity);
            droop = fminf(droop, height * 0.55f);
            int nodes = 12;
            vec3_t previous = {0, 0, 0.025f};
            for (int node = 1; node <= nodes; node++) {
                float t = node / (float)nodes;
                float turn = angle + diversity * (shape_random(h + 4) - 0.5f) * t * t * 0.8f;
                float radius = reach * t * (0.45f + 0.55f * t);
                vec3_t p = {sinf(turn) * radius, cosf(turn) * radius,
                           0.025f + height * sinf(t * (M_PIf * 0.75f)) - droop * t * t};
                if (!stem(m, previous, p, 0.0055f * (1 - t * 0.75f), t - 1.0f / nodes, t)) return false;
                if (node >= 2) for (int side = -1; side <= 1; side += 2) {
                    float length = (0.055f + 0.43f * powf(fmaxf(0, sinf(M_PIf * t)), 0.8f))
                        * varied(1, 0.75f + 0.55f * shape_random(h + node * 31u + (side > 0)), diversity);
                    vec3_t base;
                    VectorCopy(p, base);
                    /* Alternate the pairs along the rachis instead of cloned
                     * mirror-symmetric combs. Keep leaf bases on the stem. */
                    if (side < 0) for (int j = 0; j < 3; j++) base[j] = p[j] * 0.82f + previous[j] * 0.18f;
                    float tilt = 0.16f - t * 0.35f + diversity * (shape_random(h + node * 11u) - 0.5f) * 0.3f;
                    int shape = (variant % 3 == 0) ? 4 : 2;
                    if (!leaf(m, base, turn + side * (1.13f + t * 0.22f), length,
                              length * varied(0.17f, 0.11f + 0.12f * shape_random(h + 5), diversity),
                              tilt, shape, segments, t)) return false;
                }
                VectorCopy(p, previous);
            }
        }
        /* Fern rachises are green, not woody brown sticks. */
        for (int i = 0; i < m->num_vertices; i++) m->vertices[i].bark *= 0.18f;
    }
    for (int i = 0; i < m->num_vertices; i++)
        if (VectorNormalize(m->vertices[i].normal) < 0.00001f)
            VectorSet(m->vertices[i].normal, 0, 0, 1);
    return m->num_vertices > 0 && m->num_indices > 0;
}

float Q2PX_FoliageRootHeight(float lo, float hi, float unit, float top_bias)
{
    float lower = lo + (hi - lo) * 0.88f * Q_clipf(top_bias, 0, 1);
    return lower + (hi - lower) * Q_clipf(unit, 0, 1);
}

float Q2PX_FoliageSupportArea(const vec3_t *verts, int count,
                            const vec3_t u, const vec3_t v,
                            const vec2_t lo, const vec2_t hi)
{
    if (!verts || count < 3 || count > 120) return -1;
    vec2_t points[2][128];
    for (int i = 0; i < count; i++) {
        points[0][i][0] = DotProduct(verts[i], u);
        points[0][i][1] = DotProduct(verts[i], v);
    }
    int src = 0;
    for (int edge = 0; edge < 4 && count; edge++) {
        int axis = edge / 2, next = 0, dst = 1 - src;
        float limit = (edge & 1) ? hi[axis] : lo[axis];
        float sign = (edge & 1) ? -1 : 1;
        for (int i = 0; i < count; i++) {
            const float *a = points[src][i], *b = points[src][(i + 1) % count];
            float da = (a[axis] - limit) * sign, db = (b[axis] - limit) * sign;
            if (da >= 0) { if (next == 128) return -1; points[dst][next][0] = a[0]; points[dst][next][1] = a[1]; next++; }
            if ((da < 0) != (db < 0)) {
                if (next == 128) return -1;
                float t = da / (da - db);
                for (int j = 0; j < 2; j++) points[dst][next][j] = a[j] + (b[j] - a[j]) * t;
                next++;
            }
        }
        count = next; src = dst;
    }
    double area = 0;
    for (int i = 1; i + 1 < count; i++) {
        /* Translate before products to avoid losing precision far from origin. */
        double ax = points[src][i][0] - points[src][0][0], ay = points[src][i][1] - points[src][0][1];
        double bx = points[src][i+1][0] - points[src][0][0], by = points[src][i+1][1] - points[src][0][1];
        area += ax * by - ay * bx;
    }
    return (float)(fabs(area) * 0.5);
}

float Q2PX_FoliageSupportClearance(const vec3_t p, const vec3_t n,
                                 const vec3_t *verts, int count)
{
    if (!verts || count < 3) return -1;
    float nearest = FLT_MAX, sign = 0;
    for (int i = 0; i < count; i++) {
        vec3_t edge, delta, cross;
        VectorSubtract(verts[(i + 1) % count], verts[i], edge);
        VectorSubtract(p, verts[i], delta);
        CrossProduct(edge, delta, cross);
        float len = VectorLength(edge);
        if (len < 0.00001f) continue;
        float distance = DotProduct(cross, n) / len;
        if (!sign && fabsf(distance) > 0.0001f) sign = distance > 0 ? 1 : -1;
        if (sign * distance < -0.0001f) return -1;
        nearest = fminf(nearest, fabsf(distance));
    }
    return nearest == FLT_MAX ? -1 : nearest;
}
