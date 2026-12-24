#include "common/q2prox_mod_ui.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static const char *page(int cursor)
{
    static char text[2048];
    snprintf(text,sizeof(text),"xv 32 yv 8 picn inventory yv 32 xv 100 string2 \"*Title\" yv 48 xv %d string%s \"%sFirst\" yv 56 xv 100 string \"information\" yv 64 xv %d string%s \"%sSecond\"",
             cursor==1?92:100,cursor==1?"2":"",cursor==1?"\r":"",cursor==3?92:100,cursor==3?"2":"",cursor==3?"\r":"");
    return text;
}
int main(int argc,char **argv)
{
    modui_snapshot_t a,b; modui_navigation_t n={0};
    assert(ModUI_Decode(page(1),&a)); assert(a.count==4 && a.selected==1);
    assert(ModUI_Decode(page(3),&b)); assert(a.identity==b.identity);
    assert(!strcmp(a.rows[1].text,"First"));
    assert(ModUI_Select(&n,&a,3,100)==MODUI_NEXT);
    assert(ModUI_Select(&n,&a,1,150)==MODUI_IDLE); /* double click */
    assert(ModUI_Confirm(&n,&a,200)==MODUI_IDLE); /* duplicate */
    assert(ModUI_Confirm(&n,&b,300)==MODUI_USE); assert(!n.pending);
    assert(ModUI_Confirm(&n,&b,400)==MODUI_IDLE); /* exactly one use */
    assert(ModUI_Select(&n,&a,2,500)==MODUI_NEXT); /* information row skipped */
    assert(ModUI_Confirm(&n,&b,600)==MODUI_NEXT);
    assert(ModUI_Confirm(&n,&a,700)==MODUI_CANCEL); assert(!n.pending);
    assert(ModUI_Select(&n,&a,3,1000)==MODUI_NEXT);
    assert(ModUI_Confirm(&n,&a,3000)==MODUI_CANCEL); /* duplicates do not extend timeout */
    assert(ModUI_Select(&n,&a,3,4000)==MODUI_NEXT);
    b.identity++; assert(ModUI_Confirm(&n,&b,4100)==MODUI_CANCEL); /* stale page */
    assert(ModUI_Select(&n,&a,1,5000)==MODUI_USE); /* already selected */
    assert(!ModUI_Decode("xv 32 yv 8 picn inventory yv 32 xv 10 string \"No cursor\"",&a));
    assert(!ModUI_Decode("xv 32 yv 8 picn inventory string \"\rOne\" yv 40 string \"\rTwo\"",&a));
    assert(!ModUI_Decode("xv 32 yv 8 picn inventory string \"unterminated",&a));
    assert(!ModUI_Decode("xv 32 yv 8 picn inventory exec \"quit\"",&a));
    assert(!ModUI_Decode("xv 32 yv 8 picn scoreboard string \"\rOne\"",&a));
    assert(!ModUI_Decode("xv 999999999999999999 yv 8 picn inventory",&a));
    assert(ModUI_Decode("xv 32 yv 8 picn inventory yv 32 xv 10 string2 \"\rquit; connect evil\"",&a));
    assert(!strcmp(a.rows[0].text,"quit; connect evil")); /* data, never a command */
    modui_glyph_t g[32];
    assert(ModUI_TextGlyphs("A\xd0\x91\xd1\x8f",false,g,32)==3);
    assert(g[1].byte==193 && g[1].letter && !g[1].alternate);
    assert(g[2].byte==255 && g[2].letter);
    assert(ModUI_TextGlyphs("\xc1\x0d",true,g,32)==2);
    assert(g[0].byte=='A' && g[0].alternate && !g[1].letter);
    assert(ModUI_TextGlyphs("\xe0\x80",false,g,32)==2); /* malformed UTF8 is raw */
    assert(ModUI_Decode("xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Bot options\" yv 48 xv 64 string \"Skill 200 (server)\" yv 64 xv 56 string2 \"\rBack\"",&a));
    assert(!ModUI_RowActionHint(&a,0) && !ModUI_RowActionHint(&a,1) && ModUI_RowActionHint(&a,2));
    assert(ModUI_Decode("xv 32 yv 8 picn inventory yv 32 xv 66 string2 \"Quake II - OpenTDM (1v1)\" yv 56 xv 64 string2 \"Join Player 1\" yv 64 xv 64 string \"  (0 players)\" yv 104 xv 56 string2 \"\rSpectate\"",&a));
    assert(ModUI_RowActionHint(&a,1) && !ModUI_RowActionHint(&a,2) && ModUI_RowActionHint(&a,3));
    assert(ModUI_Decode("xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Choose bot opponent\" yv 40 xv 64 string \"Regular bots\" yv 48 xv 64 string \"  player (opponent)\" yv 56 xv 64 string2 \"  free bot\" yv 64 xv 56 string2 \"\rBack\"",&a));
    assert(!ModUI_RowActionHint(&a,1) && !ModUI_RowActionHint(&a,2) && ModUI_RowActionHint(&a,3) && ModUI_RowActionHint(&a,4));
    char shown[MODUI_TEXT],help[1024];
    modui_snapshot_t vote={.count=2,.selected=1,.identity=123};
    strcpy(vote.rows[0].text,"Vote menu");strcpy(vote.rows[1].text,"Powerups:  0");
    modui_snapshot_t preserved=vote;
    ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Усилители: Выкл") && strstr(help,"Квад") && strstr(help,"В оригинале: Powerups:  0"));
    assert(!memcmp(&vote,&preserved,sizeof(vote))); /* translated text is never a server action */
    ModUI_PresentRow(&vote,1,false,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Powerups: Off") && !strstr(help,"В оригинале") && !strstr(help,"Original"));
    strcpy(vote.rows[1].text,"Powerups: 1");ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Усилители: Вкл"));
    strcpy(vote.rows[1].text,"Powerups: disabled");ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));
    assert(strstr(shown,"смена запрещена") && strstr(help,"запрещено"));
    strcpy(vote.rows[1].text,"Map: on");ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Карта: on"));
    strcpy(vote.rows[1].text,"Kick: Default");ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Исключить игрока: Default"));
    strcpy(vote.rows[1].text,"Timelimit: 10 minutes");ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Лимит времени: 10 мин."));
    strcpy(vote.rows[0].text,"Unknown custom menu");strcpy(vote.rows[1].text,"Powerups: 0");
    ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));assert(!strcmp(shown,"Powerups: 0"));
    strcpy(vote.rows[0].text,"OpenFFA - Main");strcpy(vote.rows[1].text,"Autocam - Quad Runner");
    ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));assert(!strcmp(shown,"Автокамера: квад"));
    strcpy(vote.rows[0].text,"Bot gameplay");strcpy(vote.rows[1].text,"> Maximum aggression <");
    ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));assert(!strcmp(shown,"> Максимальная агрессия <"));
    strcpy(vote.rows[0].text,"Choose bot opponent");strcpy(vote.rows[1].text,"  Back");
    ModUI_PresentRow(&vote,1,true,shown,sizeof(shown),help,sizeof(help));assert(!strcmp(shown,"Back"));
    // OpenTDM-X Beta 19. Click targets still use the original layout bytes.
    modui_snapshot_t team;
    assert(ModUI_Decode("xv 32 yv 8 picn inventory yv 32 xv 114 string2 \"TDM | Team B\" "
        "yv 40 xv 64 string \"Skill profile | Train off\" "
        "yv 48 xv 56 string2 \"\rOpponent 1 Back\" yv 56 xv 64 string \"Opponent 2 <empty>\" "
        "yv 64 xv 64 string \"Teammate   human\" yv 80 xv 64 string \"Swap sides (vote)\" "
        "yv 88 xv 64 string \"Return to 1v1 (vote)\" yv 96 xv 64 string \"Clear picks\" "
        "yv 112 xv 64 string \"Pick a slot, then a bot\" yv 120 xv 64 string \"Busy bots swap places\"",&team));
    const char *team_ru[]={"TDM | Команда B","Сложность: из профиля | Тренировка: выкл",
        "Соперник 1: Back","Соперник 2: свободно","Напарник: игрок","Сменить сторону (голосование)",
        "Вернуться к дуэли (голосование)","Убрать всех ботов","Выбери место, затем бота","Занятые боты меняются местами"};
    assert(team.count==10);
    preserved=team;
    for(int r=0;r<team.count;r++) {
        ModUI_PresentRow(&team,r,true,shown,sizeof(shown),help,sizeof(help));
        assert(!strcmp(shown,team_ru[r]) && strstr(help,"В оригинале: "));
        assert(ModUI_RowActionHint(&team,r)==(r==2 || r==3 || (r>=5 && r<=7)));
        ModUI_PresentRow(&team,r,false,shown,sizeof(shown),help,sizeof(help));
        assert(!strcmp(shown,team.rows[r].text));
    }
    assert(!memcmp(&team,&preserved,sizeof(team)));
    strcpy(team.rows[0].text,"TDM | Team A");strcpy(team.rows[1].text,"Skill 200 | Train on");
    strcpy(team.rows[4].text,"Teammate   Next page");
    ModUI_PresentRow(&team,1,true,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Сложность: 200 | Тренировка: вкл"));
    ModUI_PresentRow(&team,4,true,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Напарник: Next page") && ModUI_RowActionHint(&team,4));
    strcpy(team.rows[0].text,"Quake II - OpenTDM (TDM)");strcpy(team.rows[1].text,"TDM bots and sides");
    ModUI_PresentRow(&team,1,true,shown,sizeof(shown),help,sizeof(help));
    assert(!strcmp(shown,"Боты и команды в TDM"));
    assert(ModUI_Decode("xv 32 yv 8 picn inventory yv 32 xv 98 string2 \"TDM | Teammate\" "
        "yv 40 xv 64 string \"1/2 opponents, A ally\" yv 48 xv 56 string2 \"\rA Back            200\" "
        "yv 56 xv 64 string \"Previous page\" yv 64 xv 64 string \"Next page\" "
        "yv 72 xv 64 string \"Remove bot\" yv 80 xv 64 string \"Back\"",&team));
    const char *picker_ru[]={"TDM | Напарник","1 и 2 — соперники, A — напарник","A Back            200",
                             "Предыдущая страница","Следующая страница","Убрать бота","Назад"};
    assert(team.count==7);
    for(int r=0;r<team.count;r++){
        ModUI_PresentRow(&team,r,true,shown,sizeof(shown),help,sizeof(help));
        assert(!strcmp(shown,picker_ru[r]) && ModUI_RowActionHint(&team,r)==(r>=2));
    }
    for(int role=1;role<=2;role++) {
        snprintf(team.rows[0].text,sizeof(team.rows[0].text),"TDM | Opponent %d",role);
        ModUI_PresentRow(&team,0,true,shown,sizeof(shown),help,sizeof(help));
        assert(!strcmp(shown,role==1?"TDM | Соперник 1":"TDM | Соперник 2"));
    }
    static modui_score_t score;
    assert(ModUI_DecodeScore("xv 0 yv 0 cstring \"High Scores for ztn2dm4\" yv 16 cstring2 \"  # Name             FPH Date      \" yv 24 cstring \"  1 NULL            1022 2011-03-06\" yv 32 cstring \"* 3 Casey Ryback     942 2011-03-05\" yv 40 cstring \" 10 Casey Ryback     900 2011-05-11\"",&score));
    assert(score.highscores && !strcmp(score.map,"ztn2dm4") && score.rows[0].skip);
    assert(score.rows[1].header && score.rows[1].columns==4);
    assert(!strcmp(score.rows[2].cells[0],"1") && !strcmp(score.rows[2].cells[1],"NULL"));
    assert(!strcmp(score.rows[2].cells[2],"1022") && !strcmp(score.rows[2].cells[3],"2011-03-06"));
    assert(!strcmp(score.rows[3].cells[0],"*3") && !strcmp(score.rows[3].cells[1],"Casey Ryback"));
    assert(!strcmp(score.rows[4].cells[0],"10") && !strcmp(score.rows[4].cells[3],"2011-05-11"));
    assert(ModUI_DecodeScore("cstring \"High Scores for q2dm1\" yv 16 cstring2 \"  # Name             FPH Date      \" yv 24 cstring \"*10 КОРОВЕНОК         -1 ???       \"",&score));
    assert(!strcmp(score.rows[2].cells[1],"КОРОВЕНОК") && !strcmp(score.rows[2].cells[2],"-1") && !strcmp(score.rows[2].cells[3],"???"));
    assert(ModUI_DecodeScore("cstring \"High Scores for q2dm1\" yv 16 cstring2 \"  # Name             FPH Date      \"",&score)); /* empty table */
    assert(!ModUI_DecodeScore("cstring \"High Scores for q2dm1\" yv 16 cstring2 \"  # Name             FPH Date      \" yv 24 cstring \"1 Casey Ryback 99 invalid-date\"",&score));
    assert(!ModUI_DecodeScore("cstring \"High Scores for q2dm1\" yv 16 cstring2 \"  # Name             FPH Date      \" yv 24 cstring \"1 Casey Ryback NaN 2011-03-06\"",&score));
    assert(ModUI_DecodeScore("xv 72 yv 0 string2 \" Team          Frags\" yv 8 string \"ly                 9\" yv 16 string \"sparkq2            0\" xv 8 yv 48 string2 \" Name            Frags Dths Net Ping\" yv 56 string \"name with space      9    1   8   22\" yv 80 string2 \" Name            Frags Dths Net Ping\" yv 88 string \"sparkq2              0   10  -9   30\" xl 8 yb -37 string2 \"Ly 1v1 server (Q2PRO-X timers enabled)\"",&score));
    assert(score.rows[4].columns==5 && !strcmp(score.rows[4].cells[0],"name with space"));
    assert(!score.highscores && !*score.map);
    assert(!strcmp(score.rows[4].cells[1],"9") && !strcmp(score.rows[4].cells[4],"22"));
    assert(!strcmp(score.rows[6].cells[3],"-9") && score.rows[7].footer);
    assert(ModUI_DecodeScore("xv 8 yv 48 string2 \" Name\" xv 264 string2 \"Ping\" xv 8 yv 56 string \"ly                          READY   22\"",&score));
    assert(score.rows[0].header && score.rows[0].columns==3 && score.rows[1].skip && score.rows[2].columns==3);
    /* Exact TDM_ScoreBoardString warmup format, including an empty status. */
    char warm[2048];
    snprintf(warm,sizeof(warm),"xv 264 yv 48 string2 \"Ping\" xv 8 string2 \" Name\" yv 56 string \"%-15.15s   %13.13s  %3d\" yv 64 string \"%-15.15s   %13.13s  %3d\"",
             "two words","",22,"another player","[READY]    ",999);
    assert(ModUI_DecodeScore(warm,&score));
    assert(score.rows[2].columns==3 && !strcmp(score.rows[2].cells[0],"two words") && !*score.rows[2].cells[1] && !strcmp(score.rows[2].cells[2],"22"));
    assert(score.rows[3].columns==3 && !strcmp(score.rows[3].cells[1],"[READY]"));
    assert(ModUI_DecodeScore("xv 8 yv 48 string2 \" Name            Frags Dths Net Ping\" yv 56 string \"player             10    2   8   20\" xv 64 yv 100 string2 \" Spectators\" yv 116 string \"two words:22\" yv 124 string \"spec:tag:999->player name \" yv 132 string \"..and 3 more\"",&score));
    assert(score.rows[2].skip && score.rows[3].spectator && score.rows[3].columns==3);
    assert(!strcmp(score.rows[3].cells[0],"two words") && !*score.rows[3].cells[1] && !strcmp(score.rows[3].cells[2],"22"));
    assert(score.rows[4].spectator && !strcmp(score.rows[4].cells[0],"spec:tag") && !strcmp(score.rows[4].cells[1],"->player name") && !strcmp(score.rows[4].cells[2],"999"));
    assert(!score.rows[5].columns && !strcmp(score.rows[5].text,"..and 3 more"));
    assert(ModUI_DecodeScore("string \" Name            Frags Dths Net Ping\" yv 100 string2 \" Spectators\" yv 116 string \"name:1->target:2\"",&score));
    assert(!score.rows[1].skip && !score.rows[2].columns); /* ambiguous custom text kept intact */
    assert(ModUI_DecodeScore("string2 \" Team          Frags\" yv 8 string \"Team A 0\" yv 16 string \"Team B 0\" xv 64 yv 88 string2 \" Spectators\" yv 104 string \"only observer:10\"",&score));
    assert(score.rows[3].skip && score.rows[4].spectator && !strcmp(score.rows[4].cells[0],"only observer"));
    assert(ModUI_DecodeScore("xv -16 yv 26 string \"Player          Frg Dth Eff% FPH Time Ping\" xv -40 yv 34 string2 \" 1 two words         5   2  71   60 5:00   23\"",&score));
    assert(score.rows[1].columns==7 && !strcmp(score.rows[1].cells[0],"1 two words") && !strcmp(score.rows[1].cells[5],"5:00"));
    assert(ModUI_DecodeScore("xv -16 yv 26 string \"Player          Frg Dth Eff% FPH Time Ping\" xv -40 yv 34 string2 \"   [Q2PRO-X]-TECH- (observing)         0   33\"",&score));
    assert(score.rows[0].skip && score.rows[1].columns==4 && !strcmp(score.rows[1].cells[0],"[Q2PRO-X]-TECH-"));
    assert(!strcmp(score.rows[1].cells[1],"(observing)") && !strcmp(score.rows[1].cells[2],"0") && !strcmp(score.rows[1].cells[3],"33"));
    assert(!ModUI_DecodeScore("xv 32 yv 8 picn inventory string \"Name\"",&score));
    assert(!ModUI_DecodeScore("xv 8 yv 48 string \" Name            Frags Dths Net Ping\" if 1 string \"unknown\" endif",&score));
    assert(!ModUI_DecodeScore("string \"Server extension\"",&score));
    for(int i=1;i<argc;i++) {
        FILE *f=fopen(argv[i],"rb"); assert(f);
        char raw[65537];size_t bytes=fread(raw,1,sizeof(raw)-1,f);fclose(f);raw[bytes]=0;
        bool menu=strstr(raw,"picn inventory")!=NULL;
        assert(ModUI_Decode(raw,&a)==menu);
        if(menu) assert(a.selected>=0 && a.selected<a.count);
        printf("fixture %s: %s\n",argv[i],menu?"decoded":"passive layout, legacy parser retained");
    }
    puts("mod UI decoder and acknowledged navigation: PASS"); return 0;
}
