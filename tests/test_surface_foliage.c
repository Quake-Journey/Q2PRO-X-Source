/* Numerical geometry contract; uses the production builder and shared math. */
#include "shared/surface_foliage.h"
#include <assert.h>

/* shared.c logging/error seams; any unexpected error is a failing test. */
void Com_Error(error_type_t code, const char *fmt, ...)
{
    (void)code; fputs(fmt,stderr); abort();
}
void Com_LPrintf(print_type_t type, const char *fmt, ...)
{
    (void)type; va_list args; va_start(args,fmt); vfprintf(stderr,fmt,args); va_end(args);
}

static q2px_foliage_mesh_t a, b;
int main(int argc, char **argv)
{
    unsigned triangles = 0;
    /* Count actual holes and broken tips across the production litter bank.
     * Intact leaves dominate; a small damaged minority still exists. */
    unsigned intact=0, damaged=0;
    for(int variant=0;variant<Q2PX_FOLIAGE_VARIANTS;variant++) {
        assert(Q2PX_FoliageBuildMesh(Q2PX_OBJECT_LEAVES,variant,3,1,1,&a));
        for(int start=0;start<a.num_vertices;start+=70) {
            unsigned indices=0;float end=0;
            for(int j=start;j<start+70;j++)end=fmaxf(end,a.vertices[j].uv[1]);
            for(int j=0;j<a.num_indices;j++)indices+=a.indices[j]>=start && a.indices[j]<start+70;
            if(indices==312 && end>0.99f)intact++;else damaged++;
        }
    }
    assert(intact+damaged==180 && damaged>0 && damaged<18);
    printf("Leaf bank: intact=%u damaged=%u (less than ten percent)\n",intact,damaged);
    FILE *out = argc > 1 ? fopen(argv[1], "wb") : NULL;
    assert(argc <= 1 || out);
    for (int kind=0; kind<Q2PX_OBJECT_KINDS; kind++) for (int variant=0; variant<Q2PX_FOLIAGE_VARIANTS; variant++)
    for (int quality=0; quality<4; quality++) {
        assert(Q2PX_FoliageBuildMesh(kind,variant,quality,1,0,&a));
        assert(Q2PX_FoliageBuildMesh(kind,variant,quality,1,0,&b));
        assert(!memcmp(&a,&b,sizeof(a)));
        assert(a.num_vertices<=Q2PX_FOLIAGE_MAX_VERTS);
        assert(a.num_indices<=Q2PX_FOLIAGE_MAX_INDICES && a.num_indices%3==0);
        for (int i=0;i<a.num_vertices;i++) {
            const q2px_foliage_vertex_t *v=&a.vertices[i];
            for(int j=0;j<3;j++) {
                assert(isfinite(v->position[j]) && isfinite(v->normal[j]));
                if (!(v->position[j]>=a.mins[j] && v->position[j]<=a.maxs[j])) {fprintf(stderr,"bounds kind=%d variant=%d quality=%d vertex=%d axis=%d value=%.9g min=%.9g max=%.9g\n",kind,variant,quality,i,j,v->position[j],a.mins[j],a.maxs[j]); abort();}
            }
            assert(fabsf(VectorLength(v->normal)-1)<0.0001f);
        }
        for (int i=0;i<a.num_indices;i+=3) {
            for(int j=0;j<3;j++)assert(a.indices[i+j]<a.num_vertices);
            vec3_t e0,e1,n;
            VectorSubtract(a.vertices[a.indices[i+1]].position,a.vertices[a.indices[i]].position,e0);
            VectorSubtract(a.vertices[a.indices[i+2]].position,a.vertices[a.indices[i]].position,e1);
            CrossProduct(e0,e1,n);
            assert(VectorLength(n)>1e-10f);
            triangles++;
        }
        if(out) {
            int header[]={kind,variant,quality,a.num_vertices,a.num_indices};
            assert(fwrite(header,sizeof(header),1,out)==1);
            assert(fwrite(a.vertices,sizeof(*a.vertices),a.num_vertices,out)==a.num_vertices);
            assert(fwrite(a.indices,sizeof(*a.indices),a.num_indices,out)==a.num_indices);
        }
    }
    assert(!Q2PX_FoliageBuildMesh(-1,0,0,1,0,&a));
    assert(!Q2PX_FoliageBuildMesh(0,Q2PX_FOLIAGE_VARIANTS,0,1,0,&a));
    assert(!Q2PX_FoliageBuildMesh(0,0,4,1,0,&a));
    /* Endpoints and intermediate parameter combinations must fit fixed budgets.
     * Full clumping means a colony with six attached vines in every variant. */
    float shortest=100, longest=0;
    for(int kind=0;kind<2;kind++) for(int v=0;v<Q2PX_FOLIAGE_VARIANTS;v++) {
        assert(Q2PX_FoliageBuildMesh(kind,v,3,0,0,&a));
        assert(Q2PX_FoliageBuildMesh(kind,0,3,0,0,&b));
        assert(!memcmp(&a,&b,sizeof(a)));
        for(int d=0;d<=4;d++) for(int c=0;c<=4;c++) for(int q=0;q<4;q++) {
            assert(Q2PX_FoliageBuildMesh(kind,v,q,d*0.25f,kind?0:c*0.25f,&a));
            assert(a.num_vertices<=Q2PX_FOLIAGE_MAX_VERTS && a.num_indices<=Q2PX_FOLIAGE_MAX_INDICES);
            for(int i=0;i<a.num_vertices;i++) {
                assert(fabsf(VectorLength(a.vertices[i].normal)-1)<0.0001f);
                for(int axis=0;axis<3;axis++) assert(isfinite(a.vertices[i].position[axis]));
            }
        }
        assert(Q2PX_FoliageBuildMesh(kind,v,3,1,0,&a));
        if(!kind) {
            float length=a.maxs[1]-a.mins[1];
            shortest=fminf(shortest,length);longest=fmaxf(longest,length);
            assert(Q2PX_FoliageBuildMesh(kind,v,3,1,1,&b));
            assert(b.num_vertices>a.num_vertices*3);
        } else {
            assert(a.mins[2]>-0.05f); /* fronds never arch down through the floor */
            int leaf=0;for(int i=0;i<a.num_vertices;i++)if(a.vertices[i].bark<0.1f)leaf++;
            assert(leaf>a.num_vertices*0.75f); /* leafy pinnate silhouette, not bare stalks */
        }
    }
    assert(longest>shortest*3);
    assert(fabsf(Q2PX_SurfaceObjectScale(Q2PX_OBJECT_RUBBLE,16,0,1)-1)<.0001f);
    assert(fabsf(Q2PX_SurfaceObjectScale(Q2PX_OBJECT_RUBBLE,16,1,1)-128)<.0001f);
    for(int kind=2;kind<Q2PX_OBJECT_KINDS;kind++)for(int step=0;step<=100;step++) {
        assert(Q2PX_SurfaceObjectScale(kind,16,step*.01f,0)==16);
        float scale=Q2PX_SurfaceObjectScale(kind,16,step*.01f,1);
        assert(isfinite(scale)&&scale>0);
        if(kind==Q2PX_OBJECT_LEAVES)assert(scale>=16*.649f && scale<=20.001f);
    }
    for(int kind=Q2PX_OBJECT_RUBBLE;kind<Q2PX_OBJECT_KINDS;kind++)
    for(int variant=0;variant<Q2PX_FOLIAGE_VARIANTS;variant++)
    for(int quality=0;quality<4;quality++) for(int step=0;step<=4;step++) {
        float clumping=step*.25f;
        assert(Q2PX_FoliageBuildMesh(kind,variant,quality,1,clumping,&a));
        assert(Q2PX_FoliageBuildMesh(kind,variant,quality,1,clumping,&b));
        assert(!memcmp(&a,&b,sizeof(a)));
        assert(a.mins[2]>=0 && a.mins[2]<0.0001f);
        assert(a.maxs[2]>0.01f && a.maxs[2]<2);
        for(int v=0;v<a.num_vertices;v++)assert(fabsf(VectorLength(a.vertices[v].normal)-1)<0.0001f);
        for(int i=0;i<a.num_indices;i+=3) {
            vec3_t u,v,n;
            VectorSubtract(a.vertices[a.indices[i+1]].position,a.vertices[a.indices[i]].position,u);
            VectorSubtract(a.vertices[a.indices[i+2]].position,a.vertices[a.indices[i]].position,v);
            CrossProduct(u,v,n);assert(VectorLength(n)>1e-10f);
        }
        if(step==4) {
            assert(Q2PX_FoliageBuildMesh(kind,variant,quality,1,0,&b));
            assert(a.num_indices>b.num_indices*3);
        }
    }
    for(int i=0;i<=100;i++) {
        float previous=-100;
        for(int bias=0;bias<=100;bias++) {
            float h=Q2PX_FoliageRootHeight(-100,300,i/100.0f,bias/100.0f);
            assert(h>=previous-0.001f && h<=300);previous=h;
            if(bias==100)assert(h>=252); /* upper 12% of this support only */
        }
    }
    const vec3_t normals[]={{0,0,1},{1,0,0},{0,-1,0},{0.6f,0,0.8f}};
    for(int k=0;k<4;k++) for(int winding=0;winding<2;winding++) {
        vec3_t u,v,p={-135,37,-19},verts[4],q;
        Q2PX_FoliageTangent(normals[k],u);CrossProduct(normals[k],u,v);
        assert(fabsf(DotProduct(u,normals[k]))<0.0001f);
        assert(fabsf(VectorLength(u)-1)<0.0001f);
        const int xy[4][2]={{-1,-1},{1,-1},{1,1},{-1,1}};
        for(int j=0;j<4;j++) {
            int index=winding?3-j:j;
            VectorMA(p,xy[index][0]*10,u,verts[j]);
            VectorMA(verts[j],xy[index][1]*10,v,verts[j]);
        }
        assert(fabsf(Q2PX_FoliageSupportClearance(p,normals[k],verts,4)-10)<0.001f);
        VectorMA(p,12,u,q);assert(Q2PX_FoliageSupportClearance(q,normals[k],verts,4)<0);
        VectorMA(p,9,u,q);assert(fabsf(Q2PX_FoliageSupportClearance(q,normals[k],verts,4)-1)<0.001f);
    }
    /* Two BSP fragments cover the rectangle exactly; an opening stays empty.
     * Winding, negative coordinates and translated geometry are immaterial. */
    const vec3_t left[4]={{-10,-10,0},{0,-10,0},{0,10,0},{-10,10,0}};
    const vec3_t right[4]={{0,-10,0},{10,-10,0},{10,10,0},{0,10,0}};
    vec3_t u={1,0,0},v={0,1,0};vec2_t lo={-5,-5},hi={5,5};
    float area=Q2PX_FoliageSupportArea(left,4,u,v,lo,hi)+Q2PX_FoliageSupportArea(right,4,u,v,lo,hi);
    assert(fabsf(area-100)<0.001f);
    assert(Q2PX_FoliageSupportArea(left,4,u,v,lo,hi)<100);
    if(out)assert(!fclose(out));
    printf("PASS: %d deterministic meshes, %u nondegenerate triangles, 8 support planes/windings\n",Q2PX_OBJECT_KINDS*Q2PX_FOLIAGE_VARIANTS*4,triangles);
    return 0;
}
