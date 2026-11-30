#include <stdbool.h>
#include <stddef.h>

#include <errno.h>
#include <math.h>

#include <unity.h>
#include <window.h>

#include "compositor_ng.h"
#include "frame_scheduler.h"
#include "notifier_listener.h"
#include "tracer.h"
#include "util/geometry.h"

void setUp() {
}

void tearDown() {
}

static drmModeModeInfo mode(uint16_t width, uint16_t height, uint32_t nominal_refresh, uint32_t millihertz, uint32_t type, uint32_t flags) {
    return (drmModeModeInfo){
        .clock = millihertz,
        .hdisplay = width,
        .htotal = 1000,
        .vdisplay = height,
        .vtotal = 1000,
        .vrefresh = nominal_refresh,
        .type = type,
        .flags = flags,
    };
}

static drmModeModeInfo modes[6];

static void reset_modes() {
    modes[0] = mode(1280, 720, 60, 60000, 0, 0);
    modes[1] = mode(1920, 1080, 60, 60000, DRM_MODE_TYPE_PREFERRED, 0);
    modes[2] = mode(1920, 1080, 100, 100000, 0, 0);
    modes[3] = mode(1920, 1080, 120, 120187, 0, 0);
    modes[4] = mode(1920, 1080, 144, 144000, 0, 0);
    modes[5] = mode(1920, 1080, 240, 240000, 0, DRM_MODE_FLAG_INTERLACE);
}

static void assert_selection(const char *request, size_t expected_index, bool expected_match) {
    bool matched = false;
    drmModeModeInfo *selected = window_select_videomode(modes, sizeof(modes) / sizeof(modes[0]), request, &matched);

    TEST_ASSERT_EQUAL_PTR(&modes[expected_index], selected);
    TEST_ASSERT_EQUAL(expected_match, matched);
}

void test_no_request_uses_exact_preferred_timing() {
    reset_modes();
    assert_selection(NULL, 1, true);
    assert_selection("preferred", 1, true);
}

void test_preferred_max_uses_highest_progressive_refresh() {
    reset_modes();
    assert_selection("preferred@max", 4, true);
}

void test_preferred_numeric_refresh_is_a_cap() {
    reset_modes();
    assert_selection("preferred@120", 3, true);
    assert_selection("preferred@110", 2, true);
    assert_selection("preferred@75", 1, true);
}

void test_preferred_cap_falls_back_when_no_mode_is_below_it() {
    reset_modes();
    assert_selection("preferred@50", 1, false);
}

void test_preferred_policy_falls_back_when_only_matching_modes_are_interlaced() {
    reset_modes();
    for (size_t i = 1; i < sizeof(modes) / sizeof(modes[0]); i++) {
        modes[i].flags |= DRM_MODE_FLAG_INTERLACE;
    }
    assert_selection("preferred@max", 1, false);
}

void test_invalid_preferred_refresh_falls_back() {
    reset_modes();
    assert_selection("preferred@fast", 1, false);
    assert_selection("preferred@0", 1, false);
}

void test_explicit_modes_keep_existing_matching_behavior() {
    reset_modes();
    assert_selection("1920x1080", 5, true);
    assert_selection("1920x1080@120", 3, true);
    assert_selection("1024x600", 1, false);
}

void test_missing_preferred_mode_uses_largest_fallback_resolution() {
    reset_modes();
    modes[1].type = 0;
    assert_selection("preferred", 5, true);
    assert_selection("preferred@120", 3, true);
}

static struct window *new_dummy_window(struct frame_scheduler **scheduler_out) {
    struct tracer *tracer = tracer_new_with_stubs();
    struct frame_scheduler *scheduler = frame_scheduler_new(false, kDoubleBufferedVsync_PresentMode, NULL, NULL);
    // 800x480 at 154x86 mm: the official 7-inch touchscreen.
    struct window *window =
        dummy_window_new(tracer, scheduler, kOpenGL_RendererType, NULL, NULL, VEC2I(800, 480), true, 154, 86, 60);
    tracer_unref(tracer);
    TEST_ASSERT_NOT_NULL(window);
    *scheduler_out = scheduler;
    return window;
}

