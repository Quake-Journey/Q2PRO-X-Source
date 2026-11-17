/*
 * Q2PRO-X 1.5 — standalone harness for the mod-config runtime-overlay core.
 *
 * Links the PRODUCTION core (src/common/q2prox_modcfg_runtime.c) so ownership,
 * generation identity, lifecycle, the rollback plan and the single deny/defer
 * authority are proven through the same code the client runs.
 *
 * Per Hard Rule #46 these cases assert OWNERSHIP (a key leaves the overlay
 * exactly once), IDENTITY (an exact generation number, not "some generation is
 * live") and LIFECYCLE (a cancelled generation can never act again).
 */

#include "common/q2prox_modcfg_runtime.h"

#include <stdio.h>
#include <string.h>

static int g_checks;
static int g_failures;

static void check(bool ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  FAIL: %s\n", what);
    }
}

static void check_int(int got, int want, const char *what)
{
    g_checks++;
    if (got != want) {
        g_failures++;
        printf("  FAIL: %s (got %d, want %d)\n", what, got, want);
    }
}

static void check_str(const char *got, const char *want, const char *what)
{
    bool ok = (!got && !want) || (got && want && !strcmp(got, want));
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  FAIL: %s (got \"%s\", want \"%s\")\n",
               what, got ? got : "(null)", want ? want : "(null)");
    }
}

/* ------------------------------------------------------------------ */

