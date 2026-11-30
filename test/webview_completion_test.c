// SPDX-License-Identifier: MIT
// White-box completion state tests. No WebKit subprocess, GPU or display needed.
#include <unity.h>

#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>
static WPEToplevel *test_get_toplevel(WPEView *view);
static gboolean test_resize_toplevel(WPEToplevel *toplevel, int width, int height);
#define wpe_view_get_toplevel test_get_toplevel
#define wpe_toplevel_resize test_resize_toplevel
#include "../src/plugins/gstreamer_video_player/webview_direct.c"
#undef wpe_view_get_toplevel
#undef wpe_toplevel_resize
static unsigned resize_calls;
static int resized_width, resized_height;
static WPEToplevel *test_get_toplevel(WPEView *wpe_view) {
    TEST_ASSERT_NOT_NULL(wpe_view);
    return (WPEToplevel *) wpe_view;
}
static gboolean test_resize_toplevel(WPEToplevel *toplevel, int width, int height) {
    TEST_ASSERT_NOT_NULL(toplevel);
    resize_calls++;
    resized_width = width;
    resized_height = height;
    return TRUE;
}
static void_callback_t pending_cb;
static void *pending_data;
static bool reject, inline_callback;
static struct webview_direct *view;
static GObject *buffer;

int compositor_request_repaint(struct compositor *c, void_callback_t cb, void *data) {
    (void) c;
    if (reject)
        return EIO;
    if (inline_callback)
        cb(data);
    else {
        pending_cb = cb;
        pending_data = data;
    }
    return 0;
}
bool compositor_cancel_repaint(struct compositor *c, void_callback_t cb, void *data) {
    (void) c;
    if (pending_cb != cb || pending_data != data)
        return false;
    pending_cb = NULL;
    pending_data = NULL;
    return true;
}
int dmabuf_surface_push_dmabuf(struct dmabuf_surface *s, const struct dmabuf *b, dmabuf_release_cb_t cb) {
    (void) s;
    (void) b;
    (void) cb;
    return EIO;
}
bool dmabuf_surface_take_import_failed(struct dmabuf_surface *s) {
    (void) s;
    return false;
}
unsigned dmabuf_surface_take_unshown_count(void) {
    return 0;
}
static drm_plane_transform_t display_rotation_stub;
static unsigned newest_refs, newest_unrefs, listens, unlistens;
static void_callback_t listener_destroy_cb;
static void *listener_userdata;
void compositor_get_view_geometry(struct compositor *c, struct view_geometry *geometry_out) {
    (void) c;
    memset(geometry_out, 0, sizeof *geometry_out);
    geometry_out->rotation = display_rotation_stub;
}
struct listener *compositor_listen_rotation(struct compositor *c, listener_cb_t notify, void_callback_t destroy, void *userdata) {
    (void) c;
    listens++;
    notify(NULL, userdata);  // Like notifier_listen: once right away.
    listener_destroy_cb = destroy;
    listener_userdata = userdata;
    return (struct listener *) &listener_userdata;
}
int compositor_unlisten_rotation(struct compositor *c, struct listener *listener) {
    (void) c;
    TEST_ASSERT_EQUAL_PTR(&listener_userdata, listener);
    unlistens++;
    listener_destroy_cb(listener_userdata);
    return 0;
}
struct dmabuf_surface_buffer *dmabuf_surface_ref_newest(struct dmabuf_surface *s, struct dmabuf *dmabuf_out) {
    (void) s;
    (void) dmabuf_out;
    newest_refs++;
    return NULL;  // Nothing on screen; a GPU copy needs real hardware.
}
void dmabuf_surface_buffer_unref(struct dmabuf_surface_buffer *buffer) {
    (void) buffer;
    newest_unrefs++;
}
bool kms_trace_enabled(void) {
    return false;
}
void kms_trace(const char *format, ...) {
    (void) format;
}

