#include "common/q2prox_snake_life.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef enum {
    FIXTURE_FLAT,
    FIXTURE_LEDGE,
    FIXTURE_STEP,
    FIXTURE_DEEP_DROP,
    /* A solid vertical wall at x=10 with an ordinary floor continuing behind
     * it.  The support probe intentionally sees that floor, exactly like a
     * downward-only BSP support query; horizontal clearance must be a separate
     * part of the movement contract. */
    FIXTURE_WALL_WITH_FLOOR_BEHIND
} fixture_kind_t;

typedef struct {
    fixture_kind_t kind;
} fixture_t;

static int failures;

static void expect_(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        failures++;
    }
}

static bool fixture_probe_(void *opaque, float x, float y, float reference_z,
                           float max_step_up, float max_drop,
                           q2px_snake_support_t *out)
{
    fixture_t *fixture = (fixture_t *)opaque;
    (void)y;
    float z;

    if (fixture->kind == FIXTURE_FLAT
     || fixture->kind == FIXTURE_WALL_WITH_FLOOR_BEHIND) {
        z = 0.0f;
    } else if (x <= 10.0f) {
        z = 0.0f;
    } else if (fixture->kind == FIXTURE_STEP) {
        z = -16.0f;
    } else if (fixture->kind == FIXTURE_DEEP_DROP) {
        z = -64.0f;
    } else {
        return false;
    }

    float dz = z - reference_z;
    if (dz > max_step_up || dz < -max_drop)
        return false;
    out->z = z;
    out->normal[0] = 0.0f;
    out->normal[1] = 0.0f;
    out->normal[2] = 1.0f;
    out->face = x <= 10.0f ? 1 : 2;
    return true;
}

static bool fixture_clear_(void *opaque,
                           float from_x, float from_y, float from_z,
                           float to_x, float to_y, float to_z,
                           float body_radius)
{
    fixture_t *fixture = (fixture_t *)opaque;
    (void)from_y; (void)from_z; (void)to_y; (void)to_z;
    if (fixture->kind != FIXTURE_WALL_WITH_FLOOR_BEHIND)
        return true;
    float margin = fminf(fmaxf(body_radius * 0.18f, 0.1f), 1.0f);
    return !((from_x < 10.0f && to_x + margin >= 10.0f)
          || (from_x > 10.0f && to_x - margin <= 10.0f));
}

static void test_solid_wall_blocks_floor_motion_(void)
{
    fixture_t fixture = { FIXTURE_WALL_WITH_FLOOR_BEHIND };
    q2px_snake_life_t life;
    Q2PX_SnakeLife_Init(&life, 5.0f, 0.0f, 0.0f, 0.0f, 404u);

    for (int i = 0; i < 300; i++)
        Q2PX_SnakeLife_Advance(&life, 0.02f, 2.0f, 2.0f, 0.0f,
                               fixture_probe_, fixture_clear_, &fixture);

    expect_(life.x < 10.0f,
            "Snake crossed a solid wall because floor support continued behind it");
}

static void test_head_pose_rises_and_falls_without_a_snap_(void)
{
    fixture_t fixture = { FIXTURE_LEDGE };
    q2px_snake_life_t life;
    Q2PX_SnakeLife_Init(&life, 5.0f, 0.0f, 0.0f, 0.0f, 405u);
    float previous = life.peek;
    float maximum_step = 0.0f;
    int saw_pose = 0;

    for (int i = 0; i < 120; i++) {
        Q2PX_SnakeLife_Advance(&life, 0.05f, 2.0f, 4.0f, 0.0f,
                               fixture_probe_, fixture_clear_, &fixture);
        float step = fabsf(life.peek - previous);
        if (step > maximum_step)
            maximum_step = step;
        if (life.peek > 0.4f)
            saw_pose = 1;
        previous = life.peek;
    }

    expect_(saw_pose, "head-pose fixture never raised the Snake's head");
    expect_(maximum_step <= 0.12f,
            "Snake head pose rises or falls almost instantly instead of easing");
}

