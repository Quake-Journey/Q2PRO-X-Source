/*
 * Q2PRO-X 1.5 — standalone fixture harness for the mod-config preset catalog.
 *
 * Links the PRODUCTION core (src/common/q2prox_modcfg_catalog.c) so the name
 * and path rules, the one-default-per-mod invariant and the versioned inert
 * file format are proven through the same code the client runs.
 *
 * Every case ASSERTS.  A case that only printed would not be a test.
 */

#include "common/q2prox_modcfg_catalog.h"

#include <stdio.h>
#include <stdlib.h>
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
    bool ok = got && want && !strcmp(got, want);
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  FAIL: %s (got \"%s\", want \"%s\")\n",
               what, got ? got : "(null)", want ? want : "(null)");
    }
}

/* ------------------------------------------------------------------ */

static void test_targets(void)
{
    q2px_modcfg_target_t t;

    printf("[targets]\n");
    check_int(Q2PX_MODCFG_TARGET_COUNT, 4, "HF5 supports four targets");
    check_int(Q2PX_MODCFG_TARGET_OPENFFA, 2, "legacy enum identities stay stable");
    check_str(Q2PROX_ModCfgTargetName(Q2PX_MODCFG_TARGET_OPENTDM_X), "opentdm-x", "OpenTDM-X is a distinct target");
    check_str(Q2PROX_ModCfgTargetName(Q2PX_MODCFG_TARGET_BASEQ2), "baseq2",
              "canonical baseq2 spelling");
    check_str(Q2PROX_ModCfgTargetName(Q2PX_MODCFG_TARGET_OPENTDM), "opentdm",
              "canonical opentdm spelling");
    check_str(Q2PROX_ModCfgTargetName(Q2PX_MODCFG_TARGET_OPENFFA), "openffa",
              "canonical openffa spelling");

    check(Q2PROX_ModCfgTargetFromName("OpenTDM", &t)
          && t == Q2PX_MODCFG_TARGET_OPENTDM, "mod id match is case-insensitive");
    check(!Q2PROX_ModCfgTargetFromName("rogue", &t), "an unlisted mod is rejected");

    /* An empty fs_game and the literal baseq2 are ONE identity. */
    check(Q2PROX_ModCfgTargetFromGameDir("", &t)
          && t == Q2PX_MODCFG_TARGET_BASEQ2, "empty fs_game means baseq2");
    check(Q2PROX_ModCfgTargetFromGameDir("baseq2", &t)
          && t == Q2PX_MODCFG_TARGET_BASEQ2, "literal baseq2 is the same identity");
    check(Q2PROX_ModCfgTargetFromGameDir("openffa", &t)
          && t == Q2PX_MODCFG_TARGET_OPENFFA, "fs_game selects its target");

    check_int(Q2PX_MODCFG_FILE_SLOTS, 4, "each mod keeps four file presets");
    check_int(Q2PX_MODCFG_SNAPSHOT_SLOTS, 4,
              "each mod adds four saved-settings snapshots");
    check(!Q2PROX_ModCfgIsSnapshotSlot(4), "slot 4 is still a file preset");
    check(Q2PROX_ModCfgIsSnapshotSlot(5), "slot 5 starts the snapshot column");
    check_int(Q2PROX_ModCfgSnapshotIndex(8), 4,
              "slot 8 is saved-settings snapshot 4");
    check_str(Q2PROX_ModCfgSnapshotPath(5),
              "q2pro-x/modcfg-snapshots/settings-1.cfg",
              "snapshot 1 has a deterministic Q2PRO-X-owned path");
}

