/* Private, map-owned indirection. Each world grid vertex stores six fixed
 * probe identities (geometric normal hemispheres). The fragment interpolates
 * four tetrahedron vertices: cost is independent of the map's probe count.
 * Camera position is NEVER an input to this map or its lifetime. */
#define AVFX_ENV_GRID_CELLS 32768

static int avfx_environment_grid_index(int x, int y, int z)
{
    return (z*avfx_env.grid_dims[1]+y)*avfx_env.grid_dims[0]+x;
}

static void avfx_environment_build_grid(void)
{
    const bsp_t *bsp = avfx_env.world;
    vec3_t lo = {1e30f,1e30f,1e30f}, hi = {-1e30f,-1e30f,-1e30f};
    for (int i = 0; i < bsp->numleafs; i++) {
        vec3_t point;
        if (!avfx_environment_seed(bsp,&bsp->leafs[i],point)) continue;
        for (int a = 0; a < 3; a++) {
            lo[a] = min(lo[a],point[a]); hi[a] = max(hi[a],point[a]);
        }
    }
    int cells;
    avfx_env.grid_step = 128.0f;
    for (;;) {
        cells = 1;
        for (int a = 0; a < 3; a++) {
            avfx_env.grid_min[a] = floorf(lo[a]/avfx_env.grid_step)*avfx_env.grid_step;
            avfx_env.grid_dims[a] = max(2,(int)ceilf((hi[a]-avfx_env.grid_min[a])/avfx_env.grid_step)+1);
            if (avfx_env.grid_dims[a] > AVFX_ENV_GRID_CELLS/cells) {
                cells = AVFX_ENV_GRID_CELLS+1; break;
            }
            cells *= avfx_env.grid_dims[a];
        }
        const int layers = (cells*2+avfx_env.size*avfx_env.size-1)/(avfx_env.size*avfx_env.size);
        if (cells <= AVFX_ENV_GRID_CELLS
            && layers+avfx_env.count*12 <= gl_config.max_array_texture_layers) break;
        avfx_env.grid_step *= 2.0f;
        if (avfx_env.grid_step > 65536) return;
    }
    avfx_env.grid_cells = cells;
    avfx_env.grid_ids = Z_Malloc((size_t)cells*sizeof(*avfx_env.grid_ids));
    avfx_env.grid_marks = Z_Malloc((size_t)cells*6*sizeof(*avfx_env.grid_marks));
    memset(avfx_env.grid_marks,0,(size_t)cells*6*sizeof(*avfx_env.grid_marks));
    bool used[AVFX_ENV_PROBES] = {0};
    for (int z = 0; z < avfx_env.grid_dims[2]; z++)
    for (int y = 0; y < avfx_env.grid_dims[1]; y++)
    for (int x = 0; x < avfx_env.grid_dims[0]; x++) {
        const int at = avfx_environment_grid_index(x,y,z);
        vec3_t point = {avfx_env.grid_min[0]+x*avfx_env.grid_step,
                        avfx_env.grid_min[1]+y*avfx_env.grid_step,
                        avfx_env.grid_min[2]+z*avfx_env.grid_step};
        float best[6] = {1e30f,1e30f,1e30f,1e30f,1e30f,1e30f};
        int ids[6] = {0};
        const mleaf_t *leaf = BSP_PointLeaf(bsp->nodes,point);
        const bool air = !(leaf->contents[0]&CONTENTS_SOLID) && leaf->cluster >= 0;
        for (int i = 0; i < avfx_env.count; i++) {
            const avfx_environment_probe_t *p = &avfx_env.probes[i];
            vec3_t d, outside;
            VectorSubtract(p->origin,point,d);
            for (int a = 0; a < 3; a++)
                outside[a] = point[a]-Q_clipf(point[a],p->mins[a],p->maxs[a]);
            float score = 64+DotProduct(d,d)+4*DotProduct(outside,outside);
            /* A grid vertex inside rock still needs a stable interpolation
             * value. For open vertices prefer actual same-room visibility. */
            if (air && !avfx_environment_visible(bsp->nodes,point,p->origin)) score += 1e12f;
            for (int n = 0; n < 6; n++) {
                const float behind = min((n&1) ? -d[n/2] : d[n/2],0.0f);
                const float value = score+16*behind*behind;
                if (value < best[n]) { best[n] = value; ids[n] = i; }
            }
        }
        for (int n = 0; n < 6; n++) {
            avfx_env.grid_ids[at][n] = ids[n]; used[ids[n]] = true;
        }
        avfx_env.grid_ids[at][6] = avfx_env.grid_ids[at][7] = 0;
    }
    /* Drop points which the actual receiver lookup never uses, rather than
     * allocating the maximum on every BSP just because that many fit. */
    int remap[AVFX_ENV_PROBES], count = 0;
    for (int i = 0; i < avfx_env.count; i++) {
        remap[i] = count;
        if (used[i]) avfx_env.probes[count++] = avfx_env.probes[i];
    }
    for (int i = 0; i < cells; i++)
        for (int n = 0; n < 6; n++) avfx_env.grid_ids[i][n] = remap[avfx_env.grid_ids[i][n]];
    avfx_env.count = count;
    avfx_env.grid_layers = (cells*2+avfx_env.size*avfx_env.size-1)/(avfx_env.size*avfx_env.size);
    /* Cache exact polygon bounds once. Leaf AABBs include empty volume and
     * several unrelated wall directions; they over-requested 87/107 points
     * at the q2dm3 spawn. Only an actually visible receiver's stencil is needed. */
    avfx_env.receivers = Z_Malloc((size_t)bsp->numfaces*sizeof(*avfx_env.receivers));
    memset(avfx_env.receivers,0,(size_t)bsp->numfaces*sizeof(*avfx_env.receivers));
    for (int fi = 0; fi < bsp->numfaces; fi++) {
        const mface_t *face = &bsp->faces[fi];
        avfx_environment_receiver_t *r = &avfx_env.receivers[fi];
        if (face->numsurfedges < 3 || !face->firstsurfedge || !face->plane) continue;
        vec3_t normal, low = {1e30f,1e30f,1e30f}, high = {-1e30f,-1e30f,-1e30f};
        for (int a = 0; a < 3; a++) normal[a] = face->plane->normal[a]*((face->drawflags&DSURF_PLANEBACK) ? -1 : 1);
        int axis = 0;
        for (int a = 1; a < 3; a++) if (fabsf(normal[a]) > fabsf(normal[axis])) axis = a;
        r->normal_index = axis*2+(normal[axis]<0);
        for (int i = 0; i < face->numsurfedges; i++) {
            const msurfedge_t *se = &face->firstsurfedge[i];
            const float *p = bsp->vertices[bsp->edges[se->edge].v[se->vert]].point;
            for (int a = 0; a < 3; a++) {
                low[a] = min(low[a],p[a]+normal[a]*4);
                high[a] = max(high[a],p[a]+normal[a]*4);
            }
        }
        for (int a = 0; a < 3; a++) {
            /* Forward leaf marks are conservative. Retain the actual polygon
             * box for the same frustum test used by ordinary BSP entities. */
            r->bounds[0][a] = low[a]-normal[a]*4-1;
            r->bounds[1][a] = high[a]-normal[a]*4+1;
            r->lo[a] = Q_clip((int)floorf((low[a]-avfx_env.grid_min[a])/avfx_env.grid_step),0,avfx_env.grid_dims[a]-2);
            r->hi[a] = Q_clip((int)floorf((high[a]-avfx_env.grid_min[a])/avfx_env.grid_step)+1,1,avfx_env.grid_dims[a]-1);
        }
        r->valid = true;
    }
}

