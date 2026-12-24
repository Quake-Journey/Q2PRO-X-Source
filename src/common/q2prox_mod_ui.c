#include "common/q2prox_mod_ui.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdio.h>

/* A bounded lexer preserves the selected 0x0d byte INSIDE quotes. */
static bool token(const char **p, char *out, size_t cap)
{
    const unsigned char *s=(const unsigned char *)*p;
    while (*s && *s <= 32) s++;
    bool quote=*s=='"';
    if (quote) s++;
    size_t n=0;
    while (*s && (quote ? *s!='"' : *s>32)) {
        if (n+1>=cap) return false;
        out[n++]=*s++;
    }
    if (quote && *s!='"') return false;
    if (quote) s++;
    out[n]=0; *p=(const char *)s;
    return true;
}
static bool number(const char **p, int *out)
{
    char t[24], *end;
    if (!token(p,t,sizeof(t)) || !t[0]) return false;
    long v=strtol(t,&end,10);
    if (*end || v < -4096 || v > 4096) return false;
    *out=(int)v; return true;
}
static uint32_t hash_byte(uint32_t h, unsigned char b) { return (h ^ b)*16777619u; }

static void score_trim(char *s)
{
    size_t start=0,n=strlen(s);
    while(start<n && s[start]==' ') start++;
    while(n>start && s[n-1]==' ') n--;
    memmove(s,s+start,n-start);s[n-start]=0;
}
static bool score_values(modui_score_row_t *r,int columns)
{
    char left[MODUI_TEXT];strcpy(left,r->text);
    for(int i=columns-1;i>0;i--) {
        score_trim(left);
        char *p=strrchr(left,' ');
        if(!p || !p[1]) return false;
        const char *v=p+1;
        for(const char *c=v;*c;c++) if(!strchr("0123456789-+:%",*c)) return false;
        strcpy(r->cells[i],v);*p=0;
    }
    score_trim(left);
    if(!*left) return false;
    strcpy(r->cells[0],left);r->columns=columns;return true;
}
static bool score_integer(const char *s)
{
    if(*s=='-' || *s=='+') s++;
    if(!*s) return false;
    for(;*s;s++) if(*s<'0' || *s>'9') return false;
    return true;
}
static bool score_date(const char *s)
{
    if(!strcmp(s,"???")) return true; /* server localtime/strftime failure */
    if(strlen(s)!=10) return false;
    for(int i=0;i<10;i++) {
        if(i==4 || i==7) {if(s[i]!='-') return false;}
        else if(s[i]<'0' || s[i]>'9') return false;
    }
    return true;
}
static bool warmup_row(modui_score_row_t *r,const char *raw)
{
    /* The server reserves fifteen bytes for the name even when the ready
     * status is empty. Trimming before splitting destroys that boundary. */
    char left[MODUI_TEXT];strcpy(left,raw);
    size_t n=strlen(left);while(n && left[n-1]==' ') left[--n]=0;
    char *ping=strrchr(left,' ');
    if(!ping || ping-left<15 || !score_integer(ping+1)) return false;
    strcpy(r->cells[2],ping+1);*ping=0;
    strcpy(r->cells[1],left+15);left[15]=0;
    score_trim(left);score_trim(r->cells[1]);
    if(!*left || (*r->cells[1] && strcmp(r->cells[1],"[READY]") && strcmp(r->cells[1],"READY"))) return false;
    strcpy(r->cells[0],left);r->columns=3;return true;
}
static bool tdm_spectator(modui_score_row_t *r)
{
    /* Server format: name:ping[->target]. Names are opaque; an ambiguous
     * extension stays a complete text row instead of guessing its fields. */
    const char *split=NULL,*end=NULL;
    for(const char *p=r->text;*p;p++) if(*p==':' && p!=r->text) {
        const char *e=p+1;while(*e>='0' && *e<='9') e++;
        if(e==p+1 || (*e && strncmp(e,"->",2))) continue;
        if(split) return false;
        split=p;end=e;
    }
    if(!split || (*end && !end[2])) return false;
    size_t len=split-r->text;memcpy(r->cells[0],r->text,len);r->cells[0][len]=0;
    len=end-split-1;memcpy(r->cells[2],split+1,len);r->cells[2][len]=0;
    strcpy(r->cells[1],end);r->columns=3;r->spectator=true;return true;
}
static bool highscore_rows(modui_score_t *out)
{
    /* OpenFFA HighScoresMessage: %c%2d %-15.15s %4d %-10s.
     * Read date/FPH from the right and rank from the left; never split a
     * multi-word nickname into columns. Unknown variants fall back intact. */
    if(out->count<2 || out->rows[0].footer || out->rows[1].footer) return false;
    for(int i=0;i<out->count;i++) score_trim(out->rows[i].text);
    if(strncmp(out->rows[0].text,"High Scores for ",16) || !out->rows[0].text[16] ||
       strcmp(out->rows[1].text,"# Name             FPH Date")) return false;
    strcpy(out->map,out->rows[0].text+16);out->rows[0].skip=true;
    out->rows[1].header=true;out->rows[1].columns=4;
    for(int i=2;i<out->count;i++) {
        modui_score_row_t *r=&out->rows[i];
        if(r->footer) continue;
        char left[MODUI_TEXT];strcpy(left,r->text);
        for(int c=3;c>=2;c--) {
            score_trim(left);char *value=strrchr(left,' ');
            if(!value || !value[1]) return false;
            if(c==3 ? !score_date(value+1) : !score_integer(value+1)) return false;
            strcpy(r->cells[c],value+1);*value=0;
        }
        score_trim(left);char *rank=left;bool record=*rank=='*';
        if(record) {rank++;while(*rank==' ') rank++;}
        char *end=rank;while(*end>='0' && *end<='9') end++;
        if(end==rank || *end!=' ') return false;
        *end++=0;score_trim(end);if(!*end) return false;
        if(strlen(rank)+(record?1u:0u)>=sizeof(r->cells[0])) return false;
        r->cells[0][0]=0;if(record) strcpy(r->cells[0],"*");strcat(r->cells[0],rank);
        strcpy(r->cells[1],end);r->columns=4;
    }
    out->highscores=true;return true;
}
bool ModUI_DecodeScore(const char *layout,modui_score_t *out)
{
    /* Write into caller-owned scratch: the renderer commits only on success. */
    if(!layout || strlen(layout)>65536) return false;
    memset(out,0,sizeof(*out));
    int x=0,y=0;bool footer=false;
    const char *p=layout;char op[MODUI_TEXT];
    while(*p) {
        if(!token(&p,op,sizeof(op))) return false;
        if(!*op) break;
        if(!strcmp(op,"xv") || !strcmp(op,"xl") || !strcmp(op,"xr")) {
            if(!number(&p,&x)) return false;
        } else if(!strcmp(op,"yv") || !strcmp(op,"yt") || !strcmp(op,"yb")) {
            footer=!strcmp(op,"yb");if(!number(&p,&y)) return false;
        } else if(!strcmp(op,"string") || !strcmp(op,"string2") || !strcmp(op,"cstring") || !strcmp(op,"cstring2")) {
            if(out->count==MODUI_ROWS) return false;
            modui_score_row_t *r=&out->rows[out->count++];r->x=x;r->y=y;r->footer=footer;
            if(!token(&p,r->text,sizeof(r->text))) return false;
        } else return false; /* conditional, image, colour or unknown extension */
    }
    /* TDM emits the two team headers before emitting their players. */
    for(int i=1;i<out->count;i++) {
        modui_score_row_t r=out->rows[i];int j=i;
        while(j && (out->rows[j-1].footer>r.footer || (out->rows[j-1].footer==r.footer &&
            (out->rows[j-1].y>r.y || (out->rows[j-1].y==r.y && out->rows[j-1].x>r.x))))) {
            out->rows[j]=out->rows[j-1];j--;
        }
        out->rows[j]=r;
    }
    if(out->count && !strncmp(out->rows[0].text,"High Scores for ",16))
        return highscore_rows(out);
    bool recognized=false,tdm_observers=false;int columns=0;
    for(int i=0;i<out->count;i++) {
        modui_score_row_t *r=&out->rows[i];char raw[MODUI_TEXT];strcpy(raw,r->text);score_trim(r->text);
        if(r->footer || !*r->text) {r->skip=!*r->text;continue;}
        if(recognized && (columns==2 || columns==3 || columns==5) && !strcmp(r->text,"Spectators")) {
            tdm_observers=true;r->skip=true;continue;
        }
        if(tdm_observers) {tdm_spectator(r);continue;}
        if(!strcmp(r->text,"Team          Frags") || !strcmp(r->text,"Player           Frags")) columns=2;
        else if(!strcmp(r->text,"Name            Frags Dths Net Ping")) columns=5;
        else if(!strcmp(r->text,"Player          Frg Dth Eff% FPH Time Ping")) columns=7;
        else if(!strcmp(r->text,"Name") && i+1<out->count && out->rows[i+1].y==r->y && !strcmp(out->rows[i+1].text,"Ping")) {
            columns=3;out->rows[i+1].skip=true;
        } else {
            if(r->skip) continue;
            if(columns==3) {
                warmup_row(r,raw);
            } else if(columns) {
                /* OpenFFA spectators have name/status/minutes/ping, not the
                 * six player statistics above them. Keep them a separate group. */
                if(columns==7 && strlen(r->text)>16 &&
                    (!strncmp(r->text+16,"(observing)",11) || !strncmp(r->text+16,"(-> ",4)) && score_values(r,3)) {
                    char first[MODUI_TEXT];strcpy(first,r->cells[0]);
                    strcpy(r->cells[3],r->cells[2]);strcpy(r->cells[2],r->cells[1]);
                    strcpy(r->cells[1],first+16);first[15]=0;score_trim(first);score_trim(r->cells[1]);
                    strcpy(r->cells[0],first);r->columns=4;r->spectator=true;continue;
                }
                size_t length=strlen(r->text);
                bool ready=columns==7 && length>6 && r->text[length-6]==' ';
                for(int k=0;ready && k<5;k++) ready=((unsigned char)r->text[length-5+k]&127)==(unsigned char)"READY"[k];
                if(ready) {
                    char suffix[7];memcpy(suffix,r->text+length-6,7);r->text[length-6]=0;
                    if(score_values(r,columns) && strlen(r->cells[0])+6<sizeof(r->cells[0])) strcat(r->cells[0],suffix);
                    memcpy(r->text+length-6,suffix,7);
                } else score_values(r,columns);
            }
            continue;
        }
        r->header=true;r->columns=columns;recognized=true;
    }
    for(int i=0;i<out->count;i++) {
        modui_score_row_t *r=&out->rows[i];
        if(r->skip && !strcmp(r->text,"Spectators") && (i+1==out->count || !out->rows[i+1].spectator)) r->skip=false;
    }
    for(int i=0;i<out->count;i++) if(out->rows[i].header && out->rows[i].columns==7) {
        bool players=false;
        for(int j=i+1;j<out->count && !out->rows[j].header;j++)
            if(!out->rows[j].footer && out->rows[j].columns==7) players=true;
        if(!players) out->rows[i].skip=true;
    }
    return recognized;
}
bool ModUI_Decode(const char *layout, modui_snapshot_t *out)
{
    modui_snapshot_t s={.selected=-1};
    int x=0,y=0;
    bool background=false;
    const char *p=layout;
    char op[MODUI_TEXT];
    if (!p || strlen(p)>65536) return false;
    while (*p) {
        if (!token(&p,op,sizeof(op))) return false;
        if (!op[0]) break;
        if (!strcmp(op,"xv")) { if (!number(&p,&x)) return false; }
        else if (!strcmp(op,"yv")) { if (!number(&p,&y)) return false; }
        else if (!strcmp(op,"picn")) {
            if (!token(&p,op,sizeof(op)) || strcmp(op,"inventory") || background || x!=32 || y!=8 || s.count) return false;
            background=true;
        } else if (!strcmp(op,"string") || !strcmp(op,"string2")) {
            if (!background || s.count==MODUI_ROWS) return false;
            modui_row_t *r=&s.rows[s.count];
            r->alternate=!strcmp(op,"string2"); r->x=x; r->y=y;
            if (!token(&p,r->text,sizeof(r->text))) return false;
            if ((unsigned char)r->text[0]==13) {
                if (s.selected!=-1) return false;
                s.selected=s.count;
                memmove(r->text,r->text+1,strlen(r->text));
                r->x+=8; /* PMenu shifts the cursor row one cell to the left. */
            }
            if (s.count && y <= s.rows[s.count-1].y) return false;
            s.count++;
        } else return false;
    }
    if (!background || !s.count || s.selected<0) return false;
    uint32_t h=2166136261u;
    for (int i=0;i<s.count;i++) {
        /* Color and cursor x change during navigation; contents/row positions
         * identify the page. Including labels cancels stale bot/vote targets. */
        h=hash_byte(h,(unsigned char)s.rows[i].y);
        h=hash_byte(h,(unsigned char)(s.rows[i].y>>8));
        const unsigned char *t=(const unsigned char *)s.rows[i].text;
        do { h=hash_byte(h,*t); } while (*t++);
    }
    s.identity=h; *out=s; return true;
}
void ModUI_Cancel(modui_navigation_t *n) { memset(n,0,sizeof(*n)); }
static modui_action_t advance(modui_navigation_t *n, const modui_snapshot_t *s, uint32_t now)
{
    if (s->selected==n->target) { n->pending=false; return MODUI_USE; }
    uint64_t bit=UINT64_C(1)<<s->selected;
    if (n->visited & bit) { ModUI_Cancel(n); return MODUI_CANCEL; }
    n->visited|=bit; n->last=s->selected; n->deadline=now+2000;
    return MODUI_NEXT;
}
modui_action_t ModUI_Select(modui_navigation_t *n, const modui_snapshot_t *s, int target, uint32_t now)
{
    if (n->pending || target<0 || target>=s->count) return MODUI_IDLE;
    *n=(modui_navigation_t){.pending=true,.target=target,.identity=s->identity};
    return advance(n,s,now);
}
modui_action_t ModUI_Confirm(modui_navigation_t *n, const modui_snapshot_t *s, uint32_t now)
{
    if (!n->pending) return MODUI_IDLE;
    if (!s || s->identity!=n->identity || (int32_t)(now-n->deadline)>=0) {
        ModUI_Cancel(n); return MODUI_CANCEL;
    }
    if (s->selected==n->last) return MODUI_IDLE; /* duplicate is not progress */
    return advance(n,s,now);
}

