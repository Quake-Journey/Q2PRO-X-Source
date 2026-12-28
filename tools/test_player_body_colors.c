/* Build from the repository root with GCC. The standalone test compiles the
 * actual player drawing and skin selection code, without a renderer or game.
 * gcc -std=c11 -O2 -fwhole-program -fms-extensions -DUSE_CLIENT=1 -DUSE_LITTLE_ENDIAN=1 -Iinc -Isrc tools/test_player_body_colors.c -o body_colors
 */
#include "shared/shared.c"
#include "client/vis_items.c"
#include "client/mod_skin_override.c"
#include "client/player_appearance.c"

client_state_t cl;
centity_t cl_entities[MAX_EDICTS];
esports_mode_t cl_esports_mode;

static entity_t submitted;
static int draws, checks, failures;
static cvar_t on = { .integer = 1, .value = 1 };
static cvar_t mode, style = { .integer = VIS_STYLE_TINT }, source = { .integer = 3 };
static cvar_t blue = { .string = "#0000ff" }, gold = { .string = "#ffcc00" };
static cvar_t green = { .string = "#00ff00" };
enum { BLUE = MakeColor(0, 0, 255, 255), GOLD = MakeColor(255, 204, 0, 255),
       GREEN = MakeColor(0, 255, 0, 255) };

void Com_Error(error_type_t code, const char *fmt, ...) { abort(); }
cl_weapon_class_t CL_ClassifyWeaponName(const char *name) { abort(); } /* Custom weapon color */
void V_AddEntity(const entity_t *e) { submitted = *e; draws++; }

cvar_t *Cvar_FindVar(const char *name)
{
    if (!strcmp(name, "cl_vis_player_model_color_male")) return &blue;
    if (!strcmp(name, "cl_vis_player_model_color_female")) return &gold;
    if (!strcmp(name, "cl_vis_player_model_color_cyborg")) return &green;
    return NULL;
}

