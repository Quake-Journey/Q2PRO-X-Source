// Holiday scenery uses the menu's existing clock, atlas batcher and opacity controls.
#include "../client.h"
#include "ui.h"
#include "menu_holiday_lamps.h"

typedef struct {
    int w, h;
    float t, alpha, uspan, vspan;
    qhandle_t fx, cast;
    unsigned submitted;
} holiday_view_t;

static float cycle(float x) { return x - floorf(x); }

static float plate_x(const holiday_view_t *v,float u) { return .5f+(u-.5f)/v->uspan; }
static float plate_y(const holiday_view_t *v,float y) { return .5f+(y-.5f)/v->vspan; }

static const byte bulbs[][3] = {
    {255,74,65}, {255,186,69}, {112,255,140}, {84,201,255}, {226,121,255}, {255,234,166}
};
static const byte snow[] = {222,239,255}, gold[] = {255,210,122}, ice[] = {143,223,255};

// Positions are fractions of the viewport, sizes are fractions of viewport height.
static void flare(holiday_view_t *v, int cell, float x, float y, float width, float height,
                  const byte *rgb, float intensity)
{
    int alpha = Q_rint(Q_clipf(intensity*v->alpha,0,1)*255);
    if (!alpha) return;
    float w = width*v->h, h = height*v->h;
    float u = (cell%4)*.25f, tv = (cell/4)*.5f;
    R_SetColor(MakeColor(rgb[0],rgb[1],rgb[2],alpha));
    R_DrawStretchPicUV(x*v->w-w*.5f,y*v->h-h*.5f,w,h,u,tv,u+.25f,tv+.5f,v->fx);
    v->submitted++;
}

static void cast(holiday_view_t *v, int row, int rows, int frame, int columns,
                 float x, float feet, float width, float height, bool mirror)
{
    if (!v->cast) return;
    float u = (float)frame/columns, du=1.f/columns, tv=(float)row/rows;
    float w=width*v->h,h=height*v->h;
    R_SetColor(MakeColor(255,255,255,Q_rint(v->alpha*255)));
    R_DrawStretchPicUV(x*v->w-w*.5f,feet*v->h-h,w,h,
                       mirror ? u+du:u,tv,mirror ? u:u+du,tv+1.f/rows,v->cast);
    v->submitted++;
}

static void lights(holiday_view_t *v, menu_weather_t scene)
{
    const byte (*points)[2]=holiday_lamps[scene-SKY_YFOREST];
    for (int i=0;i<48;i++) {
        float x=plate_x(v,points[i][0]/255.f);
        float y=plate_y(v,points[i][1]/255.f);
        bool strand = scene==SKY_YFIR || scene==SKY_YARENA;
        float phase = v->t*(strand ? 1.65f : .76f) - (strand ? y*3.2f : i*.37f);
        float envelope=.5f+.5f*cosf(phase*3.4f);
        float gain=.20f+.77f*envelope*envelope;
        int color=(i/3+(int)(v->t*.65f))%q_countof(bulbs);
        const byte *rgb=strand ? bulbs[color] : scene==SKY_YICE ? ice : gold;
        float radius=.011f+.019f*envelope;
        flare(v,2,x,y,radius*2,radius*2,rgb,gain*.48f);
        flare(v,3,x,y,radius,radius,rgb,gain);
    }
}

static void flakes(holiday_view_t *v,int count,bool globe)
{
    for (int i=0;i<count;i++) {
        float z=cycle(i*.618034f+.18f);
        float x=cycle(i*.754878f+.17f+v->t*.014f*z+.019f*sinf(i+v->t*.73f));
        float y=cycle(i*.56984f+.13f+v->t*(.047f+.087f*z));
        float gain=.43f+.41f*z;
        if (globe) {
            // Spiral through a sphere, slowing and fading close to its glass rim.
            float a=i*2.39996f+v->t*(.38f+.21f*z);
            float r=sqrtf(fmaxf(0,1-(y*2-1)*(y*2-1)))*sqrtf(z);
            x=.5f+cosf(a)*r*.33f*v->h/v->w;
            y=.43f+(y-.5f)*.63f;
            gain*=.45f+.55f*r;
        }
        float size=.003f+.010f*z*z;
        flare(v,i%6==0 ? 5 : 0,x,y,size,size,snow,gain);
    }
}