static void test_policy(void)
{
    printf("[command policy]\n");

    /* One authority: the runtime and this test read the SAME table. */
    check(Q2PROX_ModCfgBlockedCount() > 0, "the hard-block table is not empty");
    for (int i = 0; i < Q2PROX_ModCfgBlockedCount(); i++) {
        const char *n = Q2PROX_ModCfgBlockedName(i);
        char what[128];
        snprintf(what, sizeof(what), "`%s` is hard-blocked", n);
        check_int(Q2PROX_ModCfgCommandPolicy(n), Q2PX_MODCFG_CMD_BLOCK, what);
    }
    for (int i = 0; i < Q2PROX_ModCfgDeferredCount(); i++) {
        const char *n = Q2PROX_ModCfgDeferredName(i);
        char what[128];
        snprintf(what, sizeof(what), "`%s` defers until commit", n);
        check_int(Q2PROX_ModCfgCommandPolicy(n), Q2PX_MODCFG_CMD_DEFER, what);
    }

    /* Every name the TZ lists by hand must really be in the table. */
    static const char *const must_block[] = {
        "fs_restart", "writeconfig", "q2prox_cfg_save",
        "q2prox_cfg_save_global", "q2prox_cfg_save_local",
        "q2prox_cfg_save_demo_visual", "q2prox_cfg_defaults",
        "q2prox_cfg_defaults_global", "q2prox_cfg_defaults_local",
        "q2prox_cfg_defaults_demo_visual", "q2prox_cfg_preset_apply",
        "q2prox_cfg_global_prefs_migrate", "q2prox_modcfg_load", "quit",
        NULL
    };
    for (int i = 0; must_block[i]; i++) {
        char what[128];
        snprintf(what, sizeof(what), "the contract's `%s` is in the table",
                 must_block[i]);
        check_int(Q2PROX_ModCfgCommandPolicy(must_block[i]),
                  Q2PX_MODCFG_CMD_BLOCK, what);
    }
    static const char *const must_defer[] = {
        "vid_restart", "snd_restart", "r_reload", "connect", "reconnect",
        "disconnect", "followip", "passive", "map", "demomap", "demo",
        "record", "stop", "sp_dm_start_training", "q2prox_singleplayer",
        NULL
    };
    for (int i = 0; must_defer[i]; i++) {
        char what[128];
        snprintf(what, sizeof(what), "the contract's `%s` defers",
                 must_defer[i]);
        check_int(Q2PROX_ModCfgCommandPolicy(must_defer[i]),
                  Q2PX_MODCFG_CMD_DEFER, what);
    }

    /* Unknown mod commands keep working: no broad whitelist. */
    check_int(Q2PROX_ModCfgCommandPolicy("weapnext"), Q2PX_MODCFG_CMD_NORMAL,
              "an ordinary command runs normally");
    check_int(Q2PROX_ModCfgCommandPolicy("opentdm_menu"), Q2PX_MODCFG_CMD_NORMAL,
              "an unknown mod command is not blocked");
    check_int(Q2PROX_ModCfgCommandPolicy("cl_maxfps"), Q2PX_MODCFG_CMD_NORMAL,
              "an ordinary cvar command runs normally");
    check_int(Q2PROX_ModCfgCommandPolicy("echo"), Q2PX_MODCFG_CMD_NORMAL,
              "echo runs normally");
    check_int(Q2PROX_ModCfgCommandPolicy("exec"), Q2PX_MODCFG_CMD_NORMAL,
              "nested exec runs normally inside the segment");
    check_int(Q2PROX_ModCfgCommandPolicy("wait"), Q2PX_MODCFG_CMD_NORMAL,
              "wait runs normally inside the segment");
    check_int(Q2PROX_ModCfgCommandPolicy("bind"), Q2PX_MODCFG_CMD_NORMAL,
              "bind runs normally inside the segment");
    check_int(Q2PROX_ModCfgCommandPolicy("alias"), Q2PX_MODCFG_CMD_NORMAL,
              "alias runs normally inside the segment");

    /* Case folding: the caller passes the canonical name, but the table must
     * not depend on the exact case it was resolved with. */
    check_int(Q2PROX_ModCfgCommandPolicy("QUIT"), Q2PX_MODCFG_CMD_BLOCK,
              "the block table is case-insensitive");
    check_int(Q2PROX_ModCfgCommandPolicy("Vid_Restart"), Q2PX_MODCFG_CMD_DEFER,
              "the defer table is case-insensitive");

    /* The target cvar, in every accepted spelling and every assignment form. */
    check(Q2PROX_ModCfgIsTargetCvarName("game"), "`game` is a target cvar");
    check(Q2PROX_ModCfgIsTargetCvarName("fs_game"), "`fs_game` is a target cvar");
    check(Q2PROX_ModCfgIsTargetCvarName("FS_GAME"),
          "the target cvar match is case-insensitive");
    check(!Q2PROX_ModCfgIsTargetCvarName("gamedir"),
          "an unrelated name is not a target cvar");
    check_int(Q2PROX_ModCfgCommandPolicy("game"), Q2PX_MODCFG_CMD_BLOCK,
              "a bare `game` line is blocked by cvar identity");
    check_int(Q2PROX_ModCfgCommandPolicy("fs_game"), Q2PX_MODCFG_CMD_BLOCK,
              "a bare `fs_game` line is blocked by cvar identity");

    static const char *const forms[] = {
        "set", "seta", "setu", "sets", "reset", "toggle", "cycle", NULL
    };
    for (int i = 0; forms[i]; i++) {
        const char *argv[3] = { forms[i], "fs_game", "opentdm" };
        char what[128];
        snprintf(what, sizeof(what), "`%s fs_game ...` targets the mod cvar",
                 forms[i]);
        check(Q2PROX_ModCfgTouchesTargetCvar(forms[i], 3, argv), what);
        argv[1] = "game";
        snprintf(what, sizeof(what), "`%s game ...` targets the mod cvar",
                 forms[i]);
        check(Q2PROX_ModCfgTouchesTargetCvar(forms[i], 3, argv), what);
        argv[1] = "cl_maxfps";
        snprintf(what, sizeof(what), "`%s cl_maxfps ...` is an ordinary write",
                 forms[i]);
        check(!Q2PROX_ModCfgTouchesTargetCvar(forms[i], 3, argv), what);
    }
    {
        const char *argv[2] = { "game", "opentdm" };
        check(Q2PROX_ModCfgTouchesTargetCvar("game", 2, argv),
              "the bare cvar command form is recognised too");
        const char *bare[1] = { "set" };
        check(!Q2PROX_ModCfgTouchesTargetCvar("set", 1, bare),
              "a `set` with no argument names no cvar");
    }
    check_int(Q2PROX_ModCfgAssignmentArg("set"), 1,
              "an assignment names its cvar in argv[1]");
    check_int(Q2PROX_ModCfgAssignmentArg("bind"), 0,
              "bind is not an assignment form");
    check_int(Q2PROX_ModCfgCommandPolicy("resetall"), Q2PX_MODCFG_CMD_BLOCK,
              "a whole-cvar-space reset is blocked, it would reach the target");
}

