/* Q2PRO-X authored foliage shading. GPL-2.0-or-later. */
#define FOL_GLSL(...) #__VA_ARGS__ "\n"
static const char foliage_vs[] = OBJECT_SHADOW_VS FOL_GLSL(
    layout(location=0) in vec3 a_position;
    layout(location=1) in vec3 a_normal;
    layout(location=2) in vec4 a_detail;
    layout(location=3) in vec4 a_root;
    layout(location=4) in vec4 a_axis;
    layout(location=5) in vec4 a_up;
    layout(location=6) in vec4 a_light0;
    layout(location=7) in vec4 a_light1;
    layout(location=8) in vec4 a_light2;
    layout(location=9) in vec4 a_light3;
    layout(location=10) in vec4 a_fall;
    uniform mat4 u_proj, u_view;
    uniform sampler2D u_styles;
    uniform float u_time, u_wind, u_diversity;
    uniform int u_kind;
    uniform vec3 u_color;
    uniform float u_color_variation, u_falling, u_fall_speed, u_fall_amount;
    out vec3 v_world, v_normal, v_light, v_local;
    flat out float v_variation, v_random;
    flat out vec3 v_tint;
    out float v_fall_opacity;
    out vec4 v_detail;
    vec3 lightpart(vec4 c) {
        return c.rgb * texelFetch(u_styles, ivec2(int(c.w+0.5),0),0).r;
    }
    vec3 leaf_tint(vec3 rgb,float offset) {
        if(u_color_variation<=0.0)return rgb;
        vec4 k=vec4(0,-0.33333333,0.66666667,-1);
        vec4 p=mix(vec4(rgb.bg,k.wz),vec4(rgb.gb,k.xy),step(rgb.b,rgb.g));
        vec4 q=mix(vec4(p.xyw,rgb.r),vec4(rgb.r,p.yzx),step(p.x,rgb.r));
        float d=q.x-min(q.w,q.y);
        vec3 hsv=vec3(abs(q.z+(q.w-q.y)/(6.0*d+0.000001)),d/(q.x+0.000001),q.x);
        hsv.x=fract(hsv.x+offset*u_color_variation);
        hsv.y=clamp(hsv.y*(1.0+offset*u_color_variation*.3),0.0,1.0);
        hsv.z=clamp(hsv.z*(1.0+offset*u_color_variation*.5),0.0,1.0);
        vec3 wave=abs(fract(hsv.xxx+vec3(0,0.66666667,0.33333333))*6.0-3.0);
        return hsv.z*mix(vec3(1),clamp(wave-1.0,0.0,1.0),hsv.y);
    }
    void main() {
        vec3 n=normalize(a_up.xyz), u=normalize(a_axis.xyz), v=cross(n,u);
        mat3 basis=mat3(u,v,n);
        vec3 local=a_position;
        vec3 proportions=vec3(1);
        if(u_kind>=2) {
            proportions+=u_diversity*vec3(.30*sin(a_axis.w*1.71),.30*sin(a_axis.w*2.37+1.0),.45*sin(a_axis.w*3.19+2.0));
            local*=proportions;
        }
        float phase=u_time*1.3+a_axis.w;
        float sway=sin(phase)*0.065+sin(phase*2.17)*0.022;
        /* One continuous deformation field for branches AND leaves avoids
         * cracks at attachments. Its exact inverse-transpose bends normals. */
        float coordinate=u_kind==0 ? -a_position.y*0.1 : local.z;
        if(u_kind==2 || u_kind==3) coordinate=0.0;
        if(u_kind==4) coordinate*=0.22;
        float flexibility=clamp(coordinate,0.0,1.5);
        float bend=sway*u_wind;
        local.x += bend*flexibility;
        vec3 normal=a_normal/proportions;
        if(coordinate>0.0 && coordinate<1.5) {
            if(u_kind==0) normal.y += bend*0.1*a_normal.x;
            else normal.z -= bend*normal.x*(u_kind==4?0.22:1.0);
        }
        v_local=a_position;v_variation=a_axis.w;
        /* Object identity must never be reconstructed from perspective-
         * interpolated floats: tiny rounding changes become large hash jumps. */
        uint identity=uint(a_axis.w*4096.0)^uint(a_detail.w*65536.0);
        identity^=identity>>16;identity*=2246822519u;
        identity^=identity>>13;identity*=3266489917u;identity^=identity>>16;
        v_random=float(identity>>8)*(1.0/16777216.0);
        /* Separate fixed random stream: thinning must not select a common
         * flight phase, colour or prototype. Whole leaves share a_detail.w.
         * Rejected triangles collapse before flight/lighting and rasterization. */
        if(u_kind==4 && u_falling>0.0) {
            uint choice=identity^2654435769u;
            choice^=choice>>16;choice*=2246822519u;
            choice^=choice>>13;choice*=3266489917u;choice^=choice>>16;
            if(a_fall.x<=0.0 || float(choice>>8)*(1.0/16777216.0)>=u_fall_amount) {
                v_world=vec3(0);v_normal=vec3(0,0,1);v_light=vec3(0);
                v_tint=vec3(0);v_detail=vec4(0);v_fall_opacity=0.0;
                gl_Position=vec4(2,2,2,1);return;
            }
        }
        v_tint=u_kind==4?leaf_tint(u_color,v_random-.5):
            mix(vec3(1),mix(vec3(.78,.86,.96),vec3(1.16,1.06,.9),v_random),u_color_variation);
        v_fall_opacity=1.0;
        vec3 falling_offset=vec3(0);
        if(u_kind==4 && u_falling>0.0) {
            float span=max(a_fall.x,1.0);
            float cycle=fract(u_time*u_fall_speed*(.7+.6*v_random)/span+v_random);
            float yaw=u_time*(.6+v_random*1.7)+v_variation;
            float landing=1.0-smoothstep(.75,1.0,cycle);
            float roll=sin(u_time*(1.4+v_random)+v_variation)*landing;
            mat3 rz=mat3(cos(yaw),-sin(yaw),0,sin(yaw),cos(yaw),0,0,0,1);
            mat3 ry=mat3(cos(roll),0,sin(roll),0,1,0,-sin(roll),0,cos(roll));
            local=rz*ry*local;normal=rz*ry*normal;
            float envelope=sin(cycle*3.14159265);
            falling_offset=vec3(sin(yaw*.79),cos(yaw*.63),0)*u_wind*a_fall.z*envelope;
            falling_offset.z=a_fall.y*landing+span*(1.0-cycle);
            v_fall_opacity=smoothstep(0.0,.06,cycle)*(1.0-smoothstep(.90,1.0,cycle));
            if(a_fall.x<=0.0)v_fall_opacity=0.0;
        }
        v_world=a_root.xyz+basis*(local*a_root.w)+falling_offset;
        if(u_object_flashlight>0.0) {
            gl_Position=u_object_flash_vp*vec4(v_world,1);
            v_normal=n;v_light=vec3(0);v_detail=vec4(0);
            return;
        }
        if(u_object_shadow>0.0) {
            if(u_kind==2) {
                /* Ambient contact only: bound sideways projection near the
                 * stone base rather than inventing a distant lamp direction. */
                vec3 support=a_root.xyz-n*0.18;
                float height=dot(v_world-support,n);
                float sunlight=(n.z>=0.5 && dot(u_object_shadow_sun.xyz,n)>0.0)?u_object_shadow_sun.w:0.0;
                v_world-=n*max(0.0,height-a_root.w*0.35)*(1.0-sunlight);
            }
            v_world=object_shadow_project(v_world,a_root.xyz-n*0.18,n);
            gl_Position=u_proj*u_view*vec4(v_world,1);
            v_object_shadow_clip=gl_Position.zw;
            v_normal=n;v_light=vec3(0);v_detail=vec4(0);
            return;
        }
        v_normal=normalize(basis*normal);
        v_light=lightpart(a_light0)+lightpart(a_light1)+lightpart(a_light2)+lightpart(a_light3);
        v_detail=a_detail;
        gl_Position=u_proj*u_view*vec4(v_world,1);
    }
);