static void test_speed_is_linear_and_tracks_real_travel_(void)
{
    fixture_t fixture = { FIXTURE_FLAT };
    q2px_snake_life_t slow, fast;
    Q2PX_SnakeLife_Init(&slow, 0.0f, 0.0f, 0.0f, 0.0f, 301u);
    Q2PX_SnakeLife_Init(&fast, 0.0f, 0.0f, 0.0f, 0.0f, 302u);

    for (int i = 0; i < 10; i++) {
        Q2PX_SnakeLife_Advance(&slow, 0.1f, 2.0f, 1.0f, 0.0f,
                               fixture_probe_, fixture_clear_, &fixture);
        Q2PX_SnakeLife_Advance(&fast, 0.1f, 6.0f, 1.0f, 0.0f,
                               fixture_probe_, fixture_clear_, &fixture);
    }

    expect_(fabsf(slow.x - 2.0f) < 0.001f,
            "slow Snake did not move at its requested world speed");
    expect_(fabsf(fast.x - 6.0f) < 0.001f,
            "fast Snake did not move at its requested world speed");
    expect_(fabsf(fast.x / slow.x - 3.0f) < 0.001f,
            "Snake forward speed is not linearly proportional to the control");
    expect_(fabsf(slow.distance_travelled - slow.x) < 0.001f
         && fabsf(fast.distance_travelled - fast.x) < 0.001f,
            "Snake locomotion clock is not tied to real forward travel");
}

static void test_real_ledge_turns_back_(void)
{
    fixture_t fixture = { FIXTURE_LEDGE };
    q2px_snake_life_t life;
    Q2PX_SnakeLife_Init(&life, 5.0f, 0.0f, 0.0f, 0.0f, 11u);
    int saw_peek = 0, saw_turn = 0, moved_back = 0;
    float furthest = life.x;

    for (int i = 0; i < 700; i++) {
        Q2PX_SnakeLife_Advance(&life, 0.02f, 2.0f, 4.0f, 0.0f,
                               fixture_probe_, fixture_clear_, &fixture);
        if (life.state == Q2PX_SNAKE_PEEK) saw_peek = 1;
        if (life.state == Q2PX_SNAKE_TURN) saw_turn = 1;
        if (life.x > furthest) furthest = life.x;
        if (saw_turn && life.x < 4.0f) moved_back = 1;
        expect_(life.x <= 10.001f, "ledge snake centre crossed into a void");
    }

    expect_(saw_peek, "ledge snake never stopped to look down");
    expect_(saw_turn, "ledge snake never entered a smooth turn");
    expect_(moved_back, "ledge snake did not crawl away after looking down");
    expect_(furthest <= 6.25f,
            "ledge snake advanced so far that most of its body would overhang");
}

static void test_small_step_is_traversable_(void)
{
    fixture_t fixture = { FIXTURE_STEP };
    q2px_snake_life_t life;
    Q2PX_SnakeLife_Init(&life, 5.0f, 0.0f, 0.0f, 0.0f, 22u);
    int false_edge_reaction = 0;

    for (int i = 0; i < 700; i++) {
        Q2PX_SnakeLife_Advance(&life, 0.02f, 2.0f, 4.0f, 0.0f,
                               fixture_probe_, fixture_clear_, &fixture);
        if (life.state != Q2PX_SNAKE_MOVE)
            false_edge_reaction = 1;
    }

    expect_(!false_edge_reaction, "a 16-unit step was mistaken for a void");
    expect_(life.x > 15.0f, "snake did not descend and continue across a step");
    expect_(fabsf(life.z + 16.0f) < 0.05f,
            "snake did not settle onto the lower step support");
}

