"""Compile and exercise actual classic/extended hit feedback, without audio."""
from pathlib import Path
import argparse,ctypes,json,re,subprocess
ROOT=Path(__file__).resolve().parents[1]

def function(text,name):
    start=re.search(r"(?:float|vec_t|void|weapon_sound_group_t|int|char\s*\*)\s*"+name+r"\([^)]*\)\s*\{",text).start()
    pos=text.index("{",start);depth=1;end=pos+1
    while depth:
        depth+=(text[end]=="{")-(text[end]=="}");end+=1
    return text[start:end]

def harness():
    header=(ROOT/'inc/client/sound/sound.h').read_text(encoding='utf-8')
    sound=(ROOT/'src/client/sound/main.c').read_text(encoding='utf-8')
    prod=(ROOT/'src/client/hitsound.c').read_text(encoding='utf-8')
    shared=(ROOT/'src/shared/shared.c').read_text(encoding='utf-8')
    enum=re.search(r'typedef enum \{.*?\} weapon_sound_group_t;',header,re.S)[0]
    return r'''
#include <assert.h>
#include <float.h>
#include "shared/shared.h"
'''+enum+'\n'.join(function(shared,n) for n in ['AngleVectors','VectorNormalize','Q_strncasecmp','Q_strcasecmp','Q_strcasestr'])+r'''
typedef entity_state_t centity_state_t;
typedef struct {centity_state_t current,prev;vec3_t mins,maxs;} centity_t;
static centity_t cl_entities[MAX_EDICTS];
static struct {int realtime,state;struct {bool seeking,playback;} demo;} cls;
static struct {
 struct {bool valid;int clientNum,number,numEntities,firstEntity;player_state_t ps;} frame;
 int maxclients;centity_state_t entityStates[4096];
 struct {int models;} csr;const char *configstrings[MAX_CONFIGSTRINGS];
} cl;
typedef struct {bool found;weapon_sound_group_t weapon;bool have_start;vec3_t start,forward;unsigned age_ms;float path_distance;} local_contact_source_t;
static bool CL_ResolveLocalContactSource(const vec3_t p,local_contact_source_t *out){(void)p;memset(out,0,sizeof(*out));return false;}
static bool R_AvfxContact_MonsterDeathFrames(const char *model,int *first,int *last){(void)model;*first=*last=0;return false;}
static cvar_t enabled,style,values[WSG_COUNT];static cvar_t *s_weapon_vol[WSG_COUNT];
static cvar_t accurate,timeout,server,*sv_running=&server;
#define ss_broadcast 4
#define Q_snprintf snprintf
static cvar_t *Cvar_Get(const char *n,const char *v,int f){
 if(!strcmp(n,"scr_fight_time")){assert(!strcmp(v,"3"));timeout.value=3;return &timeout;}
 assert(!strcmp(v,"0"));
 if(!strcmp(n,"scr_fight_accuracy"))return &accurate;
 (void)f;return !strcmp(n,"s_hitsound")?&enabled:&style;}
static int S_RegisterSound(const char *n){if(strstr(n,"marker.wav"))return 10;return 20+n[strlen(n)-5]-'1';}
static void RocketDiag_Log(const char *e,const char *f,...){(void)e;(void)f;}
static int listener_entnum=1,sounds,chosen;static weapon_sound_group_t chosen_group;
#define CVAR_Q2PROXCFG_GLOBAL 0
#define ca_active 6
#define PARSE_ENTITIES_MASK 4095
static void S_StartTaggedSound(const void *p,int ent,int ch,int handle,float v,float att,float ofs,weapon_sound_group_t group){
 assert(!p && ent==listener_entnum && ch==257 && v==1 && att==0 && ofs==0);sounds++;chosen=handle;chosen_group=group;
}
'''+prod[prod.index('#define HIT_CONTACTS'):]+function(sound,'S_GetWeaponGain')+function(sound,'S_ClassifyWeaponSound')+r'''
static vec3_t enemy={256,0,22},self={0,0,22},wall={500,0,22},railstart={8,-8,22},railend={1024,-8,22};
static void setup(void){
 memset(&cl,0,sizeof(cl));memset(cl_entities,0,sizeof(cl_entities));memset(&cls,0,sizeof(cls));
 CL_HitSound_Reset();enabled.integer=1;style.integer=0;sounds=chosen=0;
 cls.state=ca_active;cls.realtime=1000;cl.frame.valid=true;cl.maxclients=2;
 cl.frame.ps.viewoffset[2]=22;cl.frame.ps.stats[STAT_HEALTH]=100;cl.frame.number=1;
 cl.frame.numEntities=1;cl.entityStates[0].number=2;cl.entityStates[0].modelindex=255;
 VectorSet(cl.entityStates[0].origin,256,0,0);cl_entities[2].current=cl_entities[2].prev=cl.entityStates[0];
 VectorSet(cl_entities[2].mins,-16,-16,-24);VectorSet(cl_entities[2].maxs,16,16,32);
}
static void contact(const vec3_t pos){CL_HitSound_TempEntity(TE_BLOOD,pos,NULL,0);}
static void fire(int mz){CL_HitSound_MuzzleFlash(1,mz);}
static void pain(int entity,const vec3_t pos){CL_HitSound_ServerSound("*pain100_1.wav",entity,CHAN_VOICE,pos);}
static void expect(int n){CL_HitSound_EndServerMessage();assert(sounds==n);if(n)assert(chosen_group==WSG_HITSOUND);}
int main(void){
 CL_HitSound_Init();assert(enabled.integer==0);CL_HitSound_RegisterSounds();int checks=0;
 for(int i=0;i<WSG_COUNT;i++){values[i].value=50;s_weapon_vol[i]=&values[i];}
 // Accuracy counts volleys independently of sounds. Ignore other players,
 // double pellet contacts, old shots, spectators, recordings and broadcasts.
 char label[64];setup();enabled.integer=0;assert(!CL_FightEnabled());
 accurate.integer=1;accurate.changed(&accurate);
 CL_HitSound_BeginServerMessage();fire(MZ_SSHOTGUN);contact(enemy);contact(enemy);expect(0);
 assert(CL_FightResult(label,sizeof(label)) && !strcmp(label,"SSG  1/1  ~100%"));checks++;
 cls.realtime+=900;CL_HitSound_BeginServerMessage();fire(MZ_SSHOTGUN);expect(0);
 assert(CL_FightResult(label,sizeof(label)) && !strcmp(label,"SSG  1/2  ~50%"));checks++;
 cls.realtime+=300;CL_HitSound_BeginServerMessage();CL_HitSound_MuzzleFlash(2,MZ_RAILGUN);expect(0);
 assert(fight.shots==2 && fight.hits==1);checks++;
 cls.realtime+=400;CL_HitSound_BeginServerMessage();fire(MZ_RAILGUN);contact(enemy);expect(0);
 assert(CL_FightResult(label,sizeof(label)) && !strcmp(label,"RG  1/1  ~100%"));checks++;
 cls.realtime+=3001;assert(!CL_FightResult(label,sizeof(label)));checks++;
 for(int i=0;i<3;i++){
  setup();enabled.integer=0;cls.demo.playback=(i==0);server.integer=i==1?ss_broadcast:0;
  cl.frame.ps.stats[STAT_SPECTATOR]=(i==2);
  CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);contact(enemy);expect(0);
  assert(!CL_FightResult(label,sizeof(label)));checks++;
 }
 accurate.integer=0;accurate.changed(&accurate);
 const int instant[]={MZ_MACHINEGUN,MZ_CHAINGUN1,MZ_CHAINGUN2,MZ_CHAINGUN3,MZ_SHOTGUN,MZ_SSHOTGUN,MZ_RAILGUN};
 /* Exact first outgoing hit in PO's 2026-10-14-18.35 recording. Nonzero
  * coordinates expose vector macros that evaluate an indexed argument three
  * times: a side-effecting index scatters one hit into three broken records. */
 setup();cl.maxclients=32;cl.frame.clientNum=14;
 cl.frame.ps.pmove.origin[0]=-9;cl.frame.ps.pmove.origin[1]=-342;cl.frame.ps.pmove.origin[2]=-831;
 VectorSet(cl.frame.ps.viewoffset,0,0.25f,22.5f);VectorSet(cl.frame.ps.viewangles,8.93737793f,127.770996f,0);
 cl.entityStates[0].number=8;VectorSet(cl.entityStates[0].origin,-86.125f,83.375f,-103.875f);
 cl_entities[8]=cl_entities[2];cl_entities[8].current=cl_entities[8].prev=cl.entityStates[0];
 vec3_t real_contact={-79,67.25f,-119};CL_HitSound_BeginServerMessage();contact(real_contact);
 assert(hit.contacts==1 && VectorCompare(hit.contact[0].pos,real_contact));CL_HitSound_MuzzleFlash(15,MZ_CHAINGUN1);expect(1);checks++;
 setup();CL_HitSound_BeginServerMessage();CL_HitSound_TempEntity(TE_RAILTRAIL,real_contact,railend,0);
 assert(hit.rails==1 && VectorCompare(hit.rail[0].start,real_contact) && VectorCompare(hit.rail[0].end,railend));expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();CL_HitSound_TempEntity(TE_ROCKET_EXPLOSION,real_contact,NULL,0);
 assert(hit.explosions==1 && VectorCompare(hit.explosion[0].pos,real_contact));expect(0);checks++;
 for(int i=0;i<7;i++){setup();CL_HitSound_BeginServerMessage();contact(enemy);fire(instant[i]);assert(sounds==0);expect(1);checks++;}
 setup();CL_HitSound_BeginServerMessage();for(int i=0;i<20;i++){contact(enemy);CL_HitSound_TempEntity(TE_BULLET_SPARKS,enemy,NULL,0);}fire(MZ_SSHOTGUN);expect(1);checks++;
 setup();assert(CL_HitSound_BeginServerMessage());contact(enemy);assert(!CL_HitSound_BeginServerMessage());fire(MZ_MACHINEGUN);expect(1);checks++;
 setup();CL_HitSound_BeginServerMessage();contact(enemy);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();contact(self);fire(MZ_RAILGUN);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();CL_HitSound_TempEntity(TE_GUNSHOT,wall,NULL,0);fire(MZ_MACHINEGUN);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();CL_HitSound_TempEntity(TE_MOREBLOOD,enemy,NULL,0);fire(MZ_RAILGUN);expect(0);checks++;
 setup();cl.entityStates[0].frame=cl_entities[2].prev.frame=180;CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_RAILGUN);expect(0);checks++;
 setup();cl.entityStates[0].frame=180;CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_RAILGUN);expect(1);checks++;
 setup();CL_HitSound_BeginServerMessage();contact(wall);fire(MZ_MACHINEGUN);expect(0);checks++;
 setup();cl.frame.ps.viewangles[1]=90;CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_MACHINEGUN);expect(0);checks++;
 setup();cl.frame.ps.viewangles[1]=90;CL_HitSound_BeginServerMessage();contact(enemy);CL_HitSound_TempEntity(TE_RAILTRAIL,railstart,railend,0);expect(1);checks++;
 setup();railstart[1]=-200;CL_HitSound_BeginServerMessage();contact(enemy);CL_HitSound_TempEntity(TE_RAILTRAIL,railstart,railend,0);expect(0);railstart[1]=-8;checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);expect(0);cls.realtime+=200;CL_HitSound_BeginServerMessage();contact(enemy);expect(0);checks++;
 setup();cl.frame.ps.pmove.pm_type=PM_SPECTATOR;CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_MACHINEGUN);expect(0);checks++;
 setup();cl.frame.ps.stats[STAT_CHASE]=1;CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_MACHINEGUN);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_ROCKET);expect(0);cls.realtime+=400;CL_HitSound_BeginServerMessage();contact(enemy);CL_HitSound_TempEntity(TE_ROCKET_EXPLOSION,enemy,NULL,0);expect(1);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_ROCKET);expect(0);cls.realtime+=400;CL_HitSound_BeginServerMessage();CL_HitSound_TempEntity(TE_ROCKET_EXPLOSION,enemy,NULL,0);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_ROCKET);expect(0);cls.realtime+=400;CL_HitSound_BeginServerMessage();contact(self);CL_HitSound_TempEntity(TE_ROCKET_EXPLOSION,self,NULL,0);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);expect(0);CL_HitSound_Reset();CL_HitSound_BeginServerMessage();contact(enemy);expect(0);checks++;
 setup();cl.frame.numEntities=2;cl.entityStates[1]=cl.entityStates[0];cl.entityStates[1].number=3;cl.maxclients=3;
 cl_entities[3].current=cl_entities[3].prev=cl.entityStates[1];VectorSet(cl_entities[2].current.origin,0,0,0);
 CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_MACHINEGUN);CL_HitSound_MuzzleFlash(2,MZ_MACHINEGUN);expect(0);checks++;
 const int amounts[]={-32768,-1,0,1,24,25,26,49,50,51,74,75,76,32767};
 for(int e=0;e<2;e++)for(int seek=0;seek<2;seek++)for(int st=0;st<3;st++)for(int a=0;a<14;a++){
  setup();enabled.integer=e;cls.demo.seeking=seek;style.integer=st;CL_HitSound_BeginServerMessage();
  CL_HitSound_TempEntity(TE_DAMAGE_DEALT,NULL,NULL,amounts[a]);expect(amounts[a]>0 && e && !seek);
  if(sounds)assert(chosen==(st==1?20+min((amounts[a]-1)/25,3):10));checks++;
 }
 setup();style.integer=1;CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_MACHINEGUN);CL_HitSound_TempEntity(TE_DAMAGE_DEALT,NULL,NULL,70);expect(1);assert(chosen==22);checks++;
 setup();style.integer=1;CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_MACHINEGUN);expect(1);assert(chosen==10);checks++;
 setup();CL_HitSound_BeginServerMessage();contact(enemy);fire(MZ_MACHINEGUN);enabled.integer=0;expect(0);checks++;
 /* A received bolt hits after its owner turned and went behind cover. The
  * victim has left the snapshot, but the server supplies the pain position. */
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);
 cls.realtime+=256;cl.frame.numEntities=0;cl.frame.ps.viewangles[1]=90;
 CL_HitSound_BeginServerMessage();pain(2,enemy);expect(1);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_HYPERBLASTER);expect(0);
 cls.realtime+=256;cl.frame.numEntities=0;CL_HitSound_BeginServerMessage();pain(2,enemy);expect(1);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);cls.realtime+=256;
 CL_HitSound_BeginServerMessage();CL_HitSound_MuzzleFlash(2,MZ_MACHINEGUN);pain(2,enemy);expect(1);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);cls.realtime+=256;
 CL_HitSound_BeginServerMessage();CL_HitSound_MuzzleFlash(2,MZ_ROCKET);pain(2,enemy);
 CL_HitSound_TempEntity(TE_ROCKET_EXPLOSION,enemy,NULL,0);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);
 cls.realtime+=256;cl.frame.numEntities=0;CL_HitSound_BeginServerMessage();pain(2,NULL);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();pain(2,enemy);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);
 cls.realtime+=256;CL_HitSound_BeginServerMessage();pain(1,self);expect(0);checks++;
 /* A second plausible shooter makes the victim's cry ambiguous. */
 setup();cl.maxclients=3;VectorSet(cl_entities[3].current.origin,0,0,0);
 CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);cls.realtime+=256;
 CL_HitSound_BeginServerMessage();CL_HitSound_MuzzleFlash(3,MZ_MACHINEGUN);pain(2,enemy);expect(0);checks++;
 setup();cl.maxclients=3;VectorSet(cl_entities[3].current.origin,0,0,0);
 CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);CL_HitSound_MuzzleFlash(3,MZ_BLASTER);expect(0);
 cls.realtime+=256;CL_HitSound_BeginServerMessage();pain(2,enemy);expect(0);checks++;
 setup();cl.maxclients=3;VectorSet(cl_entities[3].current.origin,512,0,0);
 VectorSet(cl_entities[3].current.angles,0,0,0);
 CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);cls.realtime+=256;
 CL_HitSound_BeginServerMessage();CL_HitSound_MuzzleFlash(3,MZ_MACHINEGUN);pain(2,enemy);expect(1);checks++;
 /* Blood/voice in either order coalesce inside a message and across packets.
  * A fresh shot still gets its own feedback, including on the same frame. */
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);cls.realtime+=256;
 CL_HitSound_BeginServerMessage();pain(2,enemy);contact(enemy);expect(1);checks++;
 cls.realtime+=10;CL_HitSound_BeginServerMessage();pain(2,enemy);expect(1);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);cls.realtime+=256;
 CL_HitSound_BeginServerMessage();pain(2,enemy);expect(1);checks++;
 cls.realtime+=10;CL_HitSound_BeginServerMessage();contact(enemy);expect(1);checks++;
 cls.realtime+=10;CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);contact(enemy);expect(2);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);pain(2,enemy);expect(1);checks++;
 cls.realtime+=100;CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);contact(enemy);expect(2);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);pain(2,enemy);expect(1);
 CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);contact(enemy);expect(2);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);cls.realtime+=256;
 CL_HitSound_BeginServerMessage();contact(enemy);expect(1);cls.realtime+=160;
 CL_HitSound_BeginServerMessage();pain(2,enemy);expect(1);checks++;
 setup();cl_entities[3].current.modelindex=1;cl.configstrings[1]="models/monsters/soldier/tris.md2";
 CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);
 CL_HitSound_ServerSound("soldier/solpain1.wav",3,CHAN_VOICE,enemy);expect(1);checks++;
 const char *voices[]={"*pain25_2.wav","players/female/pain50_1.wav","players/male/pain75_2.wav",
                       "players/cyborg/pain100_2.wav","*death1.wav","*death4.wav"};
 for(int i=0;i<6;i++){setup();CL_HitSound_BeginServerMessage();
  CL_HitSound_ServerSound(voices[i],2,CHAN_VOICE,enemy);fire(MZ_MACHINEGUN);expect(1);checks++;}
 const char *nonpain[]={"player/burn1.wav","player/drown1.wav","*jump1.wav","*fall2.wav","misc/menu1.wav"};
 for(int i=0;i<5;i++){setup();CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);
  CL_HitSound_ServerSound(nonpain[i],2,CHAN_VOICE,enemy);expect(0);checks++;}
 setup();CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);
 CL_HitSound_ServerSound("*pain100_1.wav",2,CHAN_AUTO,enemy);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);pain(2,enemy);
 CL_HitSound_TempEntity(TE_DAMAGE_DEALT,NULL,NULL,70);expect(1);checks++;
 setup();enabled.integer=0;CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);pain(2,enemy);expect(0);checks++;
 setup();cls.demo.seeking=true;CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);pain(2,enemy);expect(0);checks++;
 setup();cl.frame.ps.pmove.pm_type=PM_SPECTATOR;CL_HitSound_BeginServerMessage();fire(MZ_MACHINEGUN);pain(2,enemy);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);cls.realtime+=1000;
 CL_HitSound_BeginServerMessage();pain(2,enemy);expect(0);checks++;
 setup();CL_HitSound_BeginServerMessage();fire(MZ_BLASTER);expect(0);CL_HitSound_Reset();cls.realtime+=256;
 CL_HitSound_BeginServerMessage();pain(2,enemy);expect(0);checks++;
 const float levels[]={-5,0,25,50,75,100,120};
 values[WSG_NONE].value=values[WSG_INTERFACE].value=values[WSG_RAILGUN].value=0;
 for(int i=0;i<7;i++){values[WSG_HITSOUND].value=levels[i];assert(S_GetWeaponGain(WSG_HITSOUND)==Q_clipf(levels[i],0,100)/50);checks++;}
 assert(S_ClassifyWeaponSound("weapons/marker.wav")==WSG_HITSOUND);
 assert(S_ClassifyWeaponSound("q2pro-x/hitsounds/hit-1.wav")==WSG_HITSOUND);
 assert(S_ClassifyWeaponSound("other/q2pro-x/hitsounds/hit.wav")!=WSG_HITSOUND);
 printf("PASS: %d production feedback/gain scenarios\n",checks);return 0;
}
'''
def main():
    ap=argparse.ArgumentParser();ap.add_argument('--out',type=Path,required=True);ap.add_argument('--cc',default='gcc');a=ap.parse_args()
    a.out.mkdir(parents=True,exist_ok=True)
    if hasattr(ctypes,'windll'):ctypes.windll.kernel32.SetErrorMode(0x8003)
    c=a.out/'hitsound.c';exe=a.out/'hitsound.exe';c.write_text(harness(),encoding='utf-8')
    subprocess.run([a.cc,'-std=c11','-O0','-ffunction-sections','-fdata-sections','-Wl,--gc-sections',
       '-DUSE_CLIENT=1','-DUSE_LITTLE_ENDIAN=1','-I',str(ROOT/'inc'),str(c),'-o',str(exe)],check=True)
    r=subprocess.run([str(exe)],capture_output=True,text=True)
    if r.returncode:raise RuntimeError(r.stdout+r.stderr)
    print(r.stdout.strip())
    for b in ['al.c','dma.c']:assert 'S_GetWeaponGain' in (ROOT/'src/client/sound'/b).read_text(encoding='utf-8')
    for menu in ['q2pro-x.menu','q2pro-x.menu2','q2pro-x-mp.menu2']:
        s=(ROOT/'src/client/ui'/menu).read_text(encoding='utf-8');assert s.count('begin q2prox_hitsound\n')==1
        assert 'pushmenu q2prox_hitsound' in s and 's_hitsound_volume 0 100 5' in s
        block=s.split('begin q2prox_hitsound\n')[1].split('\nend')[0]
        assert 'Q3' not in block and 'OSP' not in block and 'Requires server feedback' not in block
    meta=(ROOT/'src/client/q2prox_cvar_info_q2prox.c').read_text(encoding='utf-8').split('{ "s_hitsound",')[1].split('{ "s_interface_volume",')[0]
    assert 'Q3' not in meta and 'OSP' not in meta
    parse=(ROOT/'src/client/parse.c').read_text(encoding='utf-8')
    assert parse.count('CL_HitSound_BeginServerMessage();')==1 and parse.count('CL_HitSound_EndServerMessage();')==2
    sound_case=parse.split('case svc_sound:')[1].split('break;')[0]
    assert sound_case.index('CL_HitSound_ServerSound') < sound_case.index('snd_suppressed')
    (a.out/'result.json').write_text(json.dumps(dict(result='PASS',production_translation_unit=True,output=r.stdout.strip(),both_backends=True,profiles=3),indent=2))
if __name__=='__main__':main()