static void test_name_rules(void)
{
    char out[Q2PX_MODCFG_NAME_SIZE];

    printf("[name rules]\n");

    check_int(Q2PROX_ModCfgValidateName("Duel", out, sizeof(out)),
              Q2PX_MODCFG_OK, "a plain name is accepted");
    check_str(out, "Duel", "the accepted name is returned verbatim");

    check_int(Q2PROX_ModCfgValidateName("   Duel   ", out, sizeof(out)),
              Q2PX_MODCFG_OK, "surrounding whitespace is trimmed");
    check_str(out, "Duel", "trimming does not touch the interior");
    check_int(Q2PROX_ModCfgValidateName("Two  words", out, sizeof(out)),
              Q2PX_MODCFG_OK, "interior spacing is the user's");
    check_str(out, "Two  words", "interior spacing is preserved");

    /* RU / UTF-8 is a first-class case, not an afterthought. */
    check_int(Q2PROX_ModCfgValidateName("\xd0\x94\xd1\x83\xd1\x8d\xd0\xbb\xd1\x8c",
                                        out, sizeof(out)),
              Q2PX_MODCFG_OK, "a Russian name is accepted");

    check_int(Q2PROX_ModCfgValidateName("", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_EMPTY, "an empty name is rejected");
    check_int(Q2PROX_ModCfgValidateName("   ", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_EMPTY, "a whitespace-only name is rejected");
    check_int(Q2PROX_ModCfgValidateName("a\nb", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_CHARS, "a newline is rejected");
    check_int(Q2PROX_ModCfgValidateName("a\rb", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_CHARS, "a carriage return is rejected");
    check_int(Q2PROX_ModCfgValidateName("a\tb", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_CHARS, "an interior tab is rejected");
    check_int(Q2PROX_ModCfgValidateName("a\x01" "b", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_CHARS, "a control character is rejected");

    /* Invalid UTF-8 must fail closed, not be stored as mojibake. */
    check_int(Q2PROX_ModCfgValidateName("\xff\xfe", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_CHARS, "invalid UTF-8 is rejected");
    check_int(Q2PROX_ModCfgValidateName("\xc0\xaf", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_CHARS, "an overlong UTF-8 form is rejected");
    check_int(Q2PROX_ModCfgValidateName("\xed\xa0\x80", out, sizeof(out)),
              Q2PX_MODCFG_ERR_NAME_CHARS, "a UTF-8 surrogate is rejected");

    /* Length is an ERROR, never a silent truncation. */
    {
        char long_ascii[64];
        memset(long_ascii, 'x', sizeof(long_ascii));
        long_ascii[48] = 0;
        check_int(Q2PROX_ModCfgValidateName(long_ascii, out, sizeof(out)),
                  Q2PX_MODCFG_OK, "exactly 48 characters is allowed");
        long_ascii[49] = 0;
        memset(long_ascii, 'x', 49);
        check_int(Q2PROX_ModCfgValidateName(long_ascii, out, sizeof(out)),
                  Q2PX_MODCFG_ERR_NAME_LONG, "49 characters is rejected");
    }
    {
        /* 96 Cyrillic letters = 192 bytes: under no character limit could it
         * pass the byte limit. */
        char long_utf8[256];
        size_t o = 0;
        for (int i = 0; i < 96; i++) {
            long_utf8[o++] = (char)0xd0;
            long_utf8[o++] = (char)0x94;
        }
        long_utf8[o] = 0;
        check_int(Q2PROX_ModCfgValidateName(long_utf8, out, sizeof(out)),
                  Q2PX_MODCFG_ERR_NAME_LONG, "an over-long UTF-8 name is rejected");
    }
}

static void test_path_rules(void)
{
    char out[Q2PX_MODCFG_PATH_SIZE];

    printf("[path rules]\n");

    check_int(Q2PROX_ModCfgValidatePath("duel.cfg", out, sizeof(out)),
              Q2PX_MODCFG_OK, "a plain cfg name is accepted");
    check_str(out, "duel.cfg", "the normalised path is returned");
    check_int(Q2PROX_ModCfgValidatePath("configs/duel.cfg", out, sizeof(out)),
              Q2PX_MODCFG_OK, "a nested safe path is accepted");
    check_str(out, "configs/duel.cfg", "separators are normalised forward");
    check_int(Q2PROX_ModCfgValidatePath("configs\\duel.cfg", out, sizeof(out)),
              Q2PX_MODCFG_OK, "a backslash separator is accepted");
    check_str(out, "configs/duel.cfg", "backslashes normalise to forward slashes");

    /* The extension is deliberately NOT restricted: real profiles use .sln. */
    check_int(Q2PROX_ModCfgValidatePath("alias.sln", out, sizeof(out)),
              Q2PX_MODCFG_OK, "a custom extension is accepted");
    check_int(Q2PROX_ModCfgValidatePath("profile", out, sizeof(out)),
              Q2PX_MODCFG_OK, "an extensionless name is accepted");

    static const char *unsafe[] = {
        "/etc/passwd", "\\windows\\system32", "C:/x.cfg", "c:x.cfg",
        "//server/share/x.cfg", "\\\\server\\share\\x.cfg",
        "../duel.cfg", "configs/../../duel.cfg", "./duel.cfg",
        "configs/./duel.cfg", "..", ".",
        "duel.cfg:stream", "a<b.cfg", "a>b.cfg", "a|b.cfg", "a\"b.cfg",
        "a*b.cfg", "a?b.cfg", "a\x01" "b.cfg",
        NULL
    };
    for (int i = 0; unsafe[i]; i++) {
        q2px_modcfg_result_t r =
            Q2PROX_ModCfgValidatePath(unsafe[i], out, sizeof(out));
        check(r == Q2PX_MODCFG_ERR_PATH_UNSAFE || r == Q2PX_MODCFG_ERR_PATH_EMPTY,
              unsafe[i]);
    }

    check_int(Q2PROX_ModCfgValidatePath("", out, sizeof(out)),
              Q2PX_MODCFG_ERR_PATH_EMPTY, "an empty path is rejected");
    check_int(Q2PROX_ModCfgValidatePath("   ", out, sizeof(out)),
              Q2PX_MODCFG_ERR_PATH_EMPTY, "a whitespace-only path is rejected");

    /* Must fit MAX_QPATH INCLUDING the terminator, and never be truncated. */
    {
        char longp[256];
        memset(longp, 'a', sizeof(longp));
        longp[Q2PX_MODCFG_MAX_PATH - 1] = 0;         /* 63 chars + NUL = 64 */
        check_int(Q2PROX_ModCfgValidatePath(longp, out, sizeof(out)),
                  Q2PX_MODCFG_OK, "a path of exactly MAX_QPATH-1 fits");
        memset(longp, 'a', sizeof(longp));
        longp[Q2PX_MODCFG_MAX_PATH] = 0;             /* 64 chars: no room   */
        check_int(Q2PROX_ModCfgValidatePath(longp, out, sizeof(out)),
                  Q2PX_MODCFG_ERR_PATH_LONG, "one character too long is rejected");
        check_str(out, "", "a rejected path returns nothing, never a prefix");

        /* The MAX_QPATH rule must be the LENGTH rule, not an accident of the
         * caller's buffer: a generous buffer must not let it through. */
        char big[256];
        check_int(Q2PROX_ModCfgValidatePath(longp, big, sizeof(big)),
                  Q2PX_MODCFG_ERR_PATH_LONG,
                  "the MAX_QPATH limit holds even with a large output buffer");
    }
}

static void test_catalog_mutations(void)
{
    q2px_modcfg_catalog_t cat;
    printf("[catalog mutations]\n");

    Q2PROX_ModCfgInit(&cat);
    check(Q2PROX_ModCfgInvariantsHold(&cat), "an empty catalog is valid");
    check_int(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot, 0,
              "a fresh mod has no default");

    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                                   "Duel", "duel.cfg"),
              Q2PX_MODCFG_OK, "a slot can be configured");
    check(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].slots[0].configured,
          "the slot is marked configured");

    /* Duplicate display names are refused within one mod, case-insensitively. */
    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2,
                                   "duel", "other.cfg"),
              Q2PX_MODCFG_ERR_NAME_DUPLICATE,
              "a duplicate name in the same mod is refused");
    /* ...but the same name in a DIFFERENT mod is fine. */
    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENFFA, 1,
                                   "Duel", "duel.cfg"),
              Q2PX_MODCFG_OK, "the same name in another mod is allowed");

    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2,
                                   "TDM", "tdm.cfg"),
              Q2PX_MODCFG_OK, "a second slot can be configured");

    /* Slot range is enforced by the model, not by the UI. */
    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 0,
                                   "X", "x.cfg"),
              Q2PX_MODCFG_ERR_SLOT, "slot 0 is rejected");
    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 9,
                                   "X", "x.cfg"),
              Q2PX_MODCFG_ERR_SLOT, "slot 9 is rejected");

    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 5,
                                   "My current setup",
                                   Q2PROX_ModCfgSnapshotPath(5)),
              Q2PX_MODCFG_OK, "the first saved-settings slot is configurable");
    check_int(Q2PROX_ModCfgSetDefault(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 5),
              Q2PX_MODCFG_OK,
              "a saved-settings snapshot can be the one mod default");
    check_int(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot, 5,
              "the default identity spans both columns");

    /* Rename changes only the name. */
    check_int(Q2PROX_ModCfgRenameSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                                      "Duel 1v1"),
              Q2PX_MODCFG_OK, "a configured slot can be renamed");
    check_str(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].slots[0].path, "duel.cfg",
              "renaming does not change the path");
    check_int(Q2PROX_ModCfgRenameSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                                      "Duel 1v1"),
              Q2PX_MODCFG_OK, "renaming a slot to its own name is allowed");
    check_int(Q2PROX_ModCfgRenameSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 1, "tdm"),
              Q2PX_MODCFG_ERR_NAME_DUPLICATE,
              "renaming onto another slot's name is refused");
    check_int(Q2PROX_ModCfgRenameSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 3, "X"),
              Q2PX_MODCFG_ERR_NOT_CONFIGURED, "an empty slot cannot be renamed");

    /* Default: exactly zero or one, and never an empty slot. */
    check_int(Q2PROX_ModCfgSetDefault(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 3),
              Q2PX_MODCFG_ERR_NOT_CONFIGURED,
              "an empty slot cannot become the default");
    check_int(Q2PROX_ModCfgSetDefault(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 1),
              Q2PX_MODCFG_OK, "a configured slot can become the default");
    check_int(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot, 1,
              "the default is recorded");
    check_int(Q2PROX_ModCfgSetDefault(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2),
              Q2PX_MODCFG_OK, "the default can be reassigned");
    check_int(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot, 2,
              "assignment REPLACES, so there is still exactly one default");
    check(Q2PROX_ModCfgInvariantsHold(&cat), "invariants hold after reassignment");
    check_int(Q2PROX_ModCfgSetDefault(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 0),
              Q2PX_MODCFG_OK, "the default can be cleared");
    check_int(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot, 0,
              "no default remains");

    /* Deleting the default turns automatic loading off for that mod. */
    check_int(Q2PROX_ModCfgSetDefault(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2),
              Q2PX_MODCFG_OK, "default set again");
    check_int(Q2PROX_ModCfgClearSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2),
              Q2PX_MODCFG_OK, "the default slot can be deleted");
    check_int(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot, 0,
              "deleting the default clears the default, never dangles");
    check(Q2PROX_ModCfgInvariantsHold(&cat), "invariants hold after deletion");
    check_int(Q2PROX_ModCfgClearSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2),
              Q2PX_MODCFG_ERR_NOT_CONFIGURED,
              "deleting an already empty slot is refused");

    /* Editing one slot never touches another. */
    check_str(cat.targets[Q2PX_MODCFG_TARGET_OPENFFA].slots[0].name, "Duel",
              "another mod's slot is untouched throughout");
    check_str(cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].slots[0].name, "Duel 1v1",
              "the sibling slot is untouched throughout");

    /* A rejected edit changes nothing at all. */
    unsigned rev = cat.revision;
    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 4,
                                   "Bad", "../escape.cfg"),
              Q2PX_MODCFG_ERR_PATH_UNSAFE, "an unsafe path is refused");
    check(!cat.targets[Q2PX_MODCFG_TARGET_OPENTDM].slots[3].configured,
          "a refused edit does not create the slot");
    check_int((int)cat.revision, (int)rev,
              "a refused edit does not bump the revision");
}

