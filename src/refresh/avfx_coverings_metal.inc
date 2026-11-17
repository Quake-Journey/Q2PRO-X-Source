/* Identical helper source in compact and universal Coverings.
 * Uniform recipes and the shared published environment. No shader key, implicit
 * derivatives, discard, depth write or real geometry. */
static void write_coverings_metal_helpers(sizebuf_t *buf)
{
    GLSL(
        uniform highp sampler2DArray u_avfx_environment_map;
        vec3 cov_reflected[2];
        vec3 cov_environment_lookup(vec3 direction, float mip, float bank) {
            vec3 a = abs(direction);
            vec2 uv;
            float face;
            if (a.x >= a.y && a.x >= a.z) {
                face = direction.x >= 0.0 ? 0.0 : 1.0;
                uv = vec2(direction.x >= 0.0 ? -direction.y : direction.y, direction.z) / max(a.x, 0.0001);
            } else if (a.y >= a.z) {
                face = direction.y >= 0.0 ? 2.0 : 3.0;
                uv = vec2(direction.y >= 0.0 ? direction.x : -direction.x, direction.z) / max(a.y, 0.0001);
            } else {
                face = direction.z >= 0.0 ? 4.0 : 5.0;
                uv = vec2(direction.x, direction.z >= 0.0 ? -direction.y : direction.y) / max(a.z, 0.0001);
            }
            return max(textureLod(u_avfx_environment_map, vec3(uv * 0.5 + 0.5, face + bank),
                                   clamp(mip, 0.0, u_avfx_environment_maxs.w)).rgb, vec3(0.0));
        }
        vec3 cov_environment_ray(vec3 P, vec3 L, vec3 origin, vec3 mins, vec3 maxs) {
            vec3 safeL = mix(vec3(-1.0), vec3(1.0), step(vec3(0.0), L)) * max(abs(L), vec3(0.0001));
            vec3 farT = max((mins - P) / safeL, (maxs - P) / safeL);
            float hit = max(0.0, min(farT.x, min(farT.y, farT.z)));
            vec3 corrected = P + L * hit - origin;
            float len = length(corrected);
            corrected = len > 0.0001 ? corrected / len : L;
            /* Six axial rays only approximate a room. Outside their proxy,
             * smoothly remove parallax, never the actual room illumination. */
            float outside = length(P - clamp(P, mins, maxs));
            return mix(corrected, L, smoothstep(0.0, 64.0, outside));
        }
        float cov_smith_lambda(vec3 W, vec3 N, vec3 T, vec3 B, vec2 alpha) {
            float n = max(dot(N, W), 0.001);
            vec2 t = vec2(dot(T,W), dot(B,W)) * alpha;
            return 0.5 * (sqrt(1.0 + dot(t,t)/(n*n)) - 1.0);
        }
        int cov_environment_grid_probe(ivec3 cell, int normalIndex) {
            ivec3 dims = ivec3(u_avfx_environment_maxs.xyz);
            int address = ((cell.z*dims.y+cell.y)*dims.x+cell.x)*2+normalIndex/4;
            int size = int(u_avfx_environment_mins.w);
            ivec3 tc = ivec3(address%size,(address/size)%size,
                            int(u_avfx_environment_blend.z)+address/(size*size));
            return clamp(int(texelFetch(u_avfx_environment_map,tc,0)[normalIndex%4]+0.5),
                         0,int(u_avfx_environment.w)-1);
        }
        void cov_environment_stencil(vec3 P, vec3 surfaceN, out ivec4 ids, out vec4 weights) {
            ids = ivec4(0); weights = vec4(1,0,0,0);
            if (u_avfx_environment_blend.y <= 0.0) return;
            vec3 p = clamp((P+surfaceN*4.0-u_avfx_environment_mins.xyz)/u_avfx_environment_blend.y,
                           vec3(0.0),u_avfx_environment_maxs.xyz-vec3(1.0001));
            ivec3 cell = ivec3(floor(p));
            vec3 f = fract(p);
            vec3 n = abs(surfaceN);
            int axis = n.x >= n.y && n.x >= n.z ? 0 : (n.y >= n.z ? 1 : 2);
            int normalIndex = axis*2+(surfaceN[axis]<0.0 ? 1 : 0);
            /* Freudenthal tetrahedra share the same boundary interpolation.
             * Four fixed world vertices, not a nearest-cell winner or a
             * camera-dependent shortlist. Equal vertices are merged below. */
            int a = f.x >= f.y && f.x >= f.z ? 0 : (f.y >= f.z ? 1 : 2);
            int c = f.x < f.y && f.x < f.z ? 0 : (f.y < f.z ? 1 : 2);
            if (a == c) c = (a+2)%3;
            int b = 3-a-c;
            ivec3 ca = cell;
            ivec3 cb;
            ca[a]++; cb = ca; cb[b]++;
            ids = ivec4(cov_environment_grid_probe(cell,normalIndex),
                        cov_environment_grid_probe(ca,normalIndex),
                        cov_environment_grid_probe(cb,normalIndex),
                        cov_environment_grid_probe(cell+ivec3(1),normalIndex));
            weights = vec4(1.0-f[a],f[a]-f[b],f[b]-f[c],f[c]);
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < i; j++)
                    if (ids[i] == ids[j]) { weights[j] += weights[i]; weights[i] = 0.0; }
        }
        vec3 cov_environment_probe(int index, vec3 P, vec3 L, float mip) {
            vec4 origin = u_avfx_environment_probes[index*3];
            if (origin.w < 0.5) return vec3(0.0);
            vec4 mins = u_avfx_environment_probes[index*3+1];
            vec4 maxs = u_avfx_environment_probes[index*3+2];
            vec3 ray = cov_environment_ray(P,L,origin.xyz,mins.xyz,maxs.xyz);
            vec3 env = cov_environment_lookup(ray,mip,origin.w-1.0);
            if (mins.w > 0.5 && maxs.w < 1.0)
                env = mix(cov_environment_lookup(ray,mip,mins.w-1.0),env,
                          smoothstep(0.0,1.0,maxs.w));
            else if (mins.w < 0.5) env *= smoothstep(0.0,1.0,maxs.w);
            return env;
        }
        vec3 cov_environment_specular(vec3 P, vec3 N, vec3 V, vec3 T,
                                      vec3 F0, float rough, float anisotropy, float tier,
                                      vec3 surfaceN) {
            ivec4 probeIds;
            vec4 probeWeights;
            cov_environment_stencil(P,surfaceN,probeIds,probeWeights);
            T = T - N * dot(N,T);
            if (dot(T,T) < 0.0001)
                T = cross(N,abs(N.z)<0.9 ? vec3(0,0,1) : vec3(0,1,0));
            T = normalize(T);
            vec3 B = cross(N,T);
            float aspect = sqrt(1.0 - 0.8 * clamp(anisotropy, 0.0, 0.9));
            vec2 alpha = max(vec2(0.004), vec2(rough*rough / aspect, rough*rough * aspect));
            float nv = max(dot(N,V), 0.001);
            float lambdaV = cov_smith_lambda(V,N,T,B,alpha);
            int maxCount = tier < 0.5 ? 2 : (tier < 1.5 ? 4 : (tier < 2.5 ? 8 : 12));
            float count = mix(float(maxCount),2.0,
                smoothstep(384.0,1536.0+384.0*tier,distance(P,u_vieworg.xyz)));
            vec3 sum = vec3(0.0);
            /* Deterministic GGX-NDF importance samples. Ordinary capture mips
             * only suppress sample aliasing; they are NOT labelled GGX-prefiltered.
             * Roughness/anisotropy integration occurs here, in the material. */
            for (int i = 0; i < 12; i++) {
                float sampleWeight = clamp(count-float(i),0.0,1.0);
                if (sampleWeight <= 0.0) break;
                /* A nested deterministic sequence: LOD fades sample weights,
                 * never jumps the directions of all surviving samples. */
                float u = fract(0.25+float(i)*0.754877666);
                float phi = 6.2831853 * fract(float(i) * 0.618033989);
                float r = sqrt(u / max(1.0-u, 0.001));
                vec3 H = normalize(N + T * (alpha.x*r*cos(phi)) + B * (alpha.y*r*sin(phi)));
                float nh = max(dot(N,H), 0.001);
                /* Normalized vectors can still round above one. Keep the
                 * Fresnel pow base nonnegative; a NaN here spreads through
                 * the HDR/bloom chain as a flickering black square. */
                float vh = clamp(dot(V,H), 0.0, 1.0);
                vec3 L = 2.0 * vh * H - V;
                float nl = dot(N,L);
                if (nl <= 0.0 || vh <= 0.0) continue;
                float G = 1.0 / (1.0 + lambdaV + cov_smith_lambda(L,N,T,B,alpha));
                vec3 F = F0 + (vec3(1.0)-F0)*pow(1.0-vh,5.0);
                vec3 h = vec3(dot(T,H)/alpha.x, dot(B,H)/alpha.y, nh);
                float D = 1.0 / max(3.14159265*alpha.x*alpha.y*pow(dot(h,h),2.0), 0.000001);
                float pdf = max(D*nh/(4.0*vh), 0.000001);
                float texel = 12.5663706 / (6.0*u_avfx_environment_mins.w*u_avfx_environment_mins.w);
                float mip = 0.5*log2(max(1.0/(float(count)*pdf*texel), 1.0));
                vec3 env = vec3(0.0);
                for (int j = 0; j < 4; j++)
                    if (probeWeights[j] > 0.0)
                        env += probeWeights[j]*cov_environment_probe(probeIds[j],P,L,mip);
                sum += sampleWeight * env * F * (G*vh/(nv*nh));
            }
            return sum / count;
        }
        vec3 cov_metal_ramp(vec3 d, float w) {
            return smoothstep(-w, w, d);
        }
        /* Height + its two finite-difference neighbours share ONE uniform
         * profile branch tree. Three scalar calls clone that tree in ANGLE. */
        vec3 cov_metal_heights(float kind, vec3 qx, vec3 qy, float px) {
            vec3 x = fract(qx) - 0.5;
            vec3 y = fract(qy) - 0.5;
            float aa = max(px * 0.7, 0.02);
            if (kind < 11.5) {
                vec3 odd = mod(floor(qx) + floor(qy), 2.0);
                vec3 a = mix(x - y, x + y, odd) * 0.7071;
                vec3 b = mix(x + y, x - y, odd) * 0.7071;
                /* Lenticular pressed lug, not a painted rectangular dash.
                 * The tapered shoulder and bevel supply the reflected normal. */
                if (kind < 10.5) {
                    vec3 lens = 1.0 - (a * a) / 0.1444 - (b * b) / 0.0121;
                    return 2.0 * cov_metal_ramp(lens, max(aa * 10.0, 0.20)) - 1.0;
                }
                vec3 stripe = abs(fract(b * 4.0 + 0.5) - 0.5);
                return 2.0 * cov_metal_ramp(0.20 - stripe, max(aa * 4.0, 0.075))
                    * cov_metal_ramp(0.40 - abs(a), max(aa, 0.04)) - 1.0;
            }
            if (kind < 12.5 || (kind > 19.5 && kind < 20.5)) {
                vec3 h = cos(qx * 6.2831853);
                return kind < 12.5 ? h : clamp(h * 2.0, -1.0, 1.0);
            }
            if (kind < 13.5 || (kind > 18.5 && kind < 19.5)) {
                if (kind > 18.5)
                    x = fract(qx + 0.5 * mod(floor(qy), 2.0)) - 0.5;
                vec3 edge = max(abs(x), abs(y));
                vec3 bx = abs(x) - 0.34;
                vec3 by = abs(y) - 0.34;
                vec3 rivet = exp(-(bx * bx + by * by) / max(0.0018, px * px));
                return cov_metal_ramp(0.46 - edge, max(aa, 0.035)) * 1.3 - 1.0
                    + rivet * 0.70;
            }
            if (kind < 14.5)
                return 2.0 * cov_metal_ramp(sqrt(x*x + y*y) - 0.27, max(aa, 0.05)) - 1.0;
            if (kind < 15.5)
                return 2.0 * cov_metal_ramp(abs(x) + abs(y) - 0.37,
                                            max(aa, 0.055)) - 1.0;
            if (kind < 16.5) {
                /* Joined chevrons: physically different from checker bars. */
                vec3 chevron = abs(abs(x) - y - 0.12);
                return 2.0 * cov_metal_ramp(0.085 - chevron, max(aa, 0.04))
                    * cov_metal_ramp(0.44 - abs(x), max(aa, 0.04)) - 1.0;
            }
            if (kind < 17.5)
                return 1.0 - 4.0 * max(abs(x), abs(y));
            if (kind < 18.5) {
                float f16 = 1.0 - smoothstep(0.25, 0.65, px * 16.0);
                float f37 = 1.0 - smoothstep(0.25, 0.65, px * 37.0);
                return 0.20 * sin(qy * 6.2831853 * 16.0) * f16
                    + 0.08 * sin(qy * 6.2831853 * 37.0
                                  + sin(qx * 6.2831853)) * f37;
            }
            if (kind < 21.5) {
                vec3 slot = max(abs(x) - 0.23, 0.0);
                return 2.0 * cov_metal_ramp(sqrt(slot*slot + y*y) - 0.10, max(aa, 0.04)) - 1.0;
            }
            if (kind < 22.5)
                return 0.22 * sin(sqrt(x*x + y*y) * 6.2831853 * 28.0)
                    * (1.0 - smoothstep(0.25, 0.65, px * 28.0));
            return 1.0 - 2.0 * exp(-(x*x + y*y) * 16.0);
        }
        float cov_metal_height(float kind, vec2 q, float px) {
            return cov_metal_heights(kind, vec3(q.x), vec3(q.y), px).x;
        }
        float cov_metal_parallax_height(float kind, vec2 uv, vec2 dxu,
                                         vec2 dyu, float scale, float aspect,
                                         float gain, float micro_height) {
            vec2 freq = vec2(scale / max(aspect, 0.05), scale * max(aspect, 0.05));
            float px = max(length(dxu * freq), length(dyu * freq));
            float fade = 1.0 - smoothstep(0.25, 0.75, px);
            float h = cov_metal_height(kind, uv * freq, px) * fade;
            return clamp(0.5 + h * gain * 0.5 + (micro_height - 0.5) * 0.12,
                          0.0, 1.0);
        }
        vec3 cov_metal_geometry(float kind, vec2 uv, vec2 dxu, vec2 dyu,
                                float scale, float aspect, float gain) {
            vec2 freq = vec2(scale / max(aspect, 0.05), scale * max(aspect, 0.05));
            vec2 q = uv * freq;
            float px = max(length(dxu * freq), length(dyu * freq));
            float fade = 1.0 - smoothstep(0.25, 0.75, px);
            float e = max(px * 0.4, 0.004);
            vec3 h = cov_metal_heights(kind, vec3(q.x, q.x + e, q.x),
                                             vec3(q.y, q.y, q.y + e), px);
            vec2 slope = -(h.yz - h.xx) / e * freq * 0.035 * gain;
            return vec3(h.x, clamp(slope, vec2(-2.0), vec2(2.0))) * fade;
        }
        vec3 cov_metal_shade(int li, vec3 diffuse, vec3 N, vec3 V, vec3 T,
                             float support, float rough, float motif, vec3 P, vec3 surfaceN, float tier) {
            float oxide = clamp(u_avfx_surfmat_cov[li * 15 + 14].w
                                * (0.25 + 1.5 * support), 0.0, 1.0);
            float metal = u_avfx_surfmat_cov[li * 15 + 11].w * (1.0 - oxide);
            rough = clamp(rough + oxide * 0.35, 0.08, 1.0);
            vec3 pal = 0.5 * (u_avfx_surfmat_cov[li * 15 + 12].rgb
                              + u_avfx_surfmat_cov[li * 15 + 13].rgb);
            vec3 hue = clamp(pal / max(max(pal.r, pal.g), max(pal.b, 0.02)),
                              vec3(0.05), vec3(1.0));
            vec3 F0 = hue * u_avfx_surfmat_cov[li * 15 + 12].w;
            float nv = clamp(dot(N, V), 0.0, 1.0);
            vec3 F = F0 + (vec3(1.0) - F0) * pow(1.0 - nv, 5.0);
            float cavity = 1.0 - clamp(-motif, 0.0, 1.0)
                * u_avfx_surfmat_cov[li * 15 + 9].w * 0.50;
            float response = clamp(u_avfx_metal_controls[li].x,0.0,2.0);
            float anisotropy = clamp(u_avfx_metal_controls[li].y,0.0,2.0);
            float environmentWeight = 0.0;
            if (u_avfx_environment.w > 0.5 && response > 0.0) {
                float recipeAniso = clamp(abs(log2(max(u_avfx_surfmat_cov[li*15+10].z,0.05))) * 0.35, 0.0, 0.9);
                float aniso = mix(recipeAniso * min(anisotropy,1.0),0.9,max(anisotropy-1.0,0.0));
                environmentWeight = smoothstep(0.0,1.0,u_avfx_environment_blend.x);
                cov_reflected[li] = cov_environment_specular(P,N,V,T,clamp(F0,vec3(0.0),vec3(0.98)),
                                                            rough,aniso,tier,surfaceN)
                    * metal * u_avfx_surfmat_cov[li*15+13].w * cavity * response * environmentWeight;
                /* This radiance already contains scene illumination. The caller
                 * composites it AFTER diffuse lightmapping, exactly once. */
            }
            /* Bounded world-oriented environment approximation. The current
             * scene snapshot does not exist at opaque world draw time. Do NOT
             * sample stale/recursive SSR or start a new capture for metal. */
            vec3 R = reflect(-V, N);
            float env = 0.0;
            float strength = u_avfx_surfmat_cov[li * 15 + 13].w;
            if (strength > 0.0 && response > 0.0) {
                vec3 L = normalize(vec3(-0.45, -0.55, 0.70));
                float lobe = max(dot(R, L), 0.0);
                float recipeAni = abs(log2(max(u_avfx_surfmat_cov[li * 15 + 10].z, 0.05)));
                float ani = mix(recipeAni * min(anisotropy,1.0),0.9/0.35,max(anisotropy-1.0,0.0));
                float exponent = mix(2.0, 42.0, 1.0 - rough);
                float highlight = pow(lobe, exponent)
                    * exp(-abs(dot(R, T)) * ani * (1.0 - rough) * 3.0);
                env = (0.20 + 0.26 * (R.z * 0.5 + 0.5) + 0.55 * highlight) * strength;
            }
            /* Keep the current Q2 lightmap/dynamic-light response. Captured
             * radiance supplements this material; it must not erase its
             * current-frame lighting when an environment becomes available. */
            vec3 conductor = F * (0.28 + env * (1.0-environmentWeight)) * (1.0 - oxide * 0.20);
            return (diffuse * (1.0 - metal) + conductor * metal)
                * (0.86 + 0.14 * motif) * cavity;
        }
    )
}