static void test_deep_drop_is_not_a_step_(void)
{
    fixture_t fixture = { FIXTURE_DEEP_DROP };
    q2px_snake_life_t life;
    Q2PX_SnakeLife_Init(&life, 5.0f, 0.0f, 0.0f, 0.0f, 33u);
    int saw_peek = 0;

    for (int i = 0; i < 400; i++) {
        Q2PX_SnakeLife_Advance(&life, 0.02f, 2.0f, 4.0f, 0.0f,
                               fixture_probe_, fixture_clear_, &fixture);
        if (life.state == Q2PX_SNAKE_PEEK) saw_peek = 1;
    }

    expect_(saw_peek, "a deep drop did not trigger edge behaviour");
    expect_(life.x <= 10.001f, "a deep drop was traversed as a step");
    expect_(fabsf(life.z) < 0.05f, "snake fell onto a deep lower floor");
}

static void test_identities_do_not_share_one_route_(void)
{
    fixture_t fixture = { FIXTURE_STEP };
    q2px_snake_life_t a, b;
    Q2PX_SnakeLife_Init(&a, -30.0f, -8.0f, 0.0f, 0.22f, 101u);
    Q2PX_SnakeLife_Init(&b, -30.0f, -8.0f, 0.0f, 0.22f, 202u);
    float divergence = 0.0f;

    for (int i = 0; i < 300; i++) {
        Q2PX_SnakeLife_Advance(&a, 0.02f, 2.0f, 3.0f, 1.0f,
                               fixture_probe_, fixture_clear_, &fixture);
        Q2PX_SnakeLife_Advance(&b, 0.02f, 2.0f, 3.0f, 1.0f,
                               fixture_probe_, fixture_clear_, &fixture);
        divergence += fabsf(a.heading - b.heading);
    }

    expect_(divergence > 0.5f,
            "different identities still follow one route with only a phase offset");
}

static void test_body_trail_does_not_teleport_into_a_step_(void)
{
    q2px_snake_path_t path;
    const float body_length = 70.0f;
    Q2PX_SnakePath_Init(&path, 0.0f, 0.0f, 0.0f, 0.0f, body_length);

    /* The head descends one ordinary 16-unit stair.  The old renderer applied
     * that new head Z to the complete body in one tick, making the tail cut
     * through the staircase.  A real body must retain the crossed supports. */
    Q2PX_SnakePath_Advance(&path, 2.0f, 0.0f, -16.0f, body_length);

    expect_(fabsf(path.point[0][0] - 2.0f) < 0.001f
         && fabsf(path.point[0][2] + 16.0f) < 0.001f,
            "Snake trail head does not match the accepted world support");
    expect_(path.point[Q2PX_SNAKE_PATH_POINTS - 1][2] > -1.0f,
            "the complete Snake body teleported to the head's lower stair");

    float target_spacing = body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        float dx = path.point[i][0] - path.point[i - 1][0];
        float dy = path.point[i][1] - path.point[i - 1][1];
        float dz = path.point[i][2] - path.point[i - 1][2];
        float spacing = sqrtf(dx * dx + dy * dy + dz * dz);
        expect_(fabsf(spacing - target_spacing) < 0.02f,
                "Snake body trail lost its physical segment length");
    }
}

static void test_body_trail_never_enters_the_stair_volume_(void)
{
    q2px_snake_path_t path;
    const float body_length = 70.0f;
    Q2PX_SnakePath_Init(&path, 0.0f, 0.0f, 0.0f, 0.0f, body_length);

    /* Exact deterministic form of quake718: the head has just descended the
     * ordinary 16-unit step, while most of the body is still over the upper
     * tread.  A distance-only chain interpolates every trailing Z toward the
     * head and drives those sections inside the solid stair. */
    Q2PX_SnakePath_Advance(&path, 11.0f, 0.0f, -16.0f, body_length);
    fixture_t fixture = { FIXTURE_STEP };
    Q2PX_SnakePath_ConstrainSupport(&path, 20.0f, 28.0f,
                                    fixture_probe_, &fixture);
    for (int i = 0; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        float support_z = path.point[i][0] <= 10.0f ? 0.0f : -16.0f;
        expect_(path.point[i][2] >= support_z - 0.001f,
                "Snake body trail entered the solid stair volume");
    }

}