static void test_generation_identity(void)
{
    q2px_modcfg_rt_t rt;

    printf("[generation identity]\n");

    Q2PROX_ModCfgRtInit(&rt);
    check(!Q2PROX_ModCfgRtHasOverlay(&rt), "a fresh core has no overlay");
    check(!Q2PROX_ModCfgRtIsLive(&rt, 0), "generation 0 is never live");

    unsigned g1 = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 2,
                                       "duel.cfg");
    check(g1 != 0, "a generation number is never zero");
    check(Q2PROX_ModCfgRtIsLive(&rt, g1), "the new generation is live");
    check(!Q2PROX_ModCfgRtIsLive(&rt, g1 + 1),
          "a number that was never issued is not live");
    check(Q2PROX_ModCfgRtHasOverlay(&rt), "a running generation has an overlay");

    /* A second activation is a NEW identity; the old number dies. */
    unsigned g2 = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 3,
                                       "tdm.cfg");
    check(g2 != g1, "a re-activation issues a new generation");
    check(!Q2PROX_ModCfgRtIsLive(&rt, g1),
          "the previous generation is no longer live");
    check(Q2PROX_ModCfgRtIsLive(&rt, g2), "the new generation is live");

    /* Repeated load must not accumulate overlay records. */
    Q2PROX_ModCfgRtNoteCvar(&rt, g2, "cl_maxfps", "60", "125");
    check_int(Q2PROX_ModCfgRtRestoreCvarCount(&rt), 1, "one owned cvar");
    unsigned g3 = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 3,
                                       "tdm.cfg");
    check_int(Q2PROX_ModCfgRtRestoreCvarCount(&rt), 0,
              "re-loading the same slot does not accumulate overlay records");

    /* A stale tail of an older generation can never act. */
    check(!Q2PROX_ModCfgRtNoteCvar(&rt, g2, "cl_maxfps", "60", "300"),
          "a stale generation cannot write a cvar");
    check(!Q2PROX_ModCfgRtNoteBind(&rt, g1, 42, NULL, "+attack"),
          "a stale generation cannot write a bind");
    check(!Q2PROX_ModCfgRtDefer(&rt, g2, "connect example.com"),
          "a stale generation cannot queue a deferred command");
    check_int(Q2PROX_ModCfgRtRestoreCvarCount(&rt), 0,
              "nothing from the stale generation was recorded");

    /* The end marker of a dead generation is a no-op. */
    Q2PROX_ModCfgRtCommit(&rt, g2);
    check(Q2PROX_ModCfgRtIsLive(&rt, g3),
          "an old end marker does not commit the live generation");
    Q2PROX_ModCfgRtCommit(&rt, g3);
    check(!Q2PROX_ModCfgRtIsLive(&rt, g3),
          "after commit the segment may no longer act");
    check(Q2PROX_ModCfgRtHasOverlay(&rt),
          "but the committed overlay is still applied");

    /* A cancelled generation stays dead even for its own end marker. */
    unsigned g4 = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENFFA, 1,
                                       "ffa.cfg");
    Q2PROX_ModCfgRtCancel(&rt, g4);
    check(!Q2PROX_ModCfgRtIsLive(&rt, g4), "a cancelled generation is not live");
    /* CANCELLED is not IDLE: the info command has to tell the player the
     * preset was cancelled by a target switch, not that nothing happened. */
    check_int((int)rt.state, (int)Q2PX_MODCFG_GEN_CANCELLED,
              "a cancelled generation records that it was cancelled");
    Q2PROX_ModCfgRtCommit(&rt, g4);
    check(!Q2PROX_ModCfgRtHasOverlay(&rt),
          "committing a cancelled generation does not resurrect the overlay");
    check(!Q2PROX_ModCfgRtNoteCvar(&rt, g4, "cl_maxfps", "60", "125"),
          "a cancelled generation cannot write");
}