static void test_file_format(void)
{
    q2px_modcfg_catalog_t cat, back;
    const char *why = NULL;
    char buf[8192];

    printf("[file format]\n");

    Q2PROX_ModCfgInit(&cat);
    Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 1,
                         "\xd0\x94\xd1\x83\xd1\x8d\xd0\xbb\xd1\x8c",
                         "configs/duel.cfg");
    Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2, "TDM", "tdm.sln");
    Q2PROX_ModCfgSetDefault(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2);
    Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_BASEQ2, 4, "Practice",
                         "practice.cfg");
    Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_BASEQ2, 8, "My setup 4",
                         Q2PROX_ModCfgSnapshotPath(8));

    size_t need = Q2PROX_ModCfgRender(&cat, NULL, 0);
    check(need > 0 && need < sizeof(buf), "the catalog renders");
    Q2PROX_ModCfgRender(&cat, buf, sizeof(buf));
    check(strstr(buf, Q2PX_MODCFG_HEADER) == buf,
          "the rendered catalog starts with its header");
    check(strstr(buf, "q2prox_modcfg_version 1") != NULL,
          "the format version is recorded");
    check(strstr(buf, "q2prox_modcfg_default opentdm 2") != NULL,
          "the default is recorded");
    /* Metadata only: no config CONTENT is ever copied in. */
    check(strstr(buf, "bind ") == NULL && strstr(buf, "set ") == NULL,
          "the catalog stores metadata only, never the config contents");

    check_int(Q2PROX_ModCfgParse(buf, strlen(buf), &back, &why),
              Q2PX_MODCFG_OK, "the rendered catalog parses back");
    check_str(back.targets[Q2PX_MODCFG_TARGET_OPENTDM].slots[0].name,
              "\xd0\x94\xd1\x83\xd1\x8d\xd0\xbb\xd1\x8c",
              "a Russian name round-trips");
    check_str(back.targets[Q2PX_MODCFG_TARGET_OPENTDM].slots[0].path,
              "configs/duel.cfg", "a nested path round-trips");
    check_int(back.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot, 2,
              "the default round-trips");
    check_str(back.targets[Q2PX_MODCFG_TARGET_BASEQ2].slots[3].name, "Practice",
              "a slot in another mod round-trips");
    check_str(back.targets[Q2PX_MODCFG_TARGET_BASEQ2].slots[7].name,
              "My setup 4", "a saved-settings slot round-trips");

    /* A default record that appears BEFORE its slot record must still work. */
    const char *reordered =
        Q2PX_MODCFG_HEADER "\n"
        "q2prox_modcfg_version 1\n"
        "q2prox_modcfg_default opentdm 1\n"
        "q2prox_modcfg_slot opentdm 1 \"Duel\" \"duel.cfg\"\n";
    check_int(Q2PROX_ModCfgParse(reordered, strlen(reordered), &back, &why),
              Q2PX_MODCFG_OK, "a default record before its slot is accepted");

    /* FAIL CLOSED for every malformed shape. */
    static const struct { const char *text; const char *what; } bad[] = {
        { Q2PX_MODCFG_HEADER "\nq2prox_modcfg_version 2\n",
          "an unsupported version is rejected" },
        { Q2PX_MODCFG_HEADER "\nq2prox_modcfg_slot opentdm 1 \"A\" \"a.cfg\"\n",
          "a record before the version is rejected" },
        { "q2prox_modcfg_version 1\nq2prox_modcfg_unknown x\n",
          "an unknown keyword is rejected" },
        { "q2prox_modcfg_version 1\nq2prox_modcfg_slot rogue 1 \"A\" \"a.cfg\"\n",
          "an unknown mod is rejected" },
        { "q2prox_modcfg_version 1\nq2prox_modcfg_slot opentdm 9 \"A\" \"a.cfg\"\n",
          "an out-of-range slot is rejected" },
        { "q2prox_modcfg_version 1\n"
          "q2prox_modcfg_slot opentdm 1 \"A\" \"a.cfg\"\n"
          "q2prox_modcfg_slot opentdm 1 \"B\" \"b.cfg\"\n",
          "a duplicate slot record is rejected" },
        { "q2prox_modcfg_version 1\n"
          "q2prox_modcfg_slot opentdm 1 \"A\" \"a.cfg\"\n"
          "q2prox_modcfg_slot opentdm 2 \"B\" \"b.cfg\"\n"
          "q2prox_modcfg_default opentdm 1\n"
          "q2prox_modcfg_default opentdm 2\n",
          "two defaults for one mod are rejected" },
        { "q2prox_modcfg_version 1\nq2prox_modcfg_default opentdm 1\n",
          "a default pointing at an empty slot is rejected" },
        { "q2prox_modcfg_version 1\n"
          "q2prox_modcfg_slot opentdm 1 \"A\" \"../escape.cfg\"\n",
          "a stored unsafe path rejects the whole file" },
        { "q2prox_modcfg_version 1\n"
          "q2prox_modcfg_slot opentdm 1 \"\" \"a.cfg\"\n",
          "a stored empty name rejects the whole file" },
        { "q2prox_modcfg_version 1\nq2prox_modcfg_slot opentdm 1 \"A\"\n",
          "a truncated slot record is rejected" },
        { "q2prox_modcfg_version 1\n"
          "q2prox_modcfg_slot opentdm 1 \"A\" \"a.cfg\" extra\n",
          "trailing junk on a record is rejected" },
        { NULL, NULL }
    };
    for (int i = 0; bad[i].text; i++) {
        check_int(Q2PROX_ModCfgParse(bad[i].text, strlen(bad[i].text),
                                     &back, &why),
                  Q2PX_MODCFG_ERR_FORMAT, bad[i].what);
    }

    /* Binary input is refused outright. */
    {
        char bin[64];
        int n = snprintf(bin, sizeof(bin), "q2prox_modcfg_version 1\n");
        bin[n] = 0;
        bin[n + 1] = 'x';
        check_int(Q2PROX_ModCfgParse(bin, (size_t)n + 2, &back, &why),
                  Q2PX_MODCFG_ERR_FORMAT, "binary catalog data is rejected");
    }

    /* Comments and blank lines are ordinary content. */
    const char *with_comments =
        Q2PX_MODCFG_HEADER "\n"
        "\n"
        "// a note the player added\n"
        "q2prox_modcfg_version 1\n"
        "\n"
        "q2prox_modcfg_slot baseq2 1 \"Practice\" \"practice.cfg\"\n";
    check_int(Q2PROX_ModCfgParse(with_comments, strlen(with_comments),
                                 &back, &why),
              Q2PX_MODCFG_OK, "comments and blank lines are accepted");
    check(back.targets[Q2PX_MODCFG_TARGET_BASEQ2].slots[0].configured,
          "the slot after a comment is read");

    /* A name containing a quote survives the escape/unescape round trip. */
    Q2PROX_ModCfgInit(&cat);
    check_int(Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENFFA, 3,
                                   "say \"gg\"", "gg.cfg"),
              Q2PX_MODCFG_OK, "a name with quotes is accepted");
    Q2PROX_ModCfgRender(&cat, buf, sizeof(buf));
    check_int(Q2PROX_ModCfgParse(buf, strlen(buf), &back, &why),
              Q2PX_MODCFG_OK, "a quoted name still parses back");
    check_str(back.targets[Q2PX_MODCFG_TARGET_OPENFFA].slots[2].name,
              "say \"gg\"", "the quoted name round-trips exactly");
}