static void test_live_step_transition_is_smooth_and_inextensible_(void)
{
    fixture_t fixture = { FIXTURE_STEP };
    q2px_snake_life_t life;
    q2px_snake_path_t path;
    const float body_length = 70.0f;
    const float spacing = body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    float previous_z = 0.0f;
    float max_z_step = 0.0f;
    float max_spacing_error = 0.0f;

    Q2PX_SnakeLife_Init(&life, 5.0f, 0.0f, 0.0f, 0.0f, 72u);
    Q2PX_SnakePath_Init(&path, life.x, life.y, life.z, life.heading,
                        body_length);
    for (int tick = 0; tick < 700; tick++) {
        Q2PX_SnakeLife_Advance(&life, 0.02f, 2.0f, 4.0f, 0.0f,
                               fixture_probe_, fixture_clear_, &fixture);
        float z_step = fabsf(life.z - previous_z);
        if (z_step > max_z_step)
            max_z_step = z_step;
        previous_z = life.z;
        Q2PX_SnakePath_Advance(&path, life.x, life.y, life.z, body_length);
        Q2PX_SnakePath_ConstrainSupport(&path, 20.0f, 28.0f,
                                        fixture_probe_, &fixture);
        for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
            float dx = path.point[i][0] - path.point[i - 1][0];
            float dy = path.point[i][1] - path.point[i - 1][1];
            float dz = path.point[i][2] - path.point[i - 1][2];
            float actual = sqrtf(dx * dx + dy * dy + dz * dz);
            float error = fabsf(actual - spacing);
            if (error > max_spacing_error)
                max_spacing_error = error;
        }
    }

    expect_(max_z_step <= 0.55f,
            "Snake head snapped vertically while descending a stair");
    if (max_spacing_error > 0.25f)
        fprintf(stderr, "INFO: maximum live stair spacing error %.4f\n",
                max_spacing_error);
    expect_(max_spacing_error <= 0.25f,
            "live stair support stretched or detached a Snake body segment");
    expect_(life.x > 15.0f && fabsf(life.z + 16.0f) < 0.05f,
            "smooth Snake did not finish traversing the ordinary stair");
}

static void test_predation_reach_keeps_every_body_segment_inextensible_(void)
{
    q2px_snake_path_t path;
    const float body_length = 150.0f;
    const float spacing = body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    const float pi = 3.14159265358979323846f;
    float highest = 0.0f;
    Q2PX_SnakePath_Init(&path, 0.0f, 0.0f, 0.0f, 0.0f, body_length);

    /* Deterministic floor-to-wall feeding stroke: the head rises to a prey
     * position and returns.  This is the production constraint seam used by
     * 3D predation; no ring or body sample may become an elastic connector. */
    for (int step = 0; step <= 40; step++) {
        float phase = (float)step / 40.0f;
        float reach = sinf(phase * pi);
        Q2PX_SnakePath_Advance(&path, 22.0f * reach, 0.0f,
                               68.0f * reach, body_length);
        if (path.point[0][2] > highest)
            highest = path.point[0][2];
        for (int i = 1; i < Q2PX_SNAKE_PATH_POINTS; i++) {
            float dx = path.point[i][0] - path.point[i - 1][0];
            float dy = path.point[i][1] - path.point[i - 1][1];
            float dz = path.point[i][2] - path.point[i - 1][2];
            float actual = sqrtf(dx * dx + dy * dy + dz * dz);
            expect_(fabsf(actual - spacing) < 0.02f,
                    "predation reach stretched a Snake body segment");
        }
    }
    expect_(highest > 67.0f, "predation path never reached the wall prey height");
    expect_(fabsf(path.point[0][2]) < 0.001f,
            "Snake head did not return to its floor path after feeding");
}