// Screen-space fireworks. The point count is fixed and only the active bursts are drawn.
static void fireworks(holiday_view_t *v, int count)
{
    for (int b=0;b<count;b++) {
        float clock=v->t+.9f+b*1.63f;
        int launch=(int)(clock/4.7f);
        float t=fmodf(clock,4.7f);
        float x=.12f+.17f*cycle(.79f*b+.37f*launch+.03f);
        if ((b+launch)%2) x=1-x;
        float y=.16f+.18f*cycle(.43f*b+.67f*launch);
        const byte *rgb=bulbs[(launch+b*2)%q_countof(bulbs)];
        if (t<.84f) {
            for (int j=0;j<8;j++) {
                float p=Q_clipf(t/.84f-j*.022f,0,1);
                flare(v,7,x,.85f+(.85f-y)*(-p*(2-p)),.012f,.026f,gold,1-j*.10f);
            }
        } else if (t<2.8f) {
            float age=t-.84f, fade=1-age/1.96f;
            flare(v,2,x,y,.25f,.25f,rgb,expf(-age*8));
            for (int i=0;i<28;i++) {
                float a=i*2.39996f+b;
                float speed=.12f+.17f*cycle(i*.618034f);
                for (int j=0;j<5;j++) {
                    float time=fmaxf(0,age-.052f*j);
                    float radius=speed*(1-expf(-time*2.1f));
                    float px=x+cosf(a)*radius*v->h/v->w;
                    float py=y+sinf(a)*radius+.067f*time*time;
                    float size=(.016f+.018f*fade)*(1-.10f*j);
                    flare(v,7,px,py,size,size,rgb,sqrtf(fade)*(1-.16f*j));
                    if (!j && !(i%3))
                        flare(v,3,px,py,size*1.6f,size*1.6f,snow,fade);
                }
            }
        }
    }
}

static void steam(holiday_view_t *v,float x,float y,float width,float rise)
{
    for (int i=0;i<15;i++) {
        float age=cycle(i/15.f+v->t*.24f);
        float spread=width*(.28f+age);
        flare(v,2,x+age*.058f+.009f*sinf(age*7+v->t),y-age*rise,
              spread,spread*.72f,snow,.24f*sinf(age*M_PIf));
    }
}

static void forest(holiday_view_t *v)
{
    // Hold the neutral expression between gestures. The wink is the short third pose.
    static const byte greeting[] = {0,0,1,1,2,2,3,3,1,0,0,0};
    static const byte wink[] = {0,0,0,1,1,2,3,1,0,0,0,0};
    float t=v->t;
    cast(v,0,4,greeting[(int)(t*3.2f)%12],4,.243f,.84f+.002f*sinf(t*2),.59f,.59f,false);
    cast(v,1,4,wink[(int)(t*4.2f)%12],4,.763f,.86f+.002f*cosf(t*2),.66f,.66f,false);
    float path=cycle(.20f+t*.091f);
    cast(v,2,4,(int)(t*10)%4,4,path*1.22f-.11f,.88f-.038f*fabsf(sinf(t*5)),.16f,.16f,false);
    path=cycle(.28f+t*.064f);
    cast(v,3,4,(int)(t*9)%4,4,1.14f-path*1.28f,.96f-.017f*fabsf(sinf(t*6)),.23f,.23f,true);
    for (int i=0;i<15;i++) {
        float p=cycle(t*.26f+i/15.f);
        flare(v,3,.75f+.083f*sinf(p*8+i),.64f-.42f*p,.014f,.014f,ice,sinf(p*M_PIf));
    }
}