#define CHECK(test) do { checks++; if (!(test)) { failures++; \
    fprintf(stderr, "FAIL %s:%d %s\n", label, __LINE__, #test); } } while (0)

static void check_colors(const char *label, int number, int slot,
                         uint32_t whole, uint32_t torso, uint32_t weapon)
{
    centity_t *cent = &cl_entities[number];
    cent->serverframe = ++cl.frame.number;
    cent->current.number = number;
    cent->current.skinnum = slot | (3 << 8);
    cent->current.modelindex = MODELINDEX_PLAYER;
    cent->current.frame = number > cl.maxclients ? 197 : 1;
    const clientinfo_t *ci = MSO_EffectiveClientinfo(&cent->current);
    if (!ci->skin || !ci->model) ci = &cl.baseclientinfo;
    entity_t model = { .skin = ci->skin, .model = ci->model };

    mode.integer = 6;
    draws = 0;
    VI_AddPlayerHighlight(&model, number);
    CHECK(draws == 1 && (submitted.flags & RF_VIS_TINT) && submitted.rgba.u32 == whole);
    mode.integer = 7;
    draws = 0;
    VI_AddPlayerHighlight(&model, number);
    CHECK(draws == 1 && (submitted.flags & RF_VIS_PART_TINT) &&
          submitted.vis_part_color[VIS_PLAYER_PART_TORSO].u32 == torso);
    draws = 0;
    VI_AddPlayerWeaponPartHighlight(&model, number, 3);
    CHECK(draws == 1 && (submitted.flags & RF_VIS_TINT) && submitted.rgba.u32 == weapon);
}

int main(void)
{
    cl.maxclients = 16;
    cl.baseclientinfo = (clientinfo_t){ .model_name = "male", .model = 1, .skin = 1 };
    cl.clientinfo[0] = cl.baseclientinfo;
    cl.clientinfo[1] = (clientinfo_t){ .model_name = "female", .model = 2, .skin = 2 };
    cl.clientinfo[2] = (clientinfo_t){ .model_name = "cyborg", .model = 3, .skin = 3 };
    cl_vis_players_mode = &mode;
    cl_vis_players_style = &style;
    cl_vis_players_brightness = cl_vis_player_parts_alpha = cl_vis_player_parts_brightness = &on;
    cl_vis_player_parts_replace_tint = cl_vis_player_parts_weapon_source = &on;
    cl_vis_player_parts_source = &source;
    cl_vis_player_parts_model_color[VIS_PLAYER_PART_MODEL_MALE][VIS_PLAYER_PART_TORSO] = &green;
    cl_vis_player_parts_model_color[VIS_PLAYER_PART_MODEL_MALE][VIS_PLAYER_PART_WEAPON] = &gold;
    cl_vis_player_parts_model_color[VIS_PLAYER_PART_MODEL_FEMALE][VIS_PLAYER_PART_TORSO] = &blue;
    cl_vis_player_parts_model_color[VIS_PLAYER_PART_MODEL_FEMALE][VIS_PLAYER_PART_WEAPON] = &green;
    cl_vis_player_parts_model_color[VIS_PLAYER_PART_MODEL_CYBORG][VIS_PLAYER_PART_TORSO] = &gold;
    cl_vis_player_parts_model_color[VIS_PLAYER_PART_MODEL_CYBORG][VIS_PLAYER_PART_WEAPON] = &blue;

    check_colors("live male", 1, 0, BLUE, GREEN, GOLD);
    check_colors("live female", 2, 1, GOLD, BLUE, GREEN);
    check_colors("first body", 17, 1, GOLD, BLUE, GREEN);
    check_colors("last body", 24, 2, GREEN, GOLD, BLUE);
    check_colors("reused body", 17, 0, BLUE, GREEN, GOLD);
    check_colors("reused body after male", 17, 2, GREEN, GOLD, BLUE);
    check_colors("different client slot", 3, 1, GOLD, BLUE, GREEN);
    cl.maxclients = 255;
    check_colors("number beyond 255", 257, 1, GOLD, BLUE, GREEN);
    cl.maxclients = 16;

    cl.clientinfo[1].skin = 0;
    check_colors("missing skin", 2, 1, BLUE, GREEN, GOLD);
    cl.clientinfo[1].skin = 2;
    cl.clientinfo[1].model = 0;
    check_colors("missing model", 2, 1, BLUE, GREEN, GOLD);
    cl.clientinfo[1].model = 2;
    cl_mod_skin_override = &on;
    s_self_valid = s_others_valid = true;
    s_self_ci = cl.clientinfo[1];
    s_others_ci = cl.clientinfo[2];
    check_colors("self override", 1, 0, GOLD, BLUE, GREEN);
    check_colors("body follows others override", 19, 0, GREEN, GOLD, BLUE);

    cvar_t names = { .string = "test" };
    strcpy(cl.clientinfo[1].name, "test");
    rules[0] = (pa_rule_t){ .enabled = &on, .names = &names, .valid = true, .ci = cl.baseclientinfo };
    check_colors("named skin before mod override", 20, 1, BLUE, GREEN, GOLD);

    /* A shared skin slot does not change player identity. */
    const char *label = "entity identity";
    cl_vis_enable = cl_vis_players = &on;
    CHECK(!VI_ShouldHighlightPlayer(1) && VI_ShouldHighlightPlayer(19));
    rules[0].has_color = true;
    rules[0].tint.u32 = GOLD;
    entity_t model = { .model = 1 };
    draws = 0;
    VI_AddPlayerHighlight(&model, 2);
    CHECK(draws == 1 && (submitted.flags & RF_VIS_TINT) && submitted.rgba.u32 == GOLD);
    check_colors("body does not inherit nickname tint", 20, 1, BLUE, GREEN, GOLD);
    mode.integer = VIS_PLAYER_MODE_TEAM;
    s_team.committed = true;
    s_team.player_team[1] = VIS_TEAM_FRIENDLY;
    draws = 0;
    VI_AddPlayerHighlight(&model, 20);
    CHECK(draws == 0);

    printf("Player model colors: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