static float trail_min_nonadjacent_distance_(const q2px_snake_path_t *path)
{
    float best = 1e30f;
    for (int i = 0; i < Q2PX_SNAKE_PATH_POINTS; i++) {
        for (int j = i + 2; j < Q2PX_SNAKE_PATH_POINTS; j++) {
            float dx = path->point[i][0] - path->point[j][0];
            float dy = path->point[i][1] - path->point[j][1];
            float dz = path->point[i][2] - path->point[j][2];
            float distance = sqrtf(dx * dx + dy * dy + dz * dz);
            if (distance < best)
                best = distance;
        }
    }
    return best;
}

static void test_body_trail_does_not_fold_over_itself_on_turnback_(void)
{
    q2px_snake_path_t path;
    const float body_length = 70.0f;
    const float spacing = body_length / (Q2PX_SNAKE_PATH_POINTS - 1);
    Q2PX_SnakePath_Init(&path, 0.0f, 0.0f, 0.0f, 0.0f, body_length);

    /* This is the deterministic form of the observed edge turnaround: the
     * head stops, reverses and begins travelling beside/over its previous
     * route.  A distance-only follower can fold non-neighbouring body samples
     * onto one another like loose thread. */
    for (int step = 1; step <= 12; step++)
        Q2PX_SnakePath_Advance(&path, step * 2.0f, 0.0f, 0.0f, body_length);
    float minimum = 1e30f;
    for (int step = 1; step <= 24; step++) {
        float angle = -0.5f * 3.14159265358979323846f
                    + (float)step / 24.0f * 3.14159265358979323846f;
        Q2PX_SnakePath_Advance(&path, 24.0f + cosf(angle) * 4.0f,
                               4.0f + sinf(angle) * 4.0f, 0.0f,
                               body_length);
        float clearance = trail_min_nonadjacent_distance_(&path);
        if (clearance < minimum)
            minimum = clearance;
    }
    for (int step = 1; step <= 18; step++) {
        Q2PX_SnakePath_Advance(&path, 24.0f - step * 2.0f, 8.0f, 0.0f,
                               body_length);
        float clearance = trail_min_nonadjacent_distance_(&path);
        if (clearance < minimum)
            minimum = clearance;
    }

    expect_(minimum >= spacing * 0.30f,
            "Snake body trail folded non-adjacent sections over one another");
}

static void test_stationary_turn_curls_body_behind_new_heading_(void)
{
    q2px_snake_path_t path;
    const float pi = 3.14159265358979323846f;
    Q2PX_SnakePath_Init(&path, 0.0f, 0.0f, 0.0f, 0.0f, 70.0f);

    for (int i = 0; i < 18; i++)
        Q2PX_SnakePath_Turn(&path, 0.0f, 0.0f, 0.0f, pi / 18.0f);

    /* New heading is -X, hence the first tail section must lie generally in
     * +X.  Leaving it in -X makes the head crawl directly over its own body. */
    expect_(path.point[1][0] > 2.0f,
            "stationary 180-degree turn left the body in front of the head");
    expect_(trail_min_nonadjacent_distance_(&path) >= 2.5f,
            "stationary turn curled separate body sections into one thread");
}

int main(void)
{
    test_speed_is_linear_and_tracks_real_travel_();
    test_real_ledge_turns_back_();
    test_small_step_is_traversable_();
    test_deep_drop_is_not_a_step_();
    test_solid_wall_blocks_floor_motion_();
    test_head_pose_rises_and_falls_without_a_snap_();
    test_identities_do_not_share_one_route_();
    test_body_trail_does_not_teleport_into_a_step_();
    test_body_trail_never_enters_the_stair_volume_();
    test_live_step_transition_is_smooth_and_inextensible_();
    test_predation_reach_keeps_every_body_segment_inextensible_();
    test_body_trail_does_not_fold_over_itself_on_turnback_();
    test_stationary_turn_curls_body_behind_new_heading_();
    if (failures)
        return EXIT_FAILURE;
    puts("SNAKE LIFE CORE: GREEN");
    return EXIT_SUCCESS;
}