static const char foliage_fs[] = OBJECT_SHADOW_FS FOL_GLSL(
    in vec3 v_world, v_normal, v_light, v_local;
    flat in float v_variation, v_random;
    flat in vec3 v_tint;
    in float v_fall_opacity;
    in vec4 v_detail;
    uniform vec3 u_color, u_eye;
    uniform vec4 u_settings, u_fog;
    uniform int u_kind;
    uniform float u_fog_on;
    uniform highp sampler2DArray u_ground_albedo, u_ground_normal;
    uniform int u_ground_base;
    uniform float u_ground_textured;
    layout(location=0) out vec4 o_color;
uniform vec4  u_grass_celestial;
uniform vec4  u_grass_light_p0;
uniform vec4  u_grass_light_p1;
uniform vec4  u_grass_light_p2;
uniform vec4  u_ll_origins[8];
uniform vec4  u_ll_strength[8];
uniform vec4  u_ll_meta;
uniform vec4  u_dl_origins[16];
uniform vec4  u_dl_colors[16];
uniform vec4  u_dl_meta;
uniform vec4  u_fl_origin_range;
uniform vec4  u_fl_dir_cone;
uniform vec4  u_fl_color_intensity;
uniform vec4  u_fl_softness;
uniform vec4  u_em_map_origins[32];
uniform vec4  u_em_map_colors[32];
uniform vec4  u_em_map_meta;
uniform vec4  u_em_spawn_origins[16];
uniform vec4  u_em_spawn_colors[16];
uniform vec4  u_em_spawn_meta;
vec3 response_normal, response_eye;
float response_rough, response_bark;
float object_facing(vec3 p, vec3 origin) {
    vec3 delta=origin-p;
    float d2=dot(delta,delta);
    if(d2<0.000001)return 0.0;
    vec3 l=delta*inversesqrt(d2);
    float facing=mix(0.22+0.78*abs(dot(response_normal,l)),max(dot(response_normal,l),0.0),response_bark);
    vec3 h=l+response_eye;h*=inversesqrt(max(dot(h,h),0.000001));
    float spec=.04*pow(max(dot(response_normal,h),0.0),mix(64.0,4.0,response_rough*response_rough))*max(dot(response_normal,l),0.0);
    return facing+spec;
}
float light_fade(vec3 p, vec4 origin_radius, float softness) {
    float radius = max(origin_radius.w, 1.0);
    float dist = distance(p, origin_radius.xyz);
    if (dist >= radius) return 0.0;
    float t = clamp(1.0 - dist / radius, 0.0, 1.0);
    float shaped = pow(t, 1.0 / max(softness, 0.001));
    return shaped * shaped * (3.0 - 2.0 * shaped) * object_facing(p,origin_radius.xyz);
}
float lightning_boost(vec3 p) {
    int count = int(u_ll_meta.x + 0.5);
    float best = 0.0;
    for (int i = 0; i < 8; ++i) {
        if (i >= count) break;
        if (u_ll_strength[i].y < 0.5) continue;
        float f = light_fade(p, u_ll_origins[i], 1.0 / max(u_ll_meta.y, 0.001));
        best = max(best, f * u_ll_strength[i].x);
    }
    return clamp(best, 0.0, 1.0);
}
float flashlight_boost(vec3 p) {
    float intensity = u_fl_color_intensity.a;
    if (intensity <= 0.001) return 0.0;
    vec3 delta = p - u_fl_origin_range.xyz;
    float dist = length(delta);
    float range = max(u_fl_origin_range.w, 1.0);
    if (dist >= range || dist < 0.001) return 0.0;
    float d = dot(delta / dist, u_fl_dir_cone.xyz);
    float outer = u_fl_dir_cone.w;
    if (d <= outer) return 0.0;
    float softness = clamp(u_fl_softness.x, 0.0, 1.0);
    float inner = outer + (1.0 - outer) * (1.0 - softness);
    float angular = d >= inner ? 1.0 : smoothstep(outer, inner, d);
    float radial = 1.0 - dist / range;
    return clamp(intensity * angular * radial * radial * object_facing(p,u_fl_origin_range.xyz), 0.0, 1.0);
}
vec4 dlight_sample(vec3 p) {
    int count = int(u_dl_meta.x + 0.5);
    float strength = clamp(u_dl_meta.z, 0.0, 2.0);
    vec3 tint = vec3(0.0); float best = 0.0;
    for (int i = 0; i < 16; ++i) {
        if (i >= count) break;
        if (u_dl_colors[i].a <= 0.001) continue;
        float f = light_fade(p, u_dl_origins[i], u_dl_meta.y) * strength;
        best = max(best, f); tint += u_dl_colors[i].rgb * f;
    }
    return vec4(tint, clamp(best, 0.0, 1.0));
}
vec4 emissive_sample(vec3 p) {
    vec3 tint = vec3(0.0); float best = 0.0;
    int mc = min(int(u_em_map_meta.x + 0.5), 32);
    for (int i = 0; i < 32; ++i) {
        if (i >= mc) break; if (u_em_map_colors[i].a <= 0.001) continue;
        float f = light_fade(p, u_em_map_origins[i], u_em_map_meta.y) * u_em_map_meta.z;
        best = max(best, f); tint += u_em_map_colors[i].rgb * f;
    }
    int sc = min(int(u_em_spawn_meta.x + 0.5), 16);
    for (int i = 0; i < 16; ++i) {
        if (i >= sc) break; if (u_em_spawn_colors[i].a <= 0.001) continue;
        float f = light_fade(p, u_em_spawn_origins[i], u_em_spawn_meta.y) * u_em_spawn_meta.z;
        best = max(best, f); tint += u_em_spawn_colors[i].rgb * f;
    }
    return vec4(tint, clamp(best, 0.0, 1.0));
}

    void main() {
        if(v_fall_opacity<=0.001)discard;
        if(u_object_flashlight>0.0) {
            o_color=object_flashlight_depth(v_world);return;
        }
        if(u_object_shadow>0.0) {
            if(!object_shadow_receiver()) discard;
            float fog=u_fog_on>0.5?u_fog.a*gl_FragCoord.z/gl_FragCoord.w:0.0;
            o_color=vec4(0,0,0,u_object_shadow*exp(-fog*fog));
            return;
        }
        float bark=v_detail.z;
        vec3 n=normalize(v_normal);
        vec3 eye=normalize(u_eye-v_world);
        /* Generated solids carry outward geometric normals. The BSP renderer
         * uses CW front faces; mirrored views change that state again. Neither
         * may turn a stone's lit side inward. Only thin foliage is two-sided. */
        if(u_kind!=2 && u_kind!=3 && !gl_FrontFacing) n=-n;
        float u=v_detail.x, t=v_detail.y;
        float footprint=max(fwidth(u),fwidth(t));
        float detail=1.0-smoothstep(0.025,0.12,footprint);
        float midrib=exp(-abs(u)*55.0);
        float veins=pow(max(0.0,cos((t-abs(u)*0.22)*62.83)),18.0)*exp(-abs(u)*1.2);
        vec3 albedo=mix(u_kind==4?v_tint:u_color,vec3(0.10,0.055,0.018),bark);
        albedo*=mix(0.80,1.08,sin(t*3.14159))*mix(1.0,0.76,midrib*detail*(1.0-bark));
        albedo*=1.0+0.08*veins*detail*(1.0-bark);
        if(u_kind==2 || u_kind==3) {
            /* Stable local grain; unresolved frequencies tend to their mean.
             * Stone/soil are opaque, without the leaf transmission response. */
            float freq=u_kind==2?38.0:76.0;
            float resolved=1.0-smoothstep(0.35,1.0,length(fwidth(v_local))*freq);
            float grain=sin(v_local.x*freq+v_variation)*sin(v_local.y*freq*1.13)*sin(v_local.z*freq*0.83+1.7);
            albedo=u_color*v_tint*(1.0+grain*resolved*(u_kind==2?0.10:0.18));
            if(u_ground_textured>0.0) {
                /* Shared authored stone/mineral and earth basis images,
                 * triplanar UVs with real mip filtering: no seams or repeated
                 * screen-space hash/noise evaluation. Each piece keeps its ID. */
                int pick=min(int(v_random*3.0),2);
                int layer=u_kind==2?(pick==0?6:pick==1?10:19):pick;
                float slice=float(u_ground_base+layer);
                vec3 uv=v_world*(u_kind==2?.018:.04)+vec3(v_random*13.0,v_variation,0);
                vec3 weights=pow(abs(n),vec3(4));weights/=max(dot(weights,vec3(1)),.0001);
                vec3 tx=texture(u_ground_albedo,vec3(uv.yz,slice)).rgb;
                vec3 ty=texture(u_ground_albedo,vec3(uv.xz,slice)).rgb;
                vec3 tz=texture(u_ground_albedo,vec3(uv.xy,slice)).rgb;
                vec3 nx=texture(u_ground_normal,vec3(uv.yz,slice)).xyz*2.0-1.0;
                vec3 ny=texture(u_ground_normal,vec3(uv.xz,slice)).xyz*2.0-1.0;
                vec3 nz=texture(u_ground_normal,vec3(uv.xy,slice)).xyz*2.0-1.0;
                vec3 perturb=weights.x*vec3(0,nx.x,nx.y)+weights.y*vec3(ny.x,0,ny.y)+weights.z*vec3(nz.x,nz.y,0);
                n=normalize(n+perturb*.45);
                vec3 reference=u_kind==2?vec3(.33,.31,.28):vec3(.24,.12,.055);
                albedo=(tx*weights.x+ty*weights.y+tz*weights.z)*v_tint*(u_color/reference);
            }
            bark=1.0;
        }
        /* Thin leaf backs transmit some direct light; static lightstyles are
         * sampled from the actual support and never replaced by fullbright. */
        response_normal=n;response_eye=eye;response_bark=bark;
        response_rough=max(u_settings.z,mix(0.85,u_settings.z,detail));
        vec3 col=albedo;
        if(u_grass_light_p0.x<0.5) {
            col*=v_light+vec3(max(0.0,0.10-max(v_light.r,max(v_light.g,v_light.b))));
        } else {
            vec3 static_light=max(v_light*u_grass_light_p0.y,vec3(u_grass_light_p0.z));
            vec3 daylight_col=col*max(static_light,vec3(.42));
            col*=static_light*u_grass_celestial.rgb;
            float fl=u_grass_light_p1.x>0.0?flashlight_boost(v_world)*u_grass_light_p1.x:0.0;
            float ll=u_grass_light_p1.y>0.0?lightning_boost(v_world)*u_grass_light_p1.y:0.0;
            vec4 dl=vec4(0),em=vec4(0);
            if(u_grass_light_p1.z>0.0)dl=dlight_sample(v_world);
            dl.a*=u_grass_light_p1.z;dl.rgb*=u_grass_light_p1.z*u_grass_light_p1.w;
            if(u_grass_light_p2.x>0.0)em=emissive_sample(v_world);
            em.a*=u_grass_light_p2.x;em.rgb*=u_grass_light_p2.x*u_grass_light_p2.y;
            float local=clamp(max(max(fl,ll),max(dl.a,em.a))*u_grass_light_p0.w,0.0,1.0);
            vec3 tint=u_fl_color_intensity.rgb*fl+dl.rgb+em.rgb;
            col=mix(col,daylight_col*(vec3(1)+clamp(tint,vec3(0),vec3(2))),local);
        }
        if(u_fog_on>0.5) {
            float d=u_fog.a*gl_FragCoord.z/gl_FragCoord.w;
            col=mix(col,u_fog.rgb,1.0-exp(-d*d));
        }
        o_color=vec4(col,v_fall_opacity);
    }
);
#undef FOL_GLSL