static unsigned utf8(const unsigned char **p)
{
    const unsigned char *s=*p;
    unsigned cp=*s++;
    if(cp<128) { *p=s; return cp; }
    int n=cp>=0xc2 && cp<=0xdf?1:cp>=0xe0 && cp<=0xef?2:cp>=0xf0 && cp<=0xf4?3:-1;
    if(n<0) return 0;
    unsigned minimum=n==1?0x80:n==2?0x800:0x10000;
    cp&=(1u<<(6-n))-1;
    while(n--) { if((*s&0xc0)!=0x80) return 0; cp=(cp<<6)|(*s++&63); }
    if(cp<minimum || cp>0x10ffff || (cp>=0xd800 && cp<=0xdfff)) return 0;
    *p=s; return cp;
}
int ModUI_TextGlyphs(const char *text,bool byte_exact,modui_glyph_t *out,int cap)
{
    const unsigned char *s=(const unsigned char *)text,*p=s;
    bool unicode=!byte_exact, multi=false;
    if(unicode) while(*p) { const unsigned char *prev=p; if(!utf8(&p)) { unicode=false; break; } if(p-prev>1) multi=true; }
    unicode=unicode && multi;
    int n=0;
    while(*s && n<cap) {
        if(unicode) {
            unsigned cp=utf8(&s),b='?';
            if(cp<128) b=cp;
            else if(cp>=0x410 && cp<=0x44f) b=192+cp-0x410;
            else if(cp==0x401) b=168;
            else if(cp==0x451) b=184;
            out[n++]=(modui_glyph_t){(unsigned char)b,b>=32 && b!=127,false};
        } else {
            unsigned b=*s++,c=b&127;
            bool letter=c>=32 && c<127;
            out[n++]=(modui_glyph_t){(unsigned char)(letter?c:b),letter,letter && (b&128)};
        }
    }
    return n;
}