static void test_cvar_layer(void)
{
    q2px_modcfg_rt_t rt;
    const char *base = NULL;

    printf("[cvar overlay]\n");

    Q2PROX_ModCfgRtInit(&rt);
    unsigned g = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                                      "duel.cfg");

    check(Q2PROX_ModCfgRtNoteCvar(&rt, g, "cl_maxfps", "60", "125"),
          "the preset takes ownership of a cvar it writes");
    check(Q2PROX_ModCfgRtCvarBaseline(&rt, "cl_maxfps", &base),
          "an owned cvar reports a baseline to the writer");
    check_str(base, "60", "the writer serialises the baseline, not the overlay");

    /* A second write in the SAME generation must not rebase. */
    check(Q2PROX_ModCfgRtNoteCvar(&rt, g, "cl_maxfps", "125", "250"),
          "the preset may write the same cvar twice");
    check(Q2PROX_ModCfgRtCvarBaseline(&rt, "cl_maxfps", &base),
          "the cvar is still owned");
    check_str(base, "60",
              "the baseline is the value from BEFORE the overlay, not its own");
    check_int(Q2PROX_ModCfgRtRestoreCvarCount(&rt), 1,
              "writing a cvar twice creates one record, not two");

    /* A cvar that did not exist before has a NULL baseline. */
    check(Q2PROX_ModCfgRtNoteCvar(&rt, g, "tdm_hud", NULL, "1"),
          "a cvar the preset invents is owned too");
    check(Q2PROX_ModCfgRtCvarBaseline(&rt, "tdm_hud", &base),
          "the invented cvar is owned");
    check_str(base, NULL, "an invented cvar has no baseline to serialise");

    /* A cvar nobody touched is not the overlay's business. */
    check(!Q2PROX_ModCfgRtCvarBaseline(&rt, "cl_run", &base),
          "an untouched cvar is not overlay-owned");

    /* An explicit later player edit LEAVES the overlay, exactly once. */
    Q2PROX_ModCfgRtCommit(&rt, g);
    Q2PROX_ModCfgRtReleaseCvar(&rt, "cl_maxfps");
    check(!Q2PROX_ModCfgRtCvarBaseline(&rt, "cl_maxfps", &base),
          "after an explicit edit the live value is the persistent one");
    check_int(Q2PROX_ModCfgRtRestoreCvarCount(&rt), 1,
              "the cvar plan restores only the still-owned cvars");
    Q2PROX_ModCfgRtReleaseCvar(&rt, "cl_maxfps");
    check_int(Q2PROX_ModCfgRtRestoreCvarCount(&rt), 1,
              "releasing twice does not corrupt the plan");
    check(Q2PROX_ModCfgRtCvarBaseline(&rt, "tdm_hud", &base),
          "releasing one cvar does not release another");

    /* The rollback plan contains only what is still owned. */
    q2px_modcfg_rt_cvar_restore_t r;
    check(Q2PROX_ModCfgRtRestoreCvar(&rt, 0, &r), "the plan has an entry");
    check_str(r.name, "tdm_hud", "the released cvar is absent from the plan");
    check_str(r.baseline, NULL, "the plan says the cvar must disappear again");
    check(!Q2PROX_ModCfgRtRestoreCvar(&rt, 1, &r), "the plan ends where it ends");

    /* Case-insensitive identity, like the cvar system itself. */
    check(Q2PROX_ModCfgRtCvarBaseline(&rt, "TDM_HUD", &base),
          "cvar ownership matching is case-insensitive");
}

static void test_bind_layer(void)
{
    q2px_modcfg_rt_t rt;
    const char *base = NULL;

    printf("[bind overlay]\n");

    Q2PROX_ModCfgRtInit(&rt);
    unsigned g = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                                      "duel.cfg");

    /* An arbitrary command text must survive verbatim — including a mod
     * command the client knows nothing about. */
    check(Q2PROX_ModCfgRtNoteBind(&rt, g, 10, "+attack", "say_team \"на базе\""),
          "the preset takes ownership of a bind");
    check(Q2PROX_ModCfgRtBindBaseline(&rt, 10, &base), "the bind is owned");
    check_str(base, "+attack", "the writer serialises the user's own bind");

    /* A key that was unbound before has a NULL baseline. */
    check(Q2PROX_ModCfgRtNoteBind(&rt, g, 11, NULL, "weapnext"),
          "a previously unbound key can be taken over");
    check(Q2PROX_ModCfgRtBindBaseline(&rt, 11, &base), "the new bind is owned");
    check_str(base, NULL, "an unbound key restores to unbound");

    /* The preset may UNBIND: overlay value NULL, baseline still remembered. */
    check(Q2PROX_ModCfgRtNoteBind(&rt, g, 12, "+moveup", NULL),
          "the preset may unbind a key");
    check(Q2PROX_ModCfgRtBindBaseline(&rt, 12, &base), "the unbind is owned");
    check_str(base, "+moveup", "an unbind still remembers what to reveal");

    Q2PROX_ModCfgRtCommit(&rt, g);

    /* A later manual bind takes the key out of overlay ownership. */
    Q2PROX_ModCfgRtReleaseBind(&rt, 11);
    check(!Q2PROX_ModCfgRtBindBaseline(&rt, 11, &base),
          "a manually rebound key is no longer overlay-owned");
    check_int(Q2PROX_ModCfgRtRestoreBindCount(&rt), 2,
              "the plan restores only the still-owned keys");

    q2px_modcfg_rt_bind_restore_t r;
    check(Q2PROX_ModCfgRtRestoreBind(&rt, 0, &r), "the bind plan has an entry");
    check_int(r.key, 10, "the plan is ordered by acquisition");
    check_str(r.baseline, "+attack", "the plan reveals the user's bind");
    check(Q2PROX_ModCfgRtRestoreBind(&rt, 1, &r), "the plan has a second entry");
    check_int(r.key, 12, "the released key is skipped");
    check_str(r.baseline, "+moveup", "the unbound key is revealed again");
}