unsigned UI_DrawHolidayScene(menu_weather_t scene,int w,int h,float seconds,float opacity,
                             qhandle_t fx,qhandle_t actors)
{
    holiday_view_t v={.w=w,.h=h,.t=seconds,.alpha=opacity,.fx=fx,.cast=actors,
                      .uspan=fminf(1,w/(h*(5376.f/2250.f)))*.989f,
                      .vspan=fminf(1,(5376.f/2250.f)*h/w)*.989f};
    float t=seconds;
    lights(&v,scene);
    switch (scene) {
    case SKY_YFOREST:
        forest(&v);
        flakes(&v,42,false);
        break;
    case SKY_YTOWN: {
        static const byte toast[] = {0,0,1,2,2,3,3,1};
        cast(&v,0,1,toast[(int)(t*2.5f)%8],4,.76f,.93f,.52f,.52f,false);
        for (int i=0;i<12;i++) {
            float p=cycle(i/6.f+t*.57f);
            float x=(i<6 ? .257f:.305f)+.005f*sinf(i+p*5);
            flare(&v,0,plate_x(&v,x),plate_y(&v,.566f-p*.075f),.0025f,.003f,gold,sinf(p*M_PIf));
        }
        for (int i=0;i<30;i++) {
            float y=cycle(i*.53f+t*(.12f+.07f*cycle(i*.73f)));
            float x=cycle(i*.618034f+.026f*sinf(i+t*2));
            flare(&v,7,x,y,.007f+.009f*fabsf(cosf(t*4+i)),.009f,bulbs[i%6],.84f);
        }
        break;
    }
    case SKY_YFIR: fireworks(&v,3); flakes(&v,18,false); break;
    case SKY_YARENA:
        for (int i=0;i<36;i++) {
            float p=cycle(i/36.f+t*.38f);
            float a=p*12+t*1.1f;
            flare(&v,7,plate_x(&v,.126f+.050f*cosf(a)),plate_y(&v,.70f-.41f*p),.009f,.014f,ice,sinf(M_PIf*p));
        }
        flakes(&v,38,false);
        break;
    case SKY_YTRAIN: steam(&v,plate_x(&v,.825f),plate_y(&v,.235f),.16f,.24f); flakes(&v,30,false); break;
    case SKY_YWORK: {
        float route=cycle(.22f+t*.079f);
        cast(&v,0,1,0,1,route*1.42f-.21f,.90f,.40f,.40f,false);
        break;
    }
    case SKY_YRINK:
        for (int i=0;i<3;i++) {
            float p=cycle(.23f+.31f*i+t*(.057f+.008f*i));
            float x=(i==1 ? 1-p:p)*1.28f-.14f;
            float size=.24f+.052f*i;
            cast(&v,0,1,(int)(t*3.8f+i)%4,4,x,.73f+.08f*i+.024f*sinf(p*9),size,size,i==1);
        }
        flakes(&v,22,false);
        break;
    case SKY_YSLEIGH: {
        float p=cycle(.20f+t*.053f);
        cast(&v,0,1,0,1,p*1.52f-.26f,.37f+.075f*cosf(p*7),.64f,.64f,false);
        for (int i=0;i<24;i++) {
            float age=cycle(i/24.f+t*.35f);
            flare(&v,3,p*1.52f-.26f-(.19f+age*.25f)*h/w,
                  .32f+.075f*cosf(p*7)+age*.065f,.009f,.009f,gold,1-age);
        }
        break;
    }
    case SKY_YGLASS: flakes(&v,84,true); break;
    case SKY_YHARBOR:
        for (int i=0;i<24;i++) {
            float x=cycle(i*.618034f+.016f*sinf(t+i));
            float y=.69f+.27f*cycle(i*.4142f);
            flare(&v,2,x,y,.045f+.027f*sinf(t+y*14),.008f,bulbs[i%6],.47f);
        }
        break;
    case SKY_YGINGER: steam(&v,plate_x(&v,.86f),plate_y(&v,.17f),.10f,.20f); flakes(&v,28,false); break;
    case SKY_YBELL: fireworks(&v,2); break;
    case SKY_YLAMP:
        for (int i=0;i<14;i++) {
            float p=cycle(i*.618034f+t*.045f);
            float x=cycle(i*.754878f+.05f*sinf(t*.43f+i)+.04f*p);
            float size=.033f+.069f*cycle(i*.38f);
            cast(&v,0,1,0,1,x,1.10f-p*1.26f,size,size,false);
        }
        break;
    case SKY_YICE:
        for (int i=0;i<27;i++) {
            float p=cycle(i*.57f+t*.18f);
            float x=cycle(i*.7548f+.018f*sinf(i+p*9));
            float size=.017f+.012f*sinf(p*M_PIf);
            flare(&v,3,x,1-p,size,size*(1.4f+.5f*sinf(t+i)),ice,sinf(p*M_PIf));
        }
        break;
    case SKY_YLETTERS:
        for (int i=0;i<8;i++) {
            float p=cycle(i*.618f+t*.12f);
            float x=-.09f+.94f*p;
            float y=.47f+.12f*sinf(p*9+i)*(1-p)+.17f*p;
            float size=(.10f+.037f*sinf(t+i))*(1-p*.71f);
            cast(&v,0,1,0,1,x,y,size,size*(.65f+.35f*fabsf(cosf(p*10+i))),false);
        }
        flakes(&v,22,false);
        break;
    default: break;
    }
    return v.submitted;
}