static void avfx_environment_upload_grid(void)
{
    const size_t values = (size_t)avfx_env.grid_layers*avfx_env.size*avfx_env.size*4;
    float *data = Z_Malloc(values*sizeof(*data));
    memset(data,0,values*sizeof(*data));
    for (int i = 0; i < avfx_env.grid_cells; i++)
        for (int n = 0; n < 6; n++) data[i*8+n] = avfx_env.grid_ids[i][n];
    qglTexSubImage3D(GL_TEXTURE_2D_ARRAY,0,0,0,avfx_env.count*12,
                    avfx_env.size,avfx_env.size,avfx_env.grid_layers,GL_RGBA,GL_FLOAT,data);
    Z_Free(data);
}

static bool avfx_environment_receiver(const mface_t *face)
{
    if (face->drawflags & (SURF_SKY|SURF_NODRAW|SURF_TRANS_MASK|SURF_WARP)) return false;
    /* Share the accepted topology class with the material evaluator, including
     * slope thresholds and static-world eligibility. */
    int cls;
    bool armed;
    R_AvfxSurfaceDrawing_FaceState((int)(face-avfx_env.world->faces),&cls,&armed);
    if (!armed || cls < 1 || cls > 3) return false;
    const int lane = cls == 2 ? 0 : cls == 1 ? 1 : 2;
    for (int li = 0; li < 2; li++) {
        const vec4_t *v = gls.u_block.avfx_surfmat_cov[li];
        if (v[10][3] > 0.5f && v[11][3] > 0 && v[13][3] > 0
            && gls.u_block.avfx_metal_controls[li][0] > 0
            && v[1][0] > 0 && v[1][1] > 0 && v[0][lane] > 0.5f) return true;
    }
    return false;
}