static void test_alias_layer(void)
{
    q2px_modcfg_rt_t rt;

    printf("[alias overlay]\n");

    Q2PROX_ModCfgRtInit(&rt);
    unsigned g = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENFFA, 4,
                                      "ffa.cfg");

    check(Q2PROX_ModCfgRtNoteAlias(&rt, g, "gg", "say gg"),
          "replacing an existing alias is owned");
    check(Q2PROX_ModCfgRtNoteAlias(&rt, g, "rl", NULL),
          "creating a new alias is owned");

    /* Replacing the same alias twice keeps the FIRST body: that is the one
     * the player had before the preset ran. */
    check(Q2PROX_ModCfgRtNoteAlias(&rt, g, "gg", "say something else"),
          "the preset may redefine its own alias");
    check_int(Q2PROX_ModCfgRtRestoreAliasCount(&rt), 2,
              "redefining an alias does not create a second record");

    q2px_modcfg_rt_alias_restore_t r;
    check(Q2PROX_ModCfgRtRestoreAlias(&rt, 0, &r), "the alias plan has an entry");
    check_str(r.name, "gg", "the first alias is planned");
    check_str(r.baseline, "say gg",
              "the body restored is the one from before the preset");
    check(Q2PROX_ModCfgRtRestoreAlias(&rt, 1, &r), "the second alias is planned");
    check_str(r.baseline, NULL, "an invented alias is planned for removal");

    /* A later manual alias becomes the runtime owner and is not rolled back. */
    Q2PROX_ModCfgRtCommit(&rt, g);
    Q2PROX_ModCfgRtReleaseAlias(&rt, "gg");
    check_int(Q2PROX_ModCfgRtRestoreAliasCount(&rt), 1,
              "a manually redefined alias leaves overlay ownership");
    check(Q2PROX_ModCfgRtRestoreAlias(&rt, 0, &r), "the remaining alias is planned");
    check_str(r.name, "rl", "the released alias is absent from the plan");
}

static void test_deferred_queue(void)
{
    q2px_modcfg_rt_t rt;

    printf("[deferred queue]\n");

    Q2PROX_ModCfgRtInit(&rt);
    unsigned g = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                                      "duel.cfg");

    check(Q2PROX_ModCfgRtDefer(&rt, g, "vid_restart"), "a defer is accepted");
    check(Q2PROX_ModCfgRtDefer(&rt, g, "connect example.com"),
          "a second defer is accepted");
    check(Q2PROX_ModCfgRtDefer(&rt, g, "map q2dm1"), "a third defer is accepted");
    check_int(Q2PROX_ModCfgRtDeferredCount(&rt), 3, "all three are queued");
    check_str(Q2PROX_ModCfgRtDeferredLine(&rt, 0), "vid_restart",
              "the queue preserves arrival order (1)");
    check_str(Q2PROX_ModCfgRtDeferredLine(&rt, 1), "connect example.com",
              "the queue preserves arrival order (2)");
    check_str(Q2PROX_ModCfgRtDeferredLine(&rt, 2), "map q2dm1",
              "the queue preserves arrival order (3)");
    check_str(Q2PROX_ModCfgRtDeferredLine(&rt, 3), NULL,
              "the queue ends where it ends");

    /* A commit keeps the queue for the caller to release. */
    Q2PROX_ModCfgRtCommit(&rt, g);
    check_int(Q2PROX_ModCfgRtDeferredCount(&rt), 3,
              "a commit releases the queue rather than dropping it");
    Q2PROX_ModCfgRtClearDeferred(&rt);
    check_int(Q2PROX_ModCfgRtDeferredCount(&rt), 0,
              "the caller clears the queue once it has replayed it");

    /* A cancel throws its own queue away. */
    unsigned g2 = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENFFA, 1,
                                       "ffa.cfg");
    check(Q2PROX_ModCfgRtDefer(&rt, g2, "connect other.example"),
          "the new generation queues its own command");
    Q2PROX_ModCfgRtCancel(&rt, g2);
    check_int(Q2PROX_ModCfgRtDeferredCount(&rt), 0,
              "a cancelled generation discards its deferred queue");

    /* Overflow is reported, never silently dropped. */
    unsigned g3 = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_BASEQ2, 1,
                                       "base.cfg");
    for (int i = 0; i < Q2PX_MODCFG_RT_MAX_DEFER; i++)
        Q2PROX_ModCfgRtDefer(&rt, g3, "map q2dm1");
    check_int(Q2PROX_ModCfgRtDeferredCount(&rt), Q2PX_MODCFG_RT_MAX_DEFER,
              "the queue fills to its limit");
    check(!Q2PROX_ModCfgRtDefer(&rt, g3, "map q2dm2"),
          "one command past the limit is refused");
    check(rt.deferred_overflow, "the overflow is reported to the caller");
}

