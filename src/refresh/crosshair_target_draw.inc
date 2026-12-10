// Coverage for targeting uses the same sprite alpha or procedural strokes as the HUD.
void GL_UploadInverseReticle(GLuint texture, const byte *rgba, int width, int height, byte *weights, bool bitmap)
{
    if (weights) {
        for (int j=0; j<CH_WEIGHT_GRID; j++)
            for (int i=0; i<CH_WEIGHT_GRID; i++) {
                int sum = 0;
                for (int y=0; y<8; y++)
                    for (int x=0; x<8; x++) {
                        int sx = (2*(8*i+x)+1)*width/(16*CH_WEIGHT_GRID);
                        int sy = (2*(8*j+y)+1)*height/(16*CH_WEIGHT_GRID);
                        sum += rgba[(sy*width+sx)*4+3];
                    }
                weights[j*CH_WEIGHT_GRID+i] = (sum+32)/64;
            }
    }
    int w = min(width, gl_config.max_texture_size), h = min(height, gl_config.max_texture_size);
    if (!(gl_config.caps & QGL_CAP_TEXTURE_NON_POWER_OF_TWO)) {
        w=min((int)Q_npot32(w),gl_config.max_texture_size);
        h=min((int)Q_npot32(h),gl_config.max_texture_size);
    }
    uint32_t *pixels = Z_Malloc(sizeof(*pixels)*w*h);
    for (int y=0; y<h; y++)
        for (int x=0; x<w; x++) {
            const byte *p = rgba+4*((size_t)((int64_t)y*height/h)*width+(int64_t)x*width/w);
            int alpha = p[3];
            // Bitmap ink takes the inverse hue irrespective of the artist's original RGB.
            // For a designer reticle the stored grayscale separates ink from the black outline.
            int ink = bitmap ? alpha : (p[0]*alpha+127)/255;
            pixels[y*w+x] = MakeColor(ink,ink,ink,alpha);
        }
    GL_ForceTexture(TMU_TEXTURE, texture);
    qglTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    Z_Free(pixels);
    qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    if (gl_config.caps & QGL_CAP_TEXTURE_CLAMP_TO_EDGE) {
        qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    }
}

void R_CrosshairWeights(const crosshair_design_t *d, qhandle_t pic, byte weights[CH_WEIGHT_GRID*CH_WEIGHT_GRID])
{
    if (!d) {
        const image_t *image = IMG_ForHandle(pic);
        if (image->crosshair) memcpy(weights,image->crosshair->weights,CH_WEIGHT_GRID*CH_WEIGHT_GRID);
        else memset(weights,0,CH_WEIGHT_GRID*CH_WEIGHT_GRID);
        return;
    }
    int extent = 2*CH_DesignReach(d)+3;
    float step = extent/(8.f*CH_WEIGHT_GRID);
    for (int j=0; j<CH_WEIGHT_GRID; j++)
        for (int i=0; i<CH_WEIGHT_GRID; i++) {
            float sum = 0;
            for (int sy=0; sy<8; sy++)
                for (int sx=0; sx<8; sx++) {
                    float x=(i*8+sx+.5f)*step-extent*.5f, y=(j*8+sy+.5f)*step-extent*.5f;
                    float r=sqrtf(x*x+y*y), dist=reticle_stroke_distance(d,x,y,r)-d->outline;
                    float weight=Q_clipf(.5f-dist/step,0,min(1.f,(d->thickness+2*d->outline)/step));
                    if (d->dot) weight=max(weight,Q_clipf(.5f-(r-d->dot*.5f-d->outline)/step,0,1));
                    sum+=weight;
                }
            weights[j*CH_WEIGHT_GRID+i]=(byte)Q_rint(sum*(255.f/64));
        }
}

// The original sprite and its premultiplied inverse use exactly the same UVs.
// Adjacent pixels with the same visible surface share one strip.
static void draw_masked_crosshair(float x, float y, float w, float h, GLuint normal, GLuint inverse, uint32_t color)
{
    const crosshair_mask_t *m=active_crosshair_mask;
    float x0=m->left*draw.scale, y0=m->top*draw.scale;
    float dx=m->w*draw.scale/m->width, dy=m->h*draw.scale/m->height;
    if (w<=0 || h<=0) return;
    GL_Flush2D();
    color_t tint={.u32=color};
    byte a=tint.u8[3];
    for (int invert=0; invert<=1; invert++) {
        for (int row=0; row<m->height; row++) {
            float top=max(y,y0+row*dy), bottom=min(y+h,y0+(row+1)*dy);
            if (top>=bottom) continue;
            const byte *mask=m->enemy+row*m->width;
            for (int i=0; i<m->width;) {
                int start=i++;
                while (i<m->width && mask[i]==mask[start]) i++;
                if (mask[start]!=invert) continue;
                float l=max(x,x0+start*dx), r=min(x+w,x0+i*dx);
                if (r<=l) continue;
                if (invert && (tess.numverts+4>TESS_MAX_VERTICES || tess.numindices+6>TESS_MAX_INDICES))
                    GL_FlushInverse2D();
                GL_StretchPic_(l,top,r-l,bottom-top,(l-x)/w,(top-y)/h,(r-x)/w,(bottom-y)/h,
                    invert ? MakeColor(a,a,a,a) : color,invert ? inverse : normal,IF_TRANSPARENT);
            }
        }
        if (invert) GL_FlushInverse2D(); else GL_Flush2D();
    }
}