// Beta 19 PMenu identifiers are plain server text. Localize only the
// recognized pages and keep server-assigned profile names opaque.
static bool team_panel(const char *title)
{
    return !strcmp(title,"TDM | Team A") || !strcmp(title,"TDM | Team B");
}

bool ModUI_TeamPicker(const char *title)
{
    return !strcmp(title,"TDM | Opponent 1") || !strcmp(title,"TDM | Opponent 2") ||
           !strcmp(title,"TDM | Teammate");
}

static const char *team_role_value(const char *text, int slot)
{
    static const char *const roles[]={"Opponent 1","Opponent 2","Teammate"};
    if(slot<2 || slot>4) return NULL;
    size_t n=strlen(roles[slot-2]);
    if(strncmp(text,roles[slot-2],n) || text[n]!=' ') return NULL;
    text+=n;
    while(*text==' ') text++;
    return text;
}

bool ModUI_RowActionHint(const modui_snapshot_t *s,int row)
{
    if(row<0 || row>=s->count) return false;
    if(row==s->selected) return true;
    const char *title=s->rows[0].text,*text=s->rows[row].text;
    int slot=(s->rows[row].y-32)/8;
    if(row==0 || !*text || !strncmp(text,"Use [",5) || !strncmp(text,"Press Enter",11)) return false;
    if(!strncmp(title,"Quake II - OpenTDM",18)) return slot==3 || slot==6 || slot==9 || slot==12 || slot==13 || slot==14;
    if(team_panel(title)) {
        const char *v=team_role_value(text,slot);
        if(v) return slot!=4 || strcmp(v,"human");
        return !strcmp(text,"Swap sides (vote)") || !strcmp(text,"Return to 1v1 (vote)") ||
               !strcmp(text,"Clear picks");
    }
    if(ModUI_TeamPicker(title)) return slot>=2;
    if(!strcmp(title,"OpenFFA - Main")) return slot==3 || (slot>=5 && slot<=9) || slot==11;
    if(!strcmp(title,"Choose bot opponent")) return s->rows[row].alternate && strcmp(text,"God bots") && strcmp(text,"Regular bots");
    if(!strcmp(title,"Bot options"))
        return !strncmp(text,"Vote skill ",11) || !strncmp(text,"Vote ping adapt ",16) || !strncmp(text,"Style: ",7) || !strcmp(text,"Bot gameplay") || !strcmp(text,"Back");
    if(!strcmp(title,"Bot play style") || !strcmp(title,"Bot gameplay")) {
        bool gameplay=!strcmp(title,"Bot gameplay"),allowed=true;
        if(!strcmp(text,"Back")) return true;
        for(int i=0;i<s->count;i++)
            if(strstr(s->rows[i].text,"voting unavailable") || strstr(s->rows[i].text,"vote unavailable")) allowed=false;
        if(!allowed || strstr(text,"(current)") || (text[0]=='>' && strstr(text," <"))) return false;
        return gameplay ? slot>=4 && slot<=10 : slot>=4 && slot<=10 && !(slot&1);
    }
    if(strstr(title,"Voting") || strstr(title,"Vote menu")) {
        const char *value=strchr(text,':');
        if(value) {
            do { value++; } while(*value==' ');
            if(!strcmp(value,"disabled")) return false;
        }
    }
    return true;
}