/* Only ordinary forward-frame visible receivers can demand capture work.
 * PVS/frustum/area visibility is already represented by their drawframe marks.
 * This changes work priority, never the fixed indirection or source identity. */
static void avfx_environment_demand(void)
{
    for (int i = 0; i < avfx_env.count; i++) avfx_env.probes[i].demand = 0;
    avfx_env.needed = 0;
    if (++avfx_env.grid_generation == 0) {
        memset(avfx_env.grid_marks,0,(size_t)avfx_env.grid_cells*6*sizeof(*avfx_env.grid_marks));
        avfx_env.grid_generation = 1;
    }
    const bsp_t *bsp = avfx_env.world;
    for (int fi = 0; fi < bsp->numfaces; fi++) {
        const mface_t *face = &bsp->faces[fi];
        const avfx_environment_receiver_t *r = &avfx_env.receivers[fi];
        if (!r->valid || face->drawframe != glr.drawframe || !avfx_environment_receiver(face)) continue;
        if (GL_CullBox(r->bounds) == CULL_OUT) continue;
        const float side = PlaneDiffFast(glr.fd.vieworg,face->plane)*((face->drawflags&DSURF_PLANEBACK) ? -1 : 1);
        if (side <= 0) continue; /* back-face raster culling must also save capture work */
        const unsigned n = r->normal_index;
        for (int z = r->lo[2]; z <= r->hi[2]; z++)
        for (int y = r->lo[1]; y <= r->hi[1]; y++)
        for (int x = r->lo[0]; x <= r->hi[0]; x++) {
            const int at = avfx_environment_grid_index(x,y,z);
            if (avfx_env.grid_marks[at*6+n] == avfx_env.grid_generation) continue;
            avfx_env.grid_marks[at*6+n] = avfx_env.grid_generation;
            vec3_t d = {avfx_env.grid_min[0]+x*avfx_env.grid_step-glr.fd.vieworg[0],
                        avfx_env.grid_min[1]+y*avfx_env.grid_step-glr.fd.vieworg[1],
                        avfx_env.grid_min[2]+z*avfx_env.grid_step-glr.fd.vieworg[2]};
            const float priority = 1.0f/(1.0f+DotProduct(d,d)/(512.0f*512.0f));
            {
                avfx_environment_probe_t *p = &avfx_env.probes[avfx_env.grid_ids[at][n]];
                if (p->demand == 0) avfx_env.needed++;
                p->demand = max(p->demand,priority);
            }
        }
    }
}