void setUp(void) {
    shared.context = g_main_context_new();
    g_main_context_push_thread_default(shared.context);
    view = g_new0(struct webview_direct, 1);
    g_atomic_ref_count_init(&view->n_refs);
    g_mutex_init(&view->move_lock);
    buffer = g_object_new(G_TYPE_OBJECT, NULL);
    pending_cb = NULL;
    pending_data = NULL;
    reject = inline_callback = false;
    resize_calls = 0;
    display_rotation_stub = PLANE_TRANSFORM_ROTATE_0;
    newest_refs = newest_unrefs = listens = unlistens = 0;
}
void tearDown(void) {
    if (view) {
        finish_waiting_frame(view);
        view_unref(view);
    }
    TEST_ASSERT_NULL(pending_cb);
    g_object_unref(buffer);
    while (g_main_context_iteration(shared.context, false)) {
    }
    g_main_context_pop_thread_default(shared.context);
    g_main_context_unref(shared.context);
    shared.context = NULL;
}
static void start(void) {
    wait_for_frame(view, (WPEBuffer *) buffer, false);
}
static void assert_idle(void) {
    TEST_ASSERT_NULL(view->waiting_buffer);
    TEST_ASSERT_NULL(view->waiting_completion);
    TEST_ASSERT_NULL(view->waiting_timeout);
    TEST_ASSERT_TRUE(g_atomic_ref_count_compare(&view->n_refs, 1));
}
static void test_rejected_repaint_has_no_callback_reference(void) {
    reject = true;
    start();
    assert_idle();
}
static void test_inline_callback_before_request_returns(void) {
    inline_callback = true;
    start();
    assert_idle();
}
static void test_timeout_cancels_idle_listener_without_leaking_view(void) {
    for (int i = 0; i < 100; i++) {
        start();
        on_frame_timeout(view);
        assert_idle();
    }
}
static void test_old_dispatched_callback_cannot_complete_new_frame(void) {
    start();
    void_callback_t old_cb = pending_cb;
    void *old_data = pending_data;
    pending_cb = NULL;
    pending_data = NULL;  // Display thread already took it.
    on_frame_timeout(view);
    start();
    struct frame_completion *current = view->waiting_completion;
    old_cb(old_data);  // Delayed delivery of A must not acknowledge B.
    TEST_ASSERT_EQUAL_PTR(current, view->waiting_completion);
    TEST_ASSERT_EQUAL_PTR(buffer, view->waiting_buffer);
    finish_waiting_frame(view);
    assert_idle();
}
static void test_close_after_callback_dispatched_is_safe(void) {
    start();
    void_callback_t cb = pending_cb;
    void *data = pending_data;
    pending_cb = NULL;
    pending_data = NULL;
    finish_waiting_frame(view);
    TEST_ASSERT_TRUE(g_atomic_ref_count_compare(&view->n_refs, 2));
    view_unref(view);
    view = NULL;
    cb(data);  // Final callback releases state, without touching any surface.
}
static gpointer dispatch_from_display_thread(gpointer data) {
    on_frame_scanout(data);
    return NULL;
}
static void test_queued_cross_thread_callback_cannot_complete_new_frame(void) {
    start();
    void *old_data = pending_data;
    pending_cb = NULL;
    pending_data = NULL;
    g_thread_join(g_thread_new("test-display", dispatch_from_display_thread, old_data));
    // The callback is now queued, not yet run on the WebKit context.
    TEST_ASSERT_NOT_NULL(view->waiting_buffer);
    on_frame_timeout(view);
    start();
    struct frame_completion *current = view->waiting_completion;
    while (g_main_context_iteration(shared.context, false)) {
    }
    TEST_ASSERT_EQUAL_PTR(current, view->waiting_completion);
    TEST_ASSERT_EQUAL_PTR(buffer, view->waiting_buffer);
    finish_waiting_frame(view);
    assert_idle();
}
static void test_resize_keeps_document_and_accepts_short_viewport(void) {
    view->web_view = (WebKitWebView *) buffer;
    view->wpe_view = (WPEView *) buffer;
    TEST_ASSERT_EQUAL_INT(0, webview_direct_resize(view, 1440, 178));
    TEST_ASSERT_EQUAL_UINT(1, resize_calls);
    TEST_ASSERT_EQUAL_INT(1440, resized_width);
    TEST_ASSERT_EQUAL_INT(178, resized_height);
    TEST_ASSERT_EQUAL_PTR(buffer, view->web_view);
    TEST_ASSERT_EQUAL_INT(178, view->height);
    TEST_ASSERT_TRUE(g_atomic_ref_count_compare(&view->n_refs, 1));
    view->web_view = NULL;
    view->wpe_view = NULL;
}
static void test_resize_rejects_out_of_range_dimensions(void) {
    TEST_ASSERT_EQUAL_INT(EINVAL, webview_direct_resize(view, 0, 178));
    TEST_ASSERT_EQUAL_INT(EINVAL, webview_direct_resize(view, 1440, -1));
    TEST_ASSERT_EQUAL_INT(EINVAL, webview_direct_resize(view, 4097, 178));
    TEST_ASSERT_EQUAL_INT(EINVAL, webview_direct_resize(view, 1440, 4097));
    TEST_ASSERT_EQUAL_UINT(0, resize_calls);
    TEST_ASSERT_TRUE(g_atomic_ref_count_compare(&view->n_refs, 1));
}
static gpointer queue_resize_from_platform_thread(gpointer data) {
    TEST_ASSERT_EQUAL_INT(0, webview_direct_resize(data, 1440, 178));
    return NULL;
}
static void test_resize_queued_before_close_drops_its_reference_safely(void) {
    g_thread_join(g_thread_new("test-resize", queue_resize_from_platform_thread, view));
    TEST_ASSERT_TRUE(g_atomic_ref_count_compare(&view->n_refs, 2));
    view_unref(view); // The closed view has no WebKit object or owner now.
    view = NULL;
    while (g_main_context_iteration(shared.context, false)) {}
    TEST_ASSERT_EQUAL_UINT(0, resize_calls);
}