static void assert_point(struct vec2f expected, struct vec2f actual) {
    TEST_ASSERT_FLOAT_WITHIN(0.001, expected.x, actual.x);
    TEST_ASSERT_FLOAT_WITHIN(0.001, expected.y, actual.y);
}

/// Checks the view size, that view (0, 0) lands on @p origin_on_display, that
/// view x runs along @p view_x_on_display, and that both transforms invert.
static void assert_rotation(struct window *window, drm_plane_transform_t rotation, struct vec2f view_size, struct vec2f origin_on_display, struct vec2f view_x_on_display) {
    struct view_geometry before = window_get_view_geometry(window);

    TEST_ASSERT_EQUAL_INT(0, window_set_rotation(window, rotation));
    struct view_geometry g = window_get_view_geometry(window);

    TEST_ASSERT_EQUAL_UINT64(rotation.u64, g.rotation.u64);
    assert_point(view_size, g.view_size);
    assert_point(VEC2F(800, 480), g.display_size);
    TEST_ASSERT_EQUAL_DOUBLE(before.device_pixel_ratio, g.device_pixel_ratio);

    assert_point(origin_on_display, transform_point(g.view_to_display_transform, VEC2F(0, 0)));
    struct vec2f one_right = transform_point(g.view_to_display_transform, VEC2F(1, 0));
    assert_point(view_x_on_display, VEC2F(one_right.x - origin_on_display.x, one_right.y - origin_on_display.y));

    // The far view corner lands on the opposite display corner.
    struct vec2f far = transform_point(g.view_to_display_transform, view_size);
    assert_point(VEC2F(800 - origin_on_display.x, 480 - origin_on_display.y), far);

    // Exact entries: 1e-16 from cos(90) made the engine ask for 1921 wide
    // backing stores at 270 degrees.
    const struct mat3f *m[2] = { &g.view_to_display_transform, &g.display_to_view_transform };
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT_TRUE(m[i]->scaleX == round(m[i]->scaleX));
        TEST_ASSERT_TRUE(m[i]->skewX == round(m[i]->skewX));
        TEST_ASSERT_TRUE(m[i]->skewY == round(m[i]->skewY));
        TEST_ASSERT_TRUE(m[i]->scaleY == round(m[i]->scaleY));
    }

    // Touch: display -> view inverts view -> display.
    struct vec2f p = VEC2F(123, 45);
    assert_point(p, transform_point(g.display_to_view_transform, transform_point(g.view_to_display_transform, p)));
}

void test_set_rotation_updates_view_geometry() {
    struct frame_scheduler *scheduler;
    struct window *window = new_dummy_window(&scheduler);

    // Clockwise: at 90 degrees the view's top edge is on the display's right.
    assert_rotation(window, PLANE_TRANSFORM_ROTATE_90, VEC2F(480, 800), VEC2F(800, 0), VEC2F(0, 1));
    assert_rotation(window, PLANE_TRANSFORM_ROTATE_180, VEC2F(800, 480), VEC2F(800, 480), VEC2F(-1, 0));
    assert_rotation(window, PLANE_TRANSFORM_ROTATE_270, VEC2F(480, 800), VEC2F(0, 480), VEC2F(0, -1));
    assert_rotation(window, PLANE_TRANSFORM_ROTATE_0, VEC2F(800, 480), VEC2F(0, 0), VEC2F(1, 0));

    window_unref(window);
    frame_scheduler_unref(scheduler);
}