/* ------------------------------------------------------------------ */
/* Storage: the SAME injected seam the migration transaction uses       */
/* ------------------------------------------------------------------ */

/* A tiny in-memory filesystem so every stage can be failed on demand
 * without touching a real disk or the player's files. */

#define MFS_MAX 8

typedef struct {
    char path[64];
    char *data;
    size_t len;
    bool present;
} mfs_file_t;

typedef struct {
    mfs_file_t f[MFS_MAX];
    int fail_write;      /* fail write_file      */
    int fail_read_back;  /* fail the read-BACK   */
    int fail_rotate;
    int fail_replace;
    int corrupt_temp;    /* rewrite temp bytes after the write            */
    int translate_lf;    /* text-mode backend: every LF becomes CRLF       */
    int truncate_temp;   /* drop the last byte of the temp after writing  */
    int writes, removes, rotates, replaces;
    char last_log[192];
} mfs_t;

static mfs_file_t *mfs_find(mfs_t *fs, const char *path, bool create)
{
    for (int i = 0; i < MFS_MAX; i++)
        if (fs->f[i].path[0] && !strcmp(fs->f[i].path, path))
            return &fs->f[i];
    if (!create)
        return NULL;
    for (int i = 0; i < MFS_MAX; i++)
        if (!fs->f[i].path[0]) {
            snprintf(fs->f[i].path, sizeof(fs->f[i].path), "%s", path);
            return &fs->f[i];
        }
    return NULL;
}