static void test_deactivate(void)
{
    q2px_modcfg_rt_t rt;
    const char *base = NULL;

    printf("[deactivation]\n");

    Q2PROX_ModCfgRtInit(&rt);
    unsigned g = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                                      "duel.cfg");
    Q2PROX_ModCfgRtNoteCvar(&rt, g, "cl_maxfps", "60", "125");
    Q2PROX_ModCfgRtNoteBind(&rt, g, 10, "+attack", "weapnext");
    Q2PROX_ModCfgRtNoteAlias(&rt, g, "gg", "say gg");
    Q2PROX_ModCfgRtCommit(&rt, g);

    check_int(Q2PROX_ModCfgRtRestoreCvarCount(&rt), 1, "one cvar to restore");
    check_int(Q2PROX_ModCfgRtRestoreBindCount(&rt), 1, "one bind to restore");
    check_int(Q2PROX_ModCfgRtRestoreAliasCount(&rt), 1, "one alias to restore");

    Q2PROX_ModCfgRtDeactivate(&rt);
    check(!Q2PROX_ModCfgRtHasOverlay(&rt), "deactivation drops the overlay");
    check_int(Q2PROX_ModCfgRtRestoreCvarCount(&rt), 0, "the plan is spent");
    check(!Q2PROX_ModCfgRtCvarBaseline(&rt, "cl_maxfps", &base),
          "with no overlay the live value is the persistent one again");
    check(!Q2PROX_ModCfgRtBindBaseline(&rt, 10, &base),
          "with no overlay the bind writer sees the live state again");

    /* Switching profiles: deactivate, then activate a new generation. */
    unsigned g2 = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 2,
                                       "tdm.cfg");
    check(g2 != g, "the new profile is a new generation");
    check(Q2PROX_ModCfgRtNoteCvar(&rt, g2, "cl_maxfps", "60", "300"),
          "the new generation owns the cvar afresh");
    check(Q2PROX_ModCfgRtCvarBaseline(&rt, "cl_maxfps", &base),
          "the new overlay is owned");
    check_str(base, "60",
              "the baseline is the persistent value, not the previous overlay");
    check_int(rt.slot, 2, "the core reports the slot that is actually loaded");
}

static void test_diagnostics(void)
{
    q2px_modcfg_rt_t rt;

    printf("[diagnostics]\n");

    Q2PROX_ModCfgRtInit(&rt);
    unsigned g = Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                                      "duel.cfg");
    check_int(rt.blocked_count, 0, "a fresh generation blocked nothing");
    Q2PROX_ModCfgRtNoteBlocked(&rt, "writeconfig");
    Q2PROX_ModCfgRtNoteBlocked(&rt, "fs_restart");
    check_int(rt.blocked_count, 2, "each refused command is counted");
    check_str(rt.last_blocked, "fs_restart", "the last refusal is named");
    check_str(rt.source, "duel.cfg", "the resolved source is reported");
    check_int((int)rt.target, (int)Q2PX_MODCFG_TARGET_OPENTDM,
              "the generation's target is reported");

    /* The counter is per generation, not per process. */
    Q2PROX_ModCfgRtBegin(&rt, Q2PX_MODCFG_TARGET_OPENFFA, 1, "ffa.cfg");
    check_int(rt.blocked_count, 0,
              "a new generation starts its diagnostics from nothing");
    (void)g;
}

int main(void)
{
    test_policy();
    test_generation_identity();
    test_cvar_layer();
    test_bind_layer();
    test_alias_layer();
    test_deferred_queue();
    test_deactivate();
    test_diagnostics();

    printf("\nQ2PRO-X mod-config runtime overlay: %d asserted, %d failures\n",
           g_checks, g_failures);
    return g_failures ? 1 : 0;
}