void test_set_rotation_rejects_reflection_and_keeps_geometry() {
    struct frame_scheduler *scheduler;
    struct window *window = new_dummy_window(&scheduler);

    TEST_ASSERT_EQUAL_INT(0, window_set_rotation(window, PLANE_TRANSFORM_ROTATE_90));
    drm_plane_transform_t reflected = PLANE_TRANSFORM_ROTATE_180;
    reflected.reflect_x = true;
    TEST_ASSERT_EQUAL_INT(EINVAL, window_set_rotation(window, reflected));

    struct view_geometry g = window_get_view_geometry(window);
    TEST_ASSERT_EQUAL_UINT64(PLANE_TRANSFORM_ROTATE_90.u64, g.rotation.u64);
    assert_point(VEC2F(480, 800), g.view_size);

    window_unref(window);
    frame_scheduler_unref(scheduler);
}

static int rotation_notifications;
static drm_plane_transform_t rotation_seen;
static struct compositor *notified_compositor;
static enum listener_return on_rotation(void *arg, void *userdata) {
    struct view_geometry g;
    TEST_ASSERT_NULL(arg);
    (void) userdata;
    rotation_notifications++;
    compositor_get_view_geometry(notified_compositor, &g);
    rotation_seen = g.rotation;
    return kNoAction;
}

void test_compositor_notifies_rotation_after_the_window_changed() {
    struct frame_scheduler *scheduler;
    struct window *window = new_dummy_window(&scheduler);
    struct tracer *tracer = tracer_new_with_stubs();
    struct compositor *compositor = compositor_new(tracer, window);
    TEST_ASSERT_NOT_NULL(compositor);
    notified_compositor = compositor;
    rotation_notifications = 0;

    struct listener *listener = compositor_listen_rotation(compositor, on_rotation, NULL, NULL);
    TEST_ASSERT_NOT_NULL(listener);
    TEST_ASSERT_EQUAL_INT(1, rotation_notifications);  // once right away

    TEST_ASSERT_EQUAL_INT(0, compositor_set_rotation(compositor, PLANE_TRANSFORM_ROTATE_270));
    TEST_ASSERT_EQUAL_INT(2, rotation_notifications);
    TEST_ASSERT_EQUAL_UINT64(PLANE_TRANSFORM_ROTATE_270.u64, rotation_seen.u64);

    drm_plane_transform_t reflected = PLANE_TRANSFORM_ROTATE_0;
    reflected.reflect_y = true;
    TEST_ASSERT_EQUAL_INT(EINVAL, compositor_set_rotation(compositor, reflected));
    TEST_ASSERT_EQUAL_INT(2, rotation_notifications);

    compositor_unlisten_rotation(compositor, listener);
    TEST_ASSERT_EQUAL_INT(0, compositor_set_rotation(compositor, PLANE_TRANSFORM_ROTATE_0));
    TEST_ASSERT_EQUAL_INT(2, rotation_notifications);

    compositor_unref(compositor);
    tracer_unref(tracer);
    window_unref(window);
    frame_scheduler_unref(scheduler);
}

int main() {
    UNITY_BEGIN();

    RUN_TEST(test_no_request_uses_exact_preferred_timing);
    RUN_TEST(test_preferred_max_uses_highest_progressive_refresh);
    RUN_TEST(test_preferred_numeric_refresh_is_a_cap);
    RUN_TEST(test_preferred_cap_falls_back_when_no_mode_is_below_it);
    RUN_TEST(test_preferred_policy_falls_back_when_only_matching_modes_are_interlaced);
    RUN_TEST(test_invalid_preferred_refresh_falls_back);
    RUN_TEST(test_explicit_modes_keep_existing_matching_behavior);
    RUN_TEST(test_missing_preferred_mode_uses_largest_fallback_resolution);
    RUN_TEST(test_set_rotation_updates_view_geometry);
    RUN_TEST(test_set_rotation_rejects_reflection_and_keeps_geometry);
    RUN_TEST(test_compositor_notifies_rotation_after_the_window_changed);

    return UNITY_END();
}