/* Presentation dictionary is page-scoped: player, map and config names remain
 * opaque server data, even when a player happens to be called "Back" or "on".
 * Unknown server extensions are retained verbatim, never guessed as commands. */
enum { MP_MAIN=1, MP_FFA=2, MP_VOTE=4, MP_OPTIONS=8, MP_STYLE=16, MP_GAMEPLAY=32, MP_PICK=64, MP_TEAM=128, MP_TEAM_PICK=256 };
typedef struct { int pages; const char *en,*ru,*hint_en,*hint_ru; } modui_phrase_t;
static const modui_phrase_t phrases[]={
 {MP_MAIN,"Spectate","Наблюдать","Switch to spectator mode or change the chase target.","Перейти в наблюдатели или сменить игрока, за которым следит камера."},
 {MP_MAIN,"Voting Menu","Голосование","Choose changes to the server rules and submit a vote.","Выбрать изменения правил сервера и вынести их на голосование."},
 {MP_MAIN,"Bot options","Настройки бота","Skill, ping adaptation, play style and gameplay presets for your bot opponent.","Сложность, адаптация к пингу, стиль и пресеты игры бота-соперника."},
 {MP_MAIN,"TDM bots and sides","Боты и команды в TDM","Choose opponents and a teammate, change sides or return to a duel.","Выбери соперников и напарника, предложи сменить сторону или вернуться к дуэли."},
 {MP_TEAM,"Swap sides (vote)","Сменить сторону (голосование)","Start a vote to switch between teams A and B.","Предложить перейти из команды A в B или из B в A."},
 {MP_TEAM,"Return to 1v1 (vote)","Вернуться к дуэли (голосование)","Start a vote to leave the team game and return to 1v1.","Поставить на голосование возврат из командного режима в дуэль 1 на 1."},
 {MP_TEAM,"Clear picks","Убрать всех ботов","Clear all selected bot slots. Human players keep their places.","Освободить все места, занятые ботами. Игроки останутся в своих командах."},
 {MP_TEAM,"Pick a slot, then a bot","Выбери место, затем бота","Select a role to open the bot list.","Выбери соперника или напарника, чтобы открыть список ботов."},
 {MP_TEAM,"Busy bots swap places","Занятые боты меняются местами","Choosing a bot already on the roster swaps the two slots.","Если бот уже в составе, он поменяется местами с ботом на выбранной позиции."},
 {MP_TEAM_PICK,"1/2 opponents, A ally","1 и 2 — соперники, A — напарник","A marker beside a name shows that bot's current role. The number on the right is skill.","Метка перед именем показывает место бота в составе. Справа указана сложность."},
 {MP_TEAM_PICK,"Previous page","Предыдущая страница","Show the previous page of bot profiles.","Показать предыдущую страницу списка ботов."},
 {MP_TEAM_PICK,"Next page","Следующая страница","Show the next page of bot profiles.","Показать следующую страницу списка ботов."},
 {MP_TEAM_PICK,"Remove bot","Убрать бота","Leave this slot empty. Other slots stay unchanged.","Освободить только выбранное место. Остальной состав сохранится."},
 {MP_TEAM_PICK,"Back","Назад","Return to the team roster without changing this slot.","Вернуться к составу команд без изменения выбранного места."},
 {MP_MAIN,"Choose bot opponent","Выбрать бота","Choose an available bot for a duel.","Выбрать свободного бота для дуэли."},
 {MP_FFA,"Enter the game","Вступить в игру","Leave spectator mode and enter the match.","Выйти из наблюдения и вступить в матч."},
 {MP_FFA,"Leave the game","Перейти в наблюдатели","Leave the match and watch other players.","Выйти из матча и наблюдать за другими игроками."},
 {MP_FFA,"Enter freefloat mode","Свободная камера","Move the spectator camera freely around the map.","Свободно перемещать камеру наблюдателя по карте."},
 {MP_FFA,"Enter chasecam mode","Камера за игроком","Follow a player's point of view.","Наблюдать за игрой от лица выбранного игрока."},
 {MP_FFA,"Autocam - Frag Leader","Автокамера: лидер","Automatically follow the player leading by frags.","Автоматически следить за игроком с наибольшим числом фрагов."},
 {MP_FFA,"Autocam - Quad Runner","Автокамера: квад","Automatically follow the player carrying Quad Damage.","Автоматически следить за игроком, взявшим квад урона."},
 {MP_FFA,"Autocam - Pent Runner","Автокамера: неуязвимость","Automatically follow the player carrying invulnerability.","Автоматически следить за игроком с неуязвимостью."},
 {MP_FFA,"Exit menu","Закрыть меню","Close this window.","Закрыть это окно."},
 {MP_VOTE,"Apply vote","Запустить голосование","Submit the selected changes. They take effect only if the server accepts the vote.","Вынести выбранные изменения на голосование. Они вступят в силу только после принятия сервером."},
 {MP_OPTIONS|MP_STYLE|MP_GAMEPLAY|MP_PICK,"Back","Назад","Return to the previous mod menu.","Вернуться в предыдущее меню мода."},
 {MP_OPTIONS,"No bot opponent now","Сейчас нет бота-соперника","Enter a duel against a bot to change its settings.","Вступи в дуэль с ботом, чтобы менять его настройки."},
 {MP_OPTIONS,"Bot gameplay","Режим игры бота","Choose a gameplay preset for your current bot session.","Выбрать пресет игры бота для текущей сессии. При выходе в наблюдатели или с сервера восстановятся серверные настройки."},
 {MP_OPTIONS,"Vote ping adapt off","Отключить адаптацию к пингу","Vote to disable the bot's ping adaptation.","Предложить отключить адаптацию бота к задержке соединения игрока."},
 {MP_OPTIONS,"Vote ping adapt on","Включить адаптацию к пингу","Vote to enable the bot's ping adaptation.","Предложить включить адаптацию бота к задержке соединения игрока."},
 {MP_STYLE,"Style voting unavailable","Смена стиля недоступна","The server does not allow this vote in the current situation.","В текущей ситуации сервер не разрешает голосование за смену стиля."},
 {MP_GAMEPLAY,"Gameplay vote unavailable","Смена режима недоступна","The server does not allow this vote in the current situation.","В текущей ситуации сервер не разрешает голосование за смену режима."},
 {MP_GAMEPLAY,"Next spawn/match pending","Применение при следующем старте","The selected preset is waiting for the next spawn or match.","Выбранный пресет будет применён при следующем появлении игрока или старте матча."},
 {MP_PICK,"God bots","Боты повышенной сложности","Bots with skill above 100.","Боты со сложностью выше 100."},
 {MP_PICK,"Regular bots","Обычные боты","Bots with skill up to 100.","Боты со сложностью до 100 включительно."}
 ,{MP_STYLE,"Adaptive control and fights","Контроль карты и бой по ситуации","Adapts control and fighting to the situation.","Адаптирует контроль карты и ведение боя к ситуации."}
 ,{MP_STYLE,"Arm, pursue, fight nonstop","Вооружение, преследование, бой","Focuses on arming, pursuing and continuous fighting.","Приоритет: вооружиться, преследовать соперника и постоянно вести бой."}
 ,{MP_STYLE,"Stack, deny, return fire","Запас здоровья, контроль, ответный огонь","Builds health and armor, denies items and returns fire.","Накапливает здоровье и броню, контролирует предметы и ведёт ответный огонь."}
 ,{MP_STYLE,"Changing plans and routes","Смена планов и маршрутов","Changes plans and routes during play.","Часто меняет план действий и маршруты движения."}
};
static const modui_phrase_t vote_fields[]={
 {0,"Gamemode","Режим игры","Choose the game mode to propose.","Выбрать режим игры для голосования."},
 {0,"Map","Карта","Choose a map from the server's list.","Выбрать карту из списка сервера."},
 {0,"Config","Конфигурация","Choose a rules configuration provided by the server.","Выбрать подготовленную сервером конфигурацию правил."},
 {0,"Timelimit","Лимит времени","Match duration in minutes.","Продолжительность матча в минутах."},
 {0,"Overtime","При ничьей","Extend the match, end in a tie, or play until the deciding frag.","Продлить матч, оставить ничью или играть до решающего фрага."},
 {0,"Powerups","Усилители","Quad Damage, invulnerability and other powerups. Off (0) removes them; On (1) allows them.","Квад урона, неуязвимость и другие усилители. Выкл (0): убрать их с карты; Вкл (1): разрешить."},
 {0,"BFG","BFG","Allow or remove the BFG weapon. Off is 0; On is 1.","Разрешить или убрать оружие BFG. Выкл соответствует 0, Вкл соответствует 1."},
 {0,"Kick","Исключить игрока","Choose the player whose removal you want to put to a vote.","Выбрать игрока, исключение которого предлагается вынести на голосование."},
 {0,"Chat","Чат наблюдателей","Speak: spectators can speak to players. Whisper: during the match they speak only to other spectators.","Общий: наблюдатели могут писать игрокам. Только наблюдателям: во время матча их сообщения видны лишь другим наблюдателям."},
 {0,"Bugs","Правила оригинального Quake II","Choose which original gameplay quirks the server keeps or fixes.","Выбрать, какие особенности и ошибки оригинального Quake II сервер сохраняет, а какие исправляет."}
};
static const char *display_value(const char *v,bool ru)
{
    static const char *const values[][2]={
        {"on","Вкл"},{"off","Выкл"},{"none","Нет"},{"unavailable","Недоступно"},
        {"TDM","Командный бой"},{"ITDM","Командный Instagib"},{"1v1","Дуэль"},
        {"Sudden Death","До решающего фрага"},{"Tie Mode","Ничья"},
        {"speak","Общий"},{"whisper","Только наблюдателям"},
        {"all bugs fixed","Все исправления"},{"serious bugs fixed","Исправления серьёзных ошибок"},
        {"default q2 behavior","Оригинальный Quake II"},
        {"Default","По умолчанию"},{"default","По умолчанию"},{"Arcade","Аркадный"},{"arcade","Аркадный"},
        {"Defence","Защитный"},{"defence","Защитный"},{"Chaotic","Хаотичный"},{"chaotic","Хаотичный"},
        {"Regular","Обычный"},{"Training","Тренировка"},{"Hardcore","Хардкор"},
        {"Training Hardcore","Тренировка с хардкором"},{"Max aggression","Максимальная агрессия"},
        {"Max defence","Максимальная защита"},{"Max chaos","Максимальный хаос"},
        {"Maximum aggression","Максимальная агрессия"},{"Maximum defence","Максимальная защита"},{"Maximum chaos","Максимальный хаос"},
        {"Server configuration","Настройки сервера"},{"Custom","Свои настройки"},{"Modified","Изменённые настройки"},
        {"active","работает"},{"waiting","ожидание"},{"pending","ожидает применения"}
    };
    if(ru) for(size_t i=0;i<sizeof(values)/sizeof(values[0]);i++) if(!strcmp(v,values[i][0])) return values[i][1];
    return v;
}
static void present_row(const modui_snapshot_t *s,int row,bool ru,char *out,size_t cap,char *hint,size_t hcap)
{
    if(cap) out[0]=0;
    if(hcap) hint[0]=0;
    if(!s || row<0 || row>=s->count) return;
    const char *title=s->rows[0].text,*raw=s->rows[row].text;
    char text[MODUI_TEXT];
    while(*raw==' ') raw++;
    snprintf(text,sizeof(text),"%s",raw);
    size_t n=strlen(text);while(n && text[n-1]==' ') text[--n]=0;
    snprintf(out,cap,"%s",text);
    int page=!strncmp(title,"Quake II - OpenTDM",18)?MP_MAIN:
        !strcmp(title,"OpenFFA - Main")?MP_FFA:
        !strcmp(title,"Vote menu")?MP_VOTE:!strcmp(title,"Bot options")?MP_OPTIONS:
        !strcmp(title,"Bot play style")?MP_STYLE:!strcmp(title,"Bot gameplay")?MP_GAMEPLAY:
        !strcmp(title,"Choose bot opponent")?MP_PICK:
        team_panel(title)?MP_TEAM:ModUI_TeamPicker(title)?MP_TEAM_PICK:0;
    if(row>0) snprintf(hint,hcap,"%s",ModUI_RowActionHint(s,row)?
        (ru?"Пункт меню сервера. Нажми Enter или щёлкни мышью для выбора.":"Server menu item. Press Enter or click to select."):
        (ru?"Информация от сервера.":"Information from the server."));
    if(row==0) {
        const char *t=page==MP_MAIN?"Меню OpenTDM":page==MP_FFA?"Меню OpenFFA":page==MP_VOTE?"Голосование":page==MP_OPTIONS?"Настройки бота":page==MP_STYLE?"Стиль игры бота":page==MP_GAMEPLAY?"Режим игры бота":page==MP_PICK?"Выбор бота-соперника":text;
        if(ru && page==MP_TEAM) snprintf(out,cap,"TDM | Команда %c",title[strlen(title)-1]);
        else if(ru && page==MP_TEAM_PICK)
            snprintf(out,cap,"TDM | %s",!strcmp(title,"TDM | Opponent 1")?"Соперник 1":
                     !strcmp(title,"TDM | Opponent 2")?"Соперник 2":"Напарник");
        else if(ru) snprintf(out,cap,"%s",t);
        return;
    }
    /* Opponent labels have a server-supplied two-space indent. A bot named
     * "Back" or "Regular bots" must not become a translated menu command. */
    if(page==MP_PICK && s->rows[row].text[0]==' ') {
        snprintf(hint,hcap,"%s",ru?"Выбрать этого бота для дуэли. Имя и сложность заданы сервером; занятый бот недоступен.":"Select this bot for a duel. Its name and skill are set by the server; occupied bots cannot be selected.");return;
    }
    for(size_t i=0;i<sizeof(phrases)/sizeof(phrases[0]);i++) {
        const modui_phrase_t *p=&phrases[i];
        if((page&p->pages) && !strcmp(text,p->en)) {
            snprintf(out,cap,"%s",ru?p->ru:p->en);
            snprintf(hint,hcap,"%s",ru?p->hint_ru:p->hint_en);return;
        }
    }
    if(page==MP_TEAM) {
        int slot=(s->rows[row].y-32)/8;
        const char *v=team_role_value(text,slot);
        if(v) {
            static const char *const roles_ru[]={"Соперник 1","Соперник 2","Напарник"};
            bool human=slot==4 && !strcmp(v,"human");
            if(ru) snprintf(out,cap,"%s: %s",roles_ru[slot-2],
                            human?"игрок":!strcmp(v,"<empty>")?"свободно":v);
            if(human) snprintf(hint,hcap,"%s",ru?"Место напарника занято игроком. Заменить его ботом нельзя.":
                                                "A human teammate occupies this slot and cannot be replaced by a bot.");
            else snprintf(hint,hcap,"%s",ru?"Открыть список, чтобы выбрать бота для этого места или убрать его.":
                                            "Open the list to assign or remove a bot for this slot.");
            return;
        }
        if(slot==1 && !strncmp(text,"Skill ",6)) {
            const char *val=text+6,*sep=strstr(val," | Train ");
            if(!sep || sep==val) return;
            size_t len=sep-val;
            bool profile=len==7 && !strncmp(val,"profile",7);
            if(!profile && strspn(val,"0123456789")!=len) return;
            const char *train=sep+9;
            if(strcmp(train,"on") && strcmp(train,"off")) return;
            if(ru) {
                const char *skill=profile?"из профиля":val;
                snprintf(out,cap,"Сложность: %.*s | Тренировка: %s",
                         profile?(int)strlen(skill):(int)len,skill,!strcmp(train,"on")?"вкл":"выкл");
            }
            snprintf(hint,hcap,"%s",ru?"Показаны настройки ботов. При выборе сложности из профиля каждый бот использует свой уровень.":
                                      "Current bot settings. Profile skill uses each bot's own difficulty level.");
            return;
        }
    }
    if(page==MP_TEAM_PICK) {
        snprintf(hint,hcap,"%s",ru?"Поставить этого бота на выбранное место. Если он уже в составе, места поменяются.":
                                  "Assign this bot to the slot. A bot already in the roster will swap places.");
        return;
    }
    if(page==MP_VOTE) for(size_t i=0;i<sizeof(vote_fields)/sizeof(vote_fields[0]);i++) {
        const modui_phrase_t *p=&vote_fields[i];size_t k=strlen(p->en);
        if(strncmp(text,p->en,k) || text[k]!=':') continue;
        const char *v=text+k+1;while(*v==' ') v++;
        bool locked=!strcmp(v,"disabled"),opaque=i==1 || i==2 || i==7;
        char value[MODUI_TEXT];snprintf(value,sizeof(value),"%s",opaque?v:display_value(v,ru));
        if(locked) snprintf(value,sizeof(value),"%s",ru?"смена запрещена":"change unavailable");
        else if(!strcmp(v,"---")) snprintf(value,sizeof(value),"%s",ru?"не выбрано":"not selected");
        else if((i==5 || i==6) && (!strcmp(v,"0") || !strcmp(v,"1")))
            snprintf(value,sizeof(value),"%s",ru?(*v=='1'?"Вкл":"Выкл"):(*v=='1'?"On":"Off"));
        else if(ru && (i==3 || i==4)) {
            int minutes,used=0;
            if(sscanf(v,"%d minutes%n",&minutes,&used)==1 && used && !v[used]) snprintf(value,sizeof(value),"%d мин.",minutes);
            else { used=0;if(sscanf(v,"%d minute%n",&minutes,&used)==1 && used && !v[used]) snprintf(value,sizeof(value),"%d мин.",minutes); }
        }
        snprintf(out,cap,"%s: %s",ru?p->ru:p->en,value);
        snprintf(hint,hcap,"%s %s",ru?p->hint_ru:p->hint_en,locked?
            (ru?"Голосование за этот параметр запрещено настройками сервера.":"Voting for this setting is disabled by the server."):
            (ru?"Выбери значение, затем выбери пункт Запустить голосование.":"Choose a value, then select Apply vote."));
        return;
    }
    if(page==MP_MAIN) {
        bool join=!strncmp(text,"Join ",5),leave=!strncmp(text,"Leave ",6);
        if(join || leave) {
            if(ru) snprintf(out,cap,"%s: %s",join?"Вступить":"Покинуть",text+(join?5:6));
            snprintf(hint,hcap,"%s",ru?(join?"Вступить в указанную команду или занять место игрока в дуэли.":"Покинуть команду и перейти в наблюдатели."):(join?"Join this team or take this duel slot.":"Leave the team and spectate."));return;
        }
        int count,used=0;
        if(sscanf(text,"(%d players)%n",&count,&used)==1 && used && !text[used]) { if(ru)snprintf(out,cap,"(Игроков: %d)",count);return; }
        used=0;if(sscanf(text,"(%d player)%n",&count,&used)==1 && used && !text[used]) { if(ru)snprintf(out,cap,"(Игроков: %d)",count);return; }
    }
    if(page==MP_OPTIONS) {
        int a,b,used=0;
        if(ru && sscanf(text,"target %d, now %d ms%n",&a,&b,&used)==2 && used && !text[used]) {
            snprintf(out,cap,"Цель: %d мс, сейчас: %d мс",a,b);
            snprintf(hint,hcap,"Целевая и фактически применённая задержка бота.");return;
        }
        static const char *const fields[][2]={{"Vote skill ","Предложить сложность: "},{"Vs ","Соперник: "},{"Skill ","Сложность: "},{"Ping adapt: ","Адаптация к пингу: "},{"Server: ","На сервере: "},{"Your vote: ","Твой выбор: "},{"Style: ","Стиль: "}};
        for(size_t i=0;i<sizeof(fields)/sizeof(fields[0]);i++) {
            size_t k=strlen(fields[i][0]);if(strncmp(text,fields[i][0],k))continue;
            if(ru) {
                const char *v=text+k;char value[MODUI_TEXT];snprintf(value,sizeof(value),"%s",i==1?v:display_value(v,ru));
                used=0;
                if(i==0 && sscanf(v,"%d (base)%n",&a,&used)==1 && used && !v[used]) snprintf(value,sizeof(value),"%d (серверная)",a);
                used=0;
                if(i==2 && sscanf(v,"%d (server)%n",&a,&used)==1 && used && !v[used]) snprintf(value,sizeof(value),"%d (серверная)",a);
                used=0;
                if(i==2 && sscanf(v,"%d (vote, base %d)%n",&a,&b,&used)==2 && used && !v[used]) snprintf(value,sizeof(value),"%d (выбрана; сервер: %d)",a,b);
                if(i==3 && !strncmp(v,"on, ",4)) snprintf(value,sizeof(value),"Вкл, %s",display_value(v+4,ru));
                used=0;
                if(i==3 && sscanf(v,"+%d ms%n",&a,&used)==1 && used && !v[used]) snprintf(value,sizeof(value),"+%d мс",a);
                if(i==4 && (!strncmp(v,"on, ",4) || !strncmp(v,"off, ",5))) {
                    bool on=v[1]=='n';used=0;
                    if(sscanf(v+(on?4:5),"%d-%d ms%n",&a,&b,&used)==2 && used && !v[(on?4:5)+used]) snprintf(value,sizeof(value),"%s, %d-%d мс",on?"Вкл":"Выкл",a,b);
                }
                snprintf(out,cap,"%s%s",fields[i][1],value);
            }
            snprintf(hint,hcap,"%s",ru?(i<=2?"Сложность бота-соперника. Изменение предлагается серверу голосованием.":i==6?"Открыть выбор стиля игры бота.":"Адаптация бота к пингу игрока. Применяется сервером в текущей дуэли."):(i<=2?"Bot opponent skill. Changes are proposed through a server vote.":i==6?"Choose the bot's play style.":"Bot adaptation to the player's ping, applied by the server during this duel."));return;
        }
    }
    if(page==MP_STYLE || page==MP_GAMEPLAY) {
        char value[MODUI_TEXT];const char *v=text,*prefix="",*suffix="";
        if(!strncmp(v,"Current: ",9)) { prefix=ru?"Сейчас: ":"Current: ";v+=9; }
        else if(!strncmp(v,"Configured: ",12)) {prefix=ru?"На сервере: ":"Configured: ";v+=12;}
        else if(!strncmp(v,"> ",2)) {prefix="> ";v+=2;}
        snprintf(value,sizeof(value),"%s",v);char *current=strstr(value," (current)");
        if(current && !current[10]) {*current=0;suffix=ru?" (выбран)":" (current)";}
        size_t z=strlen(value);if(z>=2 && !strcmp(value+z-2," <")) {value[z-2]=0;suffix=" <";}
        snprintf(out,cap,"%s%s%s",prefix,display_value(value,ru),suffix);
        snprintf(hint,hcap,"%s",ru?(page==MP_STYLE?"Предложить этот стиль поведения бота. Текущий стиль отмечен в списке.":"Предложить этот пресет на время игры с ботом. При выходе в наблюдатели или с сервера вернутся серверные настройки."):(page==MP_STYLE?"Vote for this bot play style. The current style is marked.":"Vote for this preset for your bot session. Spectating or leaving restores the server configuration."));return;
    }
    if(page==MP_PICK) snprintf(hint,hcap,"%s",ru?"Выбрать этого бота для дуэли. Имя и сложность заданы сервером; занятый бот недоступен.":"Select this bot for a duel. Its name and skill are set by the server; occupied bots cannot be selected.");
}
void ModUI_PresentRow(const modui_snapshot_t *s,int row,bool ru,char *out,size_t cap,char *hint,size_t hcap)
{
    present_row(s,row,ru,out,cap,hint,hcap);
    if(ru && s && row>=0 && row<s->count && hcap) {
        size_t used=strlen(hint);
        if(used<hcap) snprintf(hint+used,hcap-used,"%sВ оригинале: %s",used?"\n":"",s->rows[row].text);
    }
}