static void assert_maps(int rotation, float out_x, float out_y, float src_x, float src_y) {
    float m[4];
    TEST_ASSERT_TRUE(webview_gpu_rotation_matrix(rotation, m));
    // GLSL mat2 is column-major: m * p = col0 * p.x + col1 * p.y.
    TEST_ASSERT_EQUAL_FLOAT(src_x, m[0] * out_x + m[2] * out_y);
    TEST_ASSERT_EQUAL_FLOAT(src_y, m[1] * out_x + m[3] * out_y);
}
static void test_rotation_matrix_turns_content_clockwise(void) {
    // y-down image space, centred. The source's top-left corner (-1, -1)
    // must show at the output corner it moves to when turned clockwise.
    assert_maps(0, -1, -1, -1, -1);
    assert_maps(90, 1, -1, -1, -1);    // top-left goes to top-right
    assert_maps(180, 1, 1, -1, -1);    // ... to bottom-right
    assert_maps(270, -1, 1, -1, -1);   // ... to bottom-left
    // The source's top edge centre shows on the right edge at 90 degrees.
    assert_maps(90, 1, 0, 0, -1);
    float m[4];
    TEST_ASSERT_FALSE(webview_gpu_rotation_matrix(45, m));
    TEST_ASSERT_FALSE(webview_gpu_rotation_matrix(-90, m));
}
static void test_copy_rejects_other_angles(void) {
    struct dmabuf out;
    struct webview_gpu_source src = { .width = 4, .height = 4, .fd = 0 };
    TEST_ASSERT_EQUAL_INT(EINVAL, webview_gpu_copy_dmabuf(NULL, &src, 45, &out));
}
static void test_rotate_task_skips_closed_view(void) {
    display_rotation_stub = PLANE_TRANSFORM_ROTATE_180;
    TEST_ASSERT_EQUAL_INT(G_SOURCE_REMOVE, rotate_on_thread(view));
    TEST_ASSERT_EQUAL_UINT(0, newest_refs);
}
static void test_rotate_task_skips_unchanged_rotation(void) {
    view->web_view = (WebKitWebView *) buffer;
    view->pushed_rotation = 180;
    display_rotation_stub = PLANE_TRANSFORM_ROTATE_180;
    rotate_on_thread(view);
    TEST_ASSERT_EQUAL_UINT(0, newest_refs);
    view->web_view = NULL;
}
static void test_rotate_task_without_shown_frame_keeps_rotation(void) {
    view->web_view = (WebKitWebView *) buffer;
    view->pushed_rotation = 0;
    display_rotation_stub = PLANE_TRANSFORM_ROTATE_90;
    rotate_on_thread(view);
    TEST_ASSERT_EQUAL_UINT(1, newest_refs);
    TEST_ASSERT_EQUAL_UINT(0, newest_unrefs);
    // The next WebKit frame is copied at 90 degrees and records it.
    TEST_ASSERT_EQUAL_INT(0, view->pushed_rotation);
    view->web_view = NULL;
}
static gpointer rotate_from_platform_thread(gpointer data) {
    on_rotation_changed(NULL, data);
    return NULL;
}
static void test_rotation_queued_before_close_drops_its_reference_safely(void) {
    display_rotation_stub = PLANE_TRANSFORM_ROTATE_270;
    g_thread_join(g_thread_new("test-rotate", rotate_from_platform_thread, view));
    TEST_ASSERT_TRUE(g_atomic_ref_count_compare(&view->n_refs, 2));
    view_unref(view);
    view = NULL;
    while (g_main_context_iteration(shared.context, false)) {}
    TEST_ASSERT_EQUAL_UINT(0, newest_refs);
}
static void test_destroy_removes_rotation_listener(void) {
    // As webview_direct_new does after the view exists.
    view->rotation_listener = compositor_listen_rotation(NULL, on_rotation_changed, view_unref_void, view_ref(view));
    TEST_ASSERT_EQUAL_UINT(1, listens);
    while (g_main_context_iteration(shared.context, false)) {}  // the first, immediate notify
    TEST_ASSERT_TRUE(g_atomic_ref_count_compare(&view->n_refs, 2));
    webview_direct_destroy(view);  // destroy_on_thread is a no-op: no web_view
    view = NULL;
    TEST_ASSERT_EQUAL_UINT(1, unlistens);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_rejected_repaint_has_no_callback_reference);
    RUN_TEST(test_inline_callback_before_request_returns);
    RUN_TEST(test_timeout_cancels_idle_listener_without_leaking_view);
    RUN_TEST(test_old_dispatched_callback_cannot_complete_new_frame);
    RUN_TEST(test_close_after_callback_dispatched_is_safe);
    RUN_TEST(test_queued_cross_thread_callback_cannot_complete_new_frame);
    RUN_TEST(test_resize_keeps_document_and_accepts_short_viewport);
    RUN_TEST(test_resize_rejects_out_of_range_dimensions);
    RUN_TEST(test_resize_queued_before_close_drops_its_reference_safely);
    RUN_TEST(test_rotation_matrix_turns_content_clockwise);
    RUN_TEST(test_copy_rejects_other_angles);
    RUN_TEST(test_rotate_task_skips_closed_view);
    RUN_TEST(test_rotate_task_skips_unchanged_rotation);
    RUN_TEST(test_rotate_task_without_shown_frame_keeps_rotation);
    RUN_TEST(test_rotation_queued_before_close_drops_its_reference_safely);
    RUN_TEST(test_destroy_removes_rotation_listener);
    return UNITY_END();
}
