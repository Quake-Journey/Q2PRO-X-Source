// Local depth buffer for the portion of the animated silhouette beneath the reticle.
// Screen-space interpolation of reciprocal depth keeps intersecting poses in order.
static void crosshair_triangle(crosshair_raster_t *r, const vec3_t a, const vec3_t b, const vec3_t c, bool enemy)
{
    float bx=b[0]-a[0], by=b[1]-a[1], cx=c[0]-a[0], cy=c[1]-a[1];
    float area=bx*cy-by*cx;
    if (fabsf(area)<1e-8f) return;
    float minx=max(0.f,min(a[0],min(b[0],c[0]))-.5f), maxx=min(r->mask.width-1.f,max(a[0],max(b[0],c[0]))-.5f);
    float miny=max(0.f,min(a[1],min(b[1],c[1]))-.5f), maxy=min(r->mask.height-1.f,max(a[1],max(b[1],c[1]))-.5f);
    if (minx>maxx || miny>maxy) return;
    for (int y=(int)ceilf(miny); y<=(int)maxy; y++)
        for (int x=(int)ceilf(minx); x<=(int)maxx; x++) {
            float dx=x+.5f-a[0],dy=y+.5f-a[1];
            float u=(dx*cy-dy*cx)/area,v=(bx*dy-by*dx)/area;
            if (u<0 || v<0 || u+v>1) continue;
            float iz=a[2]+u*(b[2]-a[2])+v*(c[2]-a[2]);
            int idx=y*r->mask.width+x;
            if (iz>r->mask.depth[idx]) {
                r->mask.depth[idx]=iz;
                r->mask.enemy[idx]=enemy;
            }
        }
}

static void crosshair_project(const crosshair_raster_t *r,const vec3_t camera,vec3_t screen)
{
    screen[2]=1.f/camera[2];
    screen[0]=(r->cx+r->fx*camera[0]*screen[2]-r->mask.left)*r->mask.width/r->mask.w;
    screen[1]=(r->cy-r->fy*camera[1]*screen[2]-r->mask.top)*r->mask.height/r->mask.h;
}

static void raster_crosshair_mesh(crosshair_raster_t *r, int count, const uint16_t *indices, int n, bool enemy)
{
    static vec3_t camera[AVFX_CASTER_MAX_VERTS], projected[AVFX_CASTER_MAX_VERTS];
    for (int i=0; i<count; i++) {
        vec3_t d;
        VectorSubtract(avfx_caster_world_positions[i],r->eye,d);
        camera[i][0]=DotProduct(d,r->axis[1]);
        camera[i][1]=DotProduct(d,r->axis[2]);
        camera[i][2]=DotProduct(d,r->axis[0]);
        if (camera[i][2]>=.01f) crosshair_project(r,camera[i],projected[i]);
    }
    for (int i=0; i+2<n; i+=3) {
        int ia=indices[i], ib=indices[i+1], ic=indices[i+2];
        if (camera[ia][2]>=.01f && camera[ib][2]>=.01f && camera[ic][2]>=.01f) {
            crosshair_triangle(r,projected[ia],projected[ib],projected[ic],enemy);
            continue;
        }
        // An arm or weapon can cross the eye plane at point-blank range.
        vec3_t clipped[4];
        int used=0;
        for (int j=0; j<3; j++) {
            const float *a=camera[indices[i+(j+2)%3]], *b=camera[indices[i+j]];
            if ((a[2]>=.01f)!=(b[2]>=.01f)) {
                vec3_t p;
                float t=(.01f-a[2])/(b[2]-a[2]);
                p[0]=a[0]+t*(b[0]-a[0]); p[1]=a[1]+t*(b[1]-a[1]); p[2]=.01f;
                crosshair_project(r,p,clipped[used++]);
            }
            if (b[2]>=.01f) { VectorCopy(projected[indices[i+j]],clipped[used]); used++; }
        }
        for (int j=2; j<used; j++)
            crosshair_triangle(r,clipped[0],clipped[j-1],clipped[j],enemy);
    }
}