static q2px_cfg_io_t mfs_read(void *ud, const char *path, char **out, size_t *out_len)
{
    mfs_t *fs = ud;
    mfs_file_t *f = mfs_find(fs, path, false);

    *out = NULL;
    *out_len = 0;
    if (!f || !f->present)
        return Q2PX_CFG_IO_MISSING;
    if (fs->fail_read_back && strstr(path, ".tmp"))
        return Q2PX_CFG_IO_FAIL;
    char *buf = malloc(f->len + 1);
    if (!buf)
        return Q2PX_CFG_IO_FAIL;
    memcpy(buf, f->data, f->len);
    buf[f->len] = 0;
    *out = buf;
    *out_len = f->len;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t mfs_write(void *ud, const char *path, const char *data, size_t len)
{
    mfs_t *fs = ud;

    if (fs->fail_write)
        return Q2PX_CFG_IO_FAIL;
    mfs_file_t *f = mfs_find(fs, path, true);
    if (!f)
        return Q2PX_CFG_IO_FAIL;
    free(f->data);
    if (fs->truncate_temp && len)
        len--;                            /* a short write, as on a full disk */
    if (fs->translate_lf) {
        /* Exactly what a text-mode handle does on Windows.  The commit must
         * notice, because a backend that rewrites our bytes cannot be trusted
         * to have written the rest of them faithfully either. */
        size_t extra = 0;
        for (size_t i = 0; i < len; i++)
            if (data[i] == 10)
                extra++;
        f->data = malloc(len + extra + 1);
        size_t o = 0;
        for (size_t i = 0; i < len; i++) {
            if (data[i] == 10)
                f->data[o++] = 13;
            f->data[o++] = data[i];
        }
        f->data[o] = 0;
        f->len = o;
        f->present = true;
        fs->writes++;
        return Q2PX_CFG_IO_OK;
    }
    f->data = malloc(len + 1);
    memcpy(f->data, data, len);
    f->data[len] = 0;
    f->len = len;
    f->present = true;
    if (fs->corrupt_temp && len > 4)
        f->data[len / 2] = '\x01';        /* torn bytes the parser must catch */
    fs->writes++;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t mfs_replace(void *ud, const char *from, const char *to)
{
    mfs_t *fs = ud;

    if (fs->fail_replace)
        return Q2PX_CFG_IO_FAIL;
    mfs_file_t *a = mfs_find(fs, from, false);
    if (!a || !a->present)
        return Q2PX_CFG_IO_FAIL;
    mfs_file_t *b = mfs_find(fs, to, true);
    if (!b)
        return Q2PX_CFG_IO_FAIL;
    free(b->data);
    b->data = a->data;
    b->len = a->len;
    b->present = true;
    a->data = NULL;
    a->len = 0;
    a->present = false;
    fs->replaces++;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t mfs_remove(void *ud, const char *path)
{
    mfs_t *fs = ud;
    mfs_file_t *f = mfs_find(fs, path, false);

    fs->removes++;
    if (!f || !f->present)
        return Q2PX_CFG_IO_MISSING;
    free(f->data);
    f->data = NULL;
    f->len = 0;
    f->present = false;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t mfs_rotate(void *ud, const char *path)
{
    mfs_t *fs = ud;
    char bak[64];

    (void)path;
    if (fs->fail_rotate)
        return Q2PX_CFG_IO_FAIL;
    mfs_file_t *f = mfs_find(fs, path, false);
    fs->rotates++;
    if (!f || !f->present)
        return Q2PX_CFG_IO_OK;            /* nothing to rotate on first save */
    snprintf(bak, sizeof(bak), "%s.bak", path);
    mfs_file_t *b = mfs_find(fs, bak, true);
    free(b->data);
    b->data = malloc(f->len + 1);
    memcpy(b->data, f->data, f->len);
    b->data[f->len] = 0;
    b->len = f->len;
    b->present = true;
    return Q2PX_CFG_IO_OK;
}

static void mfs_log(void *ud, int severity, const char *message)
{
    mfs_t *fs = ud;

    (void)severity;
    snprintf(fs->last_log, sizeof(fs->last_log), "%s", message);
}

static void mfs_free(mfs_t *fs)
{
    for (int i = 0; i < MFS_MAX; i++)
        free(fs->f[i].data);
    memset(fs, 0, sizeof(*fs));
}

static void mfs_init(mfs_t *fs, q2px_cfg_storage_t *st)
{
    memset(fs, 0, sizeof(*fs));
    memset(st, 0, sizeof(*st));
    st->ud = fs;
    st->read_file = mfs_read;
    st->write_file = mfs_write;
    st->replace_file = mfs_replace;
    st->remove_file = mfs_remove;
    st->rotate_backups = mfs_rotate;
    st->log = mfs_log;
}

#define CAT_PATH "baseq2/q2pro-x/mod_config_presets.cfg"
#define CAT_TEMP "baseq2/q2pro-x/mod_config_presets.tmp"

/* Tolerant accessors: a test must report a clean FAIL when a stage did not
 * produce the file it should have, never crash on a missing entry. */
static bool mfs_present(mfs_t *fs, const char *path)
{
    mfs_file_t *f = mfs_find(fs, path, false);
    return f && f->present;
}

static size_t mfs_len(mfs_t *fs, const char *path)
{
    mfs_file_t *f = mfs_find(fs, path, false);
    return f && f->present ? f->len : 0;
}

static void mfs_put(mfs_t *fs, const char *path, const char *text)
{
    mfs_file_t *f = mfs_find(fs, path, true);
    free(f->data);
    f->len = strlen(text);
    f->data = malloc(f->len + 1);
    memcpy(f->data, text, f->len + 1);
    f->present = true;
}

static void test_storage(void)
{
    mfs_t fs;
    q2px_cfg_storage_t st;
    q2px_modcfg_catalog_t cat, back;
    q2px_modcfg_commit_report_t rep;
    const char *why = NULL;

    printf("[storage]\n");

    /* A missing catalog is the normal first-run state, not an error. */
    mfs_init(&fs, &st);
    check_int(Q2PROX_ModCfgLoad(&st, CAT_PATH, &back, &why), Q2PX_MODCFG_OK,
              "a missing presets file loads as the empty catalog");
    check(!back.targets[Q2PX_MODCFG_TARGET_BASEQ2].slots[0].configured,
          "the empty catalog has no configured slot");

    /* Round trip through the real commit path. */
    Q2PROX_ModCfgInit(&cat);
    Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2, "Дуэль", "duel.cfg");
    Q2PROX_ModCfgSetDefault(&cat, Q2PX_MODCFG_TARGET_OPENTDM, 2);
    check_int(Q2PROX_ModCfgCommit(&st, CAT_PATH, CAT_TEMP, &cat, false, &rep, &why),
              Q2PX_MODCFG_OK, "the first save commits");
    check(rep.target_replaced, "the target was replaced");
    check(!mfs_present(&fs, CAT_TEMP),
          "the temp file does not survive a successful commit");
    check(mfs_present(&fs, CAT_PATH), "the catalog file now exists");
    check_int(Q2PROX_ModCfgLoad(&st, CAT_PATH, &back, &why), Q2PX_MODCFG_OK,
              "the committed file loads back");
    check_str(back.targets[Q2PX_MODCFG_TARGET_OPENTDM].slots[1].name, "Дуэль",
              "the Russian display name survived the round trip");
    check_int(back.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot, 2,
              "the default survived the round trip");

    /* Read-only: plan only.  No temp, no backup, no bytes, old file intact. */
    size_t before_len = mfs_len(&fs, CAT_PATH);
    int writes_before = fs.writes, rotates_before = fs.rotates;
    Q2PROX_ModCfgSetSlot(&cat, Q2PX_MODCFG_TARGET_OPENFFA, 1, "FFA", "ffa.cfg");
    check_int(Q2PROX_ModCfgCommit(&st, CAT_PATH, CAT_TEMP, &cat, true, &rep, &why),
              Q2PX_MODCFG_ERR_READONLY,
              "a read-only process refuses to commit the catalog");
    check_int(fs.writes, writes_before, "read-only wrote no temp file");
    check_int(fs.rotates, rotates_before, "read-only rotated no backup");
    check(!rep.temp_written && !rep.target_replaced && !rep.backup_created,
          "the read-only report claims nothing was done");
    check_int((int)mfs_len(&fs, CAT_PATH), (int)before_len,
              "the old catalog bytes are untouched under read-only");

    /* Every failure stage leaves the previously committed bytes in place. */
    struct { const char *what; int *flag; q2px_modcfg_result_t want; } stages[] = {
        { "the temp write fails",       &fs.fail_write,     Q2PX_MODCFG_ERR_STORAGE },
        { "the read-back fails",        &fs.fail_read_back, Q2PX_MODCFG_ERR_STORAGE },
        { "the temp is corrupted",      &fs.corrupt_temp,   Q2PX_MODCFG_ERR_FORMAT  },
        { "the backend rewrites LF as CRLF", &fs.translate_lf, Q2PX_MODCFG_ERR_FORMAT },
        { "the temp is short-written",  &fs.truncate_temp,  Q2PX_MODCFG_ERR_FORMAT  },
        { "the backup rotation fails",  &fs.fail_rotate,    Q2PX_MODCFG_ERR_STORAGE },
        { "the atomic replace fails",   &fs.fail_replace,   Q2PX_MODCFG_ERR_STORAGE },
    };
    for (size_t i = 0; i < sizeof(stages) / sizeof(stages[0]); i++) {
        char what[160];
        size_t keep_len = mfs_len(&fs, CAT_PATH);
        char *keep = malloc(keep_len + 1);
        mfs_file_t *live = mfs_find(&fs, CAT_PATH, false);
        if (live && live->present)
            memcpy(keep, live->data, keep_len + 1);
        else
            keep[0] = 0;

        *stages[i].flag = 1;
        q2px_modcfg_result_t r = Q2PROX_ModCfgCommit(&st, CAT_PATH, CAT_TEMP,
                                                     &cat, false, &rep, &why);
        *stages[i].flag = 0;

        snprintf(what, sizeof(what), "%s -> commit is refused", stages[i].what);
        check_int(r, stages[i].want, what);

        live = mfs_find(&fs, CAT_PATH, false);
        snprintf(what, sizeof(what), "%s -> the live catalog is unchanged",
                 stages[i].what);
        check(live && live->present && live->len == keep_len
              && !memcmp(live->data, keep, keep_len), what);

        snprintf(what, sizeof(what), "%s -> no temp file is left behind",
                 stages[i].what);
        check(!mfs_present(&fs, CAT_TEMP), what);

        check_int(Q2PROX_ModCfgLoad(&st, CAT_PATH, &back, &why), Q2PX_MODCFG_OK,
                  "the survivor still parses after the failed stage");
        free(keep);
    }

    /* A malformed catalog on disk keeps the caller's last good state. */
    Q2PROX_ModCfgInit(&back);
    Q2PROX_ModCfgSetSlot(&back, Q2PX_MODCFG_TARGET_BASEQ2, 1, "Keep", "keep.cfg");
    mfs_put(&fs, CAT_PATH, "q2prox_modcfg_version 1\nq2prox_modcfg_slot nosuchmod 1 \"x\" \"x.cfg\"\n");
    check_int(Q2PROX_ModCfgLoad(&st, CAT_PATH, &back, &why),
              Q2PX_MODCFG_ERR_FORMAT, "a malformed catalog fails closed");
    check_str(back.targets[Q2PX_MODCFG_TARGET_BASEQ2].slots[0].name, "Keep",
              "a malformed catalog does not clobber the loaded state");

    /* A future format version is refused rather than half-read. */
    mfs_put(&fs, CAT_PATH, "q2prox_modcfg_version 99\n");
    check_int(Q2PROX_ModCfgLoad(&st, CAT_PATH, &back, &why),
              Q2PX_MODCFG_ERR_FORMAT, "a future catalog version is refused");

    mfs_free(&fs);
}

static void test_hf4_migration(void)
{
    const char *old="q2prox_modcfg_version 1\n"
        "q2prox_modcfg_slot baseq2 1 \"Solo\" \"solo.cfg\"\n"
        "q2prox_modcfg_slot opentdm 2 \"Duel\" \"duel.cfg\"\n"
        "q2prox_modcfg_default opentdm 2\n"
        "q2prox_modcfg_slot openffa 3 \"FFA\" \"ffa.cfg\"\n";
    q2px_modcfg_catalog_t c,back; const char *why=NULL; char rendered[32768];
    check_int(Q2PROX_ModCfgParse(old,strlen(old),&c,&why),Q2PX_MODCFG_OK,"HF4 three-target catalogue loads");
    check_str(c.targets[Q2PX_MODCFG_TARGET_OPENTDM].slots[1].name,"Duel","migration preserves names");
    check_int(c.targets[Q2PX_MODCFG_TARGET_OPENTDM].default_slot,2,"migration preserves default");
    check(!c.targets[Q2PX_MODCFG_TARGET_OPENTDM_X].slots[0].configured,"new mod starts empty");
    Q2PROX_ModCfgSetSlot(&c,Q2PX_MODCFG_TARGET_OPENTDM_X,1,"Bots","bots.cfg");
    Q2PROX_ModCfgRender(&c,rendered,sizeof(rendered));
    check_int(Q2PROX_ModCfgParse(rendered,strlen(rendered),&back,&why),Q2PX_MODCFG_OK,"four-target roundtrip loads");
    check_str(back.targets[Q2PX_MODCFG_TARGET_OPENFFA].slots[2].path,"ffa.cfg","old FFA path survives new mod save");
    check_str(back.targets[Q2PX_MODCFG_TARGET_OPENTDM_X].slots[0].path,"bots.cfg","new mod roundtrips separately");
}

int main(void)
{
    test_targets();
    test_hf4_migration();
    test_name_rules();
    test_path_rules();
    test_catalog_mutations();
    test_file_format();
    test_storage();

    printf("\nQ2PRO-X mod-config catalog: %d asserted, %d failures\n",
           g_checks, g_failures);
    return g_failures ? 1 : 0;
}
