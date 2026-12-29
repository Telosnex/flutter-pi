// SPDX-License-Identifier: MIT
/*
 * WPE WebKit webviews on the WPEPlatform API. See webview_direct.h.
 *
 * Threading: everything that touches WebKit or WPEPlatform objects runs on
 * one shared "flutterpi-webkit" thread with its own GMainContext. Other
 * threads only queue work onto it. struct webview_direct is reference
 * counted so queued work can outlive webview_direct_destroy() safely; once
 * destroyed, its web_view is NULL and queued work does nothing.
 */
#define _GNU_SOURCE
#include "plugins/gstreamer_video_player/webview_direct.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <gst/video/navigation.h>
#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>
#include <drm_fourcc.h>
#include <xkbcommon/xkbcommon.h>

#include "compositor_ng.h"
#include "dmabuf_surface.h"
#include "modesetting.h"
#include "notifier_listener.h"
#include "pixel_format.h"
#include "window.h"
#include "plugins/gstreamer_video_player/webview_gpu.h"
#include "util/logging.h"

#define WD_EGL_PLATFORM_SURFACELESS_MESA 0x31DD

/// FLUTTERPI_WEBVIEW_STATS=1: log view timing (release builds drop LOG_DEBUG).
#define LOG_STATS(fmtstring, ...)                                                   \
    do {                                                                            \
        if (getenv("FLUTTERPI_WEBVIEW_STATS") != NULL)                              \
            LOG_ERROR_UNPREFIXED("webview direct: " fmtstring, ##__VA_ARGS__);      \
    } while (0)

struct frame_completion;

struct webview_direct {
    gatomicrefcount n_refs;

    // Set at creation, read-only afterwards.
    struct webview_gpu *gpu;
    struct dmabuf_surface *surface;
    struct compositor *compositor;
    webview_direct_configure_cb configure;
    void *userdata;

    // WebKit thread only after creation.
    int width, height;
    WebKitWebView *web_view;
    WPEView *wpe_view;
    gint64 created_us, first_frame_us;
    guint64 n_frames, n_copy_failures, n_not_dmabuf;
    /// Put WebKit's own buffers on screen instead of copying. Cleared for
    /// good once a buffer can't be scanned out.
    bool scanout;
    bool scanout_logged;
    gint64 stats_start_us;
    guint64 stats_scanout, stats_copied, stats_fence_us, stats_fence_max_us;
    guint64 stats_no_fence;
    /// FLUTTERPI_KMS_TRACE: WebKit's buffers, to number them in the trace.
    WPEBuffer *trace_buffers[8];
    /// The frame WebKit is waiting on: it starts the next one only after
    /// wpe_view_buffer_rendered(), which we send at the next page flip.
    WPEBuffer *waiting_buffer;
    /// The display holds waiting_buffer; it is released separately, when
    /// the display lets go of it.
    bool waiting_on_screen;
    GSource *waiting_timeout;
    struct frame_completion *waiting_completion;

    /// Clockwise degrees already turned into the newest buffer this view
    /// pushed to its surface. WebKit thread only.
    int pushed_rotation;
    /// Display rotation listener; holds a view reference. Set in
    /// webview_direct_new, removed in webview_direct_destroy.
    struct listener *rotation_listener;

    // Latest coalesced pointer move, guarded by move_lock.
    GMutex move_lock;
    GstEvent *pending_move;
};

static struct webview_direct *view_ref(struct webview_direct *view) {
    g_atomic_ref_count_inc(&view->n_refs);
    return view;
}

static void view_unref(struct webview_direct *view) {
    if (g_atomic_ref_count_dec(&view->n_refs)) {
        if (view->pending_move != NULL) gst_event_unref(view->pending_move);
        g_mutex_clear(&view->move_lock);
        free(view);
    }
}

/* ------------------------------------------------------------------------- */
/* WPEPlatform subclasses                                                    */
/* ------------------------------------------------------------------------- */

typedef struct {
    WPEView parent;
    struct webview_direct *owner;  // WebKit thread only; not a reference.
} FlutterpiWpeView;
typedef struct {
    WPEViewClass parent;
} FlutterpiWpeViewClass;
G_DEFINE_TYPE(FlutterpiWpeView, flutterpi_wpe_view, WPE_TYPE_VIEW)

typedef struct {
    WPEToplevel parent;
} FlutterpiWpeToplevel;
typedef struct {
    WPEToplevelClass parent;
} FlutterpiWpeToplevelClass;
G_DEFINE_TYPE(FlutterpiWpeToplevel, flutterpi_wpe_toplevel, WPE_TYPE_TOPLEVEL)

typedef struct {
    WPEDisplay parent;
    EGLDisplay egl_display;
    WPEDRMDevice *drm_device;
    WPEKeymap *keymap;
} FlutterpiWpeDisplay;
typedef struct {
    WPEDisplayClass parent;
} FlutterpiWpeDisplayClass;
G_DEFINE_TYPE(FlutterpiWpeDisplay, flutterpi_wpe_display, WPE_TYPE_DISPLAY)

static void wait_for_fence(int fd) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    if (fd < 0) return;
    // A sync_file becomes readable once the GPU work behind it is done.
    if (poll(&pfd, 1, 100) == 0) {
        LOG_ERROR("WebKit frame fence did not signal within 100 ms; copying anyway.\n");
    }
}

/// FLUTTERPI_WEBVIEW_SCANOUT=0 keeps the copy. Read once.
static bool scanout_allowed(void) {
    static int allowed = -1;
    if (allowed < 0) {
        const char *env = getenv("FLUTTERPI_WEBVIEW_SCANOUT");
        allowed = env == NULL || strcmp(env, "0") != 0;
    }
    return allowed;
}

/// A WebKit buffer on the display. Released from any thread.
struct scanout_hold {
    WPEView *wpe_view;
    WPEBuffer *buffer;
};

static GMainContext *webkit_context(void);

/// The display rotation in clockwise degrees. WebKit renders in view
/// orientation, so a frame must turn by this much to match the Flutter view.
static int display_rotation(struct webview_direct *view) {
    struct view_geometry geometry;

    compositor_get_view_geometry(view->compositor, &geometry);
    return geometry.rotation.rotate_90  ? 90 :
           geometry.rotation.rotate_180 ? 180 :
           geometry.rotation.rotate_270 ? 270 :
                                          0;
}

static gboolean release_scanout_on_thread(void *userdata) {
    struct scanout_hold *hold = userdata;
    kms_trace("webview released hold=%p to WebKit\n", (void *) hold);
    // WebKit may render into it again now.
    wpe_view_buffer_released(hold->wpe_view, hold->buffer);
    g_object_unref(hold->buffer);
    g_object_unref(hold->wpe_view);
    free(hold);
    return G_SOURCE_REMOVE;
}

/// Display thread (or the pushing thread, if the buffer was replaced before
/// it was shown). The framebuffer is already gone.
static void on_scanout_release(struct dmabuf *dmabuf) {
    g_main_context_invoke_full(webkit_context(), G_PRIORITY_HIGH, release_scanout_on_thread, dmabuf->userdata, NULL);
    dmabuf->userdata = NULL;
}

/// Returns true if the buffer went to the display as is.
static bool try_scanout(struct webview_direct *view, WPEBuffer *buffer, WPEBufferDMABuf *dmabuf_buffer, int fd) {
    uint32_t fourcc = wpe_buffer_dma_buf_get_format(dmabuf_buffer);
    uint64_t modifier = wpe_buffer_dma_buf_get_modifier(dmabuf_buffer);
    struct scanout_hold *hold;
    int ok;

    if (dmabuf_surface_take_import_failed(view->surface)) {
        LOG_ERROR("webview: the display can't scan out WebKit's buffers; copying them instead.\n");
        view->scanout = false;
    }
    if (!view->scanout) return false;

    if ((fourcc != DRM_FORMAT_ARGB8888 && fourcc != DRM_FORMAT_XRGB8888) || modifier != DRM_FORMAT_MOD_LINEAR) {
        if (!view->scanout_logged) {
            LOG_ERROR(
                "webview: WebKit rendered %.4s modifier 0x%016" PRIx64 ", which the display can't take; copying instead.\n",
                (const char *) &fourcc,
                modifier
            );
        }
        view->scanout_logged = true;
        view->scanout = false;
        return false;
    }
    if (!view->scanout_logged) {
        view->scanout_logged = true;
        LOG_STATS(
            "direct scanout of WebKit buffers (%.4s linear %dx%d stride %u)\n",
            (const char *) &fourcc,
            wpe_buffer_get_width(buffer),
            wpe_buffer_get_height(buffer),
            wpe_buffer_dma_buf_get_stride(dmabuf_buffer, 0)
        );
    }

    hold = malloc(sizeof *hold);
    if (hold == NULL) return false;
    hold->wpe_view = g_object_ref(view->wpe_view);
    hold->buffer = g_object_ref(buffer);
    if (kms_trace_enabled()) {
        int idx = -1;
        for (int i = 0; i < 8; i++) {
            if (view->trace_buffers[i] == buffer) { idx = i; break; }
            if (view->trace_buffers[i] == NULL) { view->trace_buffers[i] = buffer; idx = i; break; }
        }
        kms_trace("webview buf#%d -> hold=%p fence=%s\n", idx, (void *) hold, wpe_buffer_get_rendering_fence(buffer) >= 0 ? "yes" : "no");
    }

    ok = dmabuf_surface_push_dmabuf(
        view->surface,
        &(struct dmabuf){
            .format = fourcc == DRM_FORMAT_ARGB8888 ? PIXFMT_ARGB8888 : PIXFMT_XRGB8888,
            .width = wpe_buffer_get_width(buffer),
            .height = wpe_buffer_get_height(buffer),
            .fds = { fd, -1, -1, -1 },
            .offsets = { (int) wpe_buffer_dma_buf_get_offset(dmabuf_buffer, 0) },
            .strides = { (int) wpe_buffer_dma_buf_get_stride(dmabuf_buffer, 0) },
            .has_modifiers = true,
            .modifiers = { modifier },
            .userdata = hold,
        },
        on_scanout_release
    );
    if (ok != 0) {
        // Not pushed, so no release callback; hand it back right away.
        g_object_unref(hold->buffer);
        g_object_unref(hold->wpe_view);
        free(hold);
        LOG_ERROR("webview: could not push WebKit's buffer: %s; copying instead.\n", strerror(ok));
        view->scanout = false;
        return false;
    }
    return true;
}

static void log_frame_stats(struct webview_direct *view, gint64 fence_us) {
    gint64 now = g_get_monotonic_time();
    if (getenv("FLUTTERPI_WEBVIEW_STATS") == NULL) return;
    view->stats_fence_us += fence_us;
    if (fence_us > (gint64) view->stats_fence_max_us) view->stats_fence_max_us = fence_us;
    if (view->stats_start_us == 0) view->stats_start_us = now;
    if (now - view->stats_start_us >= 5000000) {
        guint64 n = view->stats_scanout + view->stats_copied;
        LOG_STATS(
            "%.1f fps: %" PRIu64 " scanned out, %" PRIu64 " copied, %" PRIu64 " without fence"
            "; fence wait avg %.2f ms max %.2f ms\n",
            n * 1e6 / (double) (now - view->stats_start_us),
            view->stats_scanout,
            view->stats_copied,
            view->stats_no_fence,
            n ? view->stats_fence_us / (double) n / 1000.0 : 0.0,
            view->stats_fence_max_us / 1000.0
        );
        view->stats_start_us = now;
        view->stats_scanout = view->stats_copied = view->stats_fence_us = view->stats_fence_max_us = 0;
        view->stats_no_fence = 0;
    }
}

/// Returns true if the display now holds @p buffer (direct scanout).
static bool present_frame(struct webview_direct *view, WPEBuffer *buffer) {
    WPEBufferDMABuf *dmabuf_buffer;
    struct dmabuf dmabuf;
    gint64 fence_start;
    int fd, ok;

    if (!WPE_IS_BUFFER_DMA_BUF(buffer)) {
        if (view->n_not_dmabuf++ == 0) {
            LOG_ERROR("WebKit handed over a %s frame; only DMA-BUF frames are shown.\n", G_OBJECT_TYPE_NAME(buffer));
        }
        return false;
    }
    dmabuf_buffer = WPE_BUFFER_DMA_BUF(buffer);
    if (wpe_buffer_dma_buf_get_n_planes(dmabuf_buffer) != 1) {
        if (view->n_not_dmabuf++ == 0) {
            LOG_ERROR("WebKit handed over a multi-plane frame; only single-plane frames are shown.\n");
        }
        return false;
    }
    fd = wpe_buffer_dma_buf_get_fd(dmabuf_buffer, 0);
    fence_start = g_get_monotonic_time();
    if (wpe_buffer_get_rendering_fence(buffer) < 0) view->stats_no_fence++;
    wait_for_fence(wpe_buffer_get_rendering_fence(buffer));

    if (view->n_frames++ == 0) {
        view->first_frame_us = g_get_monotonic_time();
        LOG_STATS("first frame after %.0f ms\n", (view->first_frame_us - view->created_us) / 1000.0);
    }

    // The Pi's planes cannot turn a buffer by 90 degrees, so a rotated
    // display always takes the copy, which turns the frame.
    int rotation = display_rotation(view);
    if (rotation == 0 && try_scanout(view, buffer, dmabuf_buffer, fd)) {
        view->pushed_rotation = 0;
        view->stats_scanout++;
        log_frame_stats(view, g_get_monotonic_time() - fence_start);
        return true;
    }
    view->stats_copied++;
    log_frame_stats(view, g_get_monotonic_time() - fence_start);

    ok = webview_gpu_copy_dmabuf(
        view->gpu,
        &(struct webview_gpu_source){
            .width = wpe_buffer_get_width(buffer),
            .height = wpe_buffer_get_height(buffer),
            .fourcc = wpe_buffer_dma_buf_get_format(dmabuf_buffer),
            .fd = fd,
            .stride = wpe_buffer_dma_buf_get_stride(dmabuf_buffer, 0),
            .offset = wpe_buffer_dma_buf_get_offset(dmabuf_buffer, 0),
            .modifier = wpe_buffer_dma_buf_get_modifier(dmabuf_buffer),
        },
        rotation,
        &dmabuf
    );
    if (ok == 0) {
        ok = dmabuf_surface_push_dmabuf(view->surface, &dmabuf, webview_gpu_release_dmabuf);
        if (ok != 0) webview_gpu_release_dmabuf(&dmabuf);
        else view->pushed_rotation = rotation;
    } else if (ok != EAGAIN && view->n_copy_failures++ == 0) {
        LOG_ERROR("Could not copy the webview frame on the GPU: %s\n", strerror(ok));
    }
    return false;
}

// A unique completion token, with separate waiting-frame and callback owners.
// Late callbacks compare token identity, never "finish the current frame".
// It holds only the view state, not a displayed buffer or a borrowed surface.
struct frame_completion {
    gatomicrefcount n_refs;
    struct webview_direct *view;
};

static void completion_unref(void *userdata) {
    struct frame_completion *completion = userdata;
    if (g_atomic_ref_count_dec(&completion->n_refs)) {
        view_unref(completion->view);
        free(completion);
    }
}

static void on_frame_scanout(void *userdata);

/// Hands the waiting frame back to WebKit, letting it start the next one.
/// WebKit thread.
static void finish_waiting_frame(struct webview_direct *view) {
    WPEBuffer *buffer = view->waiting_buffer;
    struct frame_completion *completion = view->waiting_completion;
    bool on_screen = view->waiting_on_screen;
    view->waiting_buffer = NULL;
    view->waiting_completion = NULL;
    view->waiting_on_screen = false;
    if (completion != NULL && compositor_cancel_repaint(view->compositor, on_frame_scanout, completion)) {
        completion_unref(completion);  // Callback removed; release its reference.
    }
    if (view->waiting_timeout != NULL) {
        g_source_destroy(view->waiting_timeout);
        g_source_unref(view->waiting_timeout);
        view->waiting_timeout = NULL;
    }
    if (buffer == NULL)
        return;
    if (view->wpe_view != NULL) {
        wpe_view_buffer_rendered(view->wpe_view, buffer);
        // A scanned-out buffer is released when the display lets go of it.
        if (!on_screen)
            wpe_view_buffer_released(view->wpe_view, buffer);
    }
    g_object_unref(buffer);
    if (completion != NULL)
        completion_unref(completion);  // Waiting-frame owner.
}

static gboolean finish_on_thread(void *userdata) {
    struct frame_completion *completion = userdata;
    if (completion->view->waiting_completion == completion)
        finish_waiting_frame(completion->view);
    return G_SOURCE_REMOVE;
}

/// Display thread, at the page flip after the frame was committed.
static void on_frame_scanout(void *userdata) {
    g_main_context_invoke_full(webkit_context(), G_PRIORITY_HIGH, finish_on_thread, userdata, completion_unref);
}

/// Safety net if no flip comes (display off, commit failed early).
static gboolean on_frame_timeout(void *userdata) {
    struct webview_direct *view = userdata;
    // finish_waiting_frame destroys the source; this callback returning
    // REMOVE afterwards is fine.
    finish_waiting_frame(view);
    return G_SOURCE_REMOVE;
}

static void wait_for_frame(struct webview_direct *view, WPEBuffer *buffer, bool on_screen) {
    view->waiting_buffer = g_object_ref(buffer);
    view->waiting_on_screen = on_screen;
    struct frame_completion *completion = g_new0(struct frame_completion, 1);
    g_atomic_ref_count_init(&completion->n_refs);  // Waiting-frame reference.
    completion->view = view_ref(view);
    view->waiting_completion = completion;
    view->waiting_timeout = g_timeout_source_new(100);
    g_source_set_callback(view->waiting_timeout, on_frame_timeout, view, NULL);
    g_source_attach(view->waiting_timeout, webkit_context());

    // Prepare ALL state first: a failed commit may invoke the callback inline.
    g_atomic_ref_count_inc(&completion->n_refs);  // Callback reference.
    if (compositor_request_repaint(view->compositor, on_frame_scanout, completion) != 0) {
        // Error guarantees no callback. Drop its reference, then finish now.
        completion_unref(completion);
        finish_waiting_frame(view);
    }
}

static gboolean flutterpi_wpe_view_render_buffer(
    WPEView *wpe_view,
    WPEBuffer *buffer,
    const WPERectangle *damage_rects,
    guint n_damage_rects,
    GError **error
) {
    struct webview_direct *view = ((FlutterpiWpeView *) wpe_view)->owner;
    (void) damage_rects;
    (void) n_damage_rects;
    (void) error;

    if (view == NULL) {
        // Closing: hand the buffer straight back.
        wpe_view_buffer_rendered(wpe_view, buffer);
        wpe_view_buffer_released(wpe_view, buffer);
        return TRUE;
    }

    // WebKit should not send a frame before the previous one is finished;
    // if it does, finish the old one first.
    finish_waiting_frame(view);
    bool on_screen = present_frame(view, buffer);

    // The copy has finished reading the buffer (webview_gpu waits for the
    // GPU), but WebKit only gets it back at the next page flip, which paces
    // WebKit to the display instead of letting it draw hundreds of frames a
    // second that are never shown. The repaint also puts the frame on screen
    // when Flutter itself is idle. Only this thread holds WebKit buffers.
    wait_for_frame(view, buffer, on_screen);
    return TRUE;
}

static void flutterpi_wpe_view_init(FlutterpiWpeView *self) {
    self->owner = NULL;
}

static void flutterpi_wpe_view_class_init(FlutterpiWpeViewClass *klass) {
    WPE_VIEW_CLASS(klass)->render_buffer = flutterpi_wpe_view_render_buffer;
}

static gboolean resize_view(WPEToplevel *toplevel, WPEView *view, gpointer userdata) {
    int width, height;
    (void) userdata;
    wpe_toplevel_get_size(toplevel, &width, &height);
    wpe_view_resized(view, width, height);
    return FALSE;
}

static gboolean flutterpi_wpe_toplevel_resize(WPEToplevel *toplevel, int width, int height) {
    wpe_toplevel_resized(toplevel, width, height);
    wpe_toplevel_foreach_view(toplevel, resize_view, NULL);
    return TRUE;
}

static void flutterpi_wpe_toplevel_init(FlutterpiWpeToplevel *self) {
    (void) self;
}

static void flutterpi_wpe_toplevel_class_init(FlutterpiWpeToplevelClass *klass) {
    WPE_TOPLEVEL_CLASS(klass)->resize = flutterpi_wpe_toplevel_resize;
}

static gboolean flutterpi_wpe_display_connect(WPEDisplay *display, GError **error) {
    FlutterpiWpeDisplay *self = (FlutterpiWpeDisplay *) display;
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display;
    PFNEGLQUERYDISPLAYATTRIBEXTPROC query_display_attrib;
    PFNEGLQUERYDEVICESTRINGEXTPROC query_device_string;
    const char *primary = NULL, *render = NULL;
    EGLAttrib device = 0;

    get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC) eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (get_platform_display != NULL) {
        self->egl_display = get_platform_display(WD_EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    }
    if (self->egl_display == EGL_NO_DISPLAY || !eglInitialize(self->egl_display, NULL, NULL)) {
        g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED, "Could not open a surfaceless EGL display (0x%x)", eglGetError());
        return FALSE;
    }

    // WebKit allocates its render buffers on this DRM device. Ask EGL which one
    // it is, so WebKit and the copy in webview_gpu use the same GPU.
    query_display_attrib = (PFNEGLQUERYDISPLAYATTRIBEXTPROC) eglGetProcAddress("eglQueryDisplayAttribEXT");
    query_device_string = (PFNEGLQUERYDEVICESTRINGEXTPROC) eglGetProcAddress("eglQueryDeviceStringEXT");
    if (query_display_attrib != NULL && query_device_string != NULL && query_display_attrib(self->egl_display, EGL_DEVICE_EXT, &device)) {
        const char *extensions = query_device_string((EGLDeviceEXT) device, EGL_EXTENSIONS);
        if (extensions != NULL && strstr(extensions, "EGL_EXT_device_drm") != NULL) {
            primary = query_device_string((EGLDeviceEXT) device, EGL_DRM_DEVICE_FILE_EXT);
        }
#ifdef EGL_DRM_RENDER_NODE_FILE_EXT
        if (extensions != NULL && strstr(extensions, "EGL_EXT_device_drm_render_node") != NULL) {
            render = query_device_string((EGLDeviceEXT) device, EGL_DRM_RENDER_NODE_FILE_EXT);
        }
#endif
    }
    if (primary == NULL) primary = "/dev/dri/card0";
    if (render == NULL) render = "/dev/dri/renderD128";
    self->drm_device = wpe_drm_device_new(primary, render);
    LOG_STATS("WebKit renders on %s (%s)\n", render, primary);
    return TRUE;
}

static WPEView *flutterpi_wpe_display_create_view(WPEDisplay *display) {
    WPEView *view = WPE_VIEW(g_object_new(flutterpi_wpe_view_get_type(), "display", display, NULL));
    WPEToplevel *toplevel = WPE_TOPLEVEL(g_object_new(flutterpi_wpe_toplevel_get_type(), "display", display, NULL));
    wpe_view_set_toplevel(view, toplevel);
    g_object_unref(toplevel);
    return view;
}

static gpointer flutterpi_wpe_display_get_egl_display(WPEDisplay *display, GError **error) {
    (void) error;
    return ((FlutterpiWpeDisplay *) display)->egl_display;
}

static WPEDRMDevice *flutterpi_wpe_display_get_drm_device(WPEDisplay *display) {
    return ((FlutterpiWpeDisplay *) display)->drm_device;
}

static WPEKeymap *flutterpi_wpe_display_get_keymap(WPEDisplay *display) {
    FlutterpiWpeDisplay *self = (FlutterpiWpeDisplay *) display;
    if (self->keymap == NULL) self->keymap = wpe_keymap_xkb_new();
    return self->keymap;
}

/// Asks WebKit for buffers the display planes can scan out directly:
/// linear (A|X)RGB8888 on the render device, flagged for scanout. The vc4
/// planes also take VC4_T_TILED, but V3D can't render that.
static WPEBufferFormats *flutterpi_wpe_display_get_preferred_buffer_formats(WPEDisplay *display) {
    FlutterpiWpeDisplay *self = (FlutterpiWpeDisplay *) display;
    WPEBufferFormatsBuilder *builder;
    WPEBufferFormats *formats;

    if (!scanout_allowed() || self->drm_device == NULL) return NULL;

    builder = wpe_buffer_formats_builder_new(self->drm_device);
    wpe_buffer_formats_builder_append_group(builder, self->drm_device, WPE_BUFFER_FORMAT_USAGE_SCANOUT);
    wpe_buffer_formats_builder_append_format(builder, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
    wpe_buffer_formats_builder_append_format(builder, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR);
    formats = wpe_buffer_formats_builder_end(builder);
    wpe_buffer_formats_builder_unref(builder);
    return formats;
}

/// Ask WebKit for a fence with each frame. Without one it hands frames over
/// before its GPU work is done (the fence wait measures ~8 ms), and the
/// direct scanout path has nothing to wait on.
/// FLUTTERPI_WEBVIEW_EXPLICIT_SYNC=0 turns it off.
static gboolean flutterpi_wpe_display_use_explicit_sync(WPEDisplay *display) {
    (void) display;
    return g_strcmp0(getenv("FLUTTERPI_WEBVIEW_EXPLICIT_SYNC"), "0") != 0;
}

static void flutterpi_wpe_display_init(FlutterpiWpeDisplay *self) {
    self->egl_display = EGL_NO_DISPLAY;
}

static void flutterpi_wpe_display_class_init(FlutterpiWpeDisplayClass *klass) {
    WPEDisplayClass *display_class = WPE_DISPLAY_CLASS(klass);
    display_class->connect = flutterpi_wpe_display_connect;
    display_class->create_view = flutterpi_wpe_display_create_view;
    display_class->get_egl_display = flutterpi_wpe_display_get_egl_display;
    display_class->get_drm_device = flutterpi_wpe_display_get_drm_device;
    display_class->get_keymap = flutterpi_wpe_display_get_keymap;
    display_class->get_preferred_buffer_formats = flutterpi_wpe_display_get_preferred_buffer_formats;
    display_class->use_explicit_sync = flutterpi_wpe_display_use_explicit_sync;
}

/* ------------------------------------------------------------------------- */
/* The shared WebKit thread                                                  */
/* ------------------------------------------------------------------------- */

static struct {
    GMutex lock;
    GCond cond;
    bool started, ready;
    GMainContext *context;
    GThread *thread;
    WPEDisplay *display;
    WebKitWebContext *web_context;
    WebKitNetworkSession *network_session;
} shared;

/// WebKit's memory-pressure policy, from the device's RAM (TEL-2980).
/// WebKit's defaults assume a desktop: limit = min(3 GB, RAM), caches freed
/// at 33% of that, never kills its own page, checks every 30 s. On a 1 GB Pi
/// the system runs out long before the page reaches 330 MB. Here the limit is
/// a quarter of RAM (192 MB .. 2 GB): WebKit frees caches and JIT code early,
/// and above the limit it ends its own web process, which the app shows as
/// "the web page process crashed". TELOSNEX_WEBKIT_MEMORY_LIMIT_MB overrides
/// the limit for experiments.
static guint device_ram_mb(void) {
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    return pages > 0 && page_size > 0 ? (guint) ((unsigned long long) pages * (unsigned long long) page_size / (1024ull * 1024ull)) : 1024;
}

static WebKitMemoryPressureSettings *memory_pressure_settings(void) {
    guint ram_mb = device_ram_mb();
    guint limit_mb = ram_mb / 4;
    if (limit_mb < 192) limit_mb = 192;
    if (limit_mb > 2048) limit_mb = 2048;
    const char *override = getenv("TELOSNEX_WEBKIT_MEMORY_LIMIT_MB");
    if (override != NULL && atoi(override) > 0) limit_mb = (guint) atoi(override);

    WebKitMemoryPressureSettings *settings = webkit_memory_pressure_settings_new();
    webkit_memory_pressure_settings_set_memory_limit(settings, limit_mb);
    webkit_memory_pressure_settings_set_conservative_threshold(settings, 0.4);
    webkit_memory_pressure_settings_set_strict_threshold(settings, 0.6);
    webkit_memory_pressure_settings_set_kill_threshold(settings, 1.0);
    webkit_memory_pressure_settings_set_poll_interval(settings, 2.0);
    // Once per process; release builds compile LOG_DEBUG out.
    LOG_ERROR_UNPREFIXED("[flutter-pi] webview: WebKit memory limit %u MB (RAM %u MB)\n", limit_mb, ram_mb);
    return settings;
}

static void *run_webkit_thread(void *userdata) {
    GMainLoop *loop;
    GError *error = NULL;
    WPEDisplay *display;
    (void) userdata;

    g_main_context_push_thread_default(shared.context);

    display = WPE_DISPLAY(g_object_new(flutterpi_wpe_display_get_type(), NULL));
    if (!wpe_display_connect(display, &error)) {
        LOG_ERROR("webview direct: %s\n", error != NULL ? error->message : "could not connect the WPE display");
        g_clear_error(&error);
        g_object_unref(display);
        display = NULL;
    }

    g_mutex_lock(&shared.lock);
    shared.display = display;
    WebKitMemoryPressureSettings *pressure = display != NULL ? memory_pressure_settings() : NULL;
    shared.web_context = display != NULL ? WEBKIT_WEB_CONTEXT(g_object_new(WEBKIT_TYPE_WEB_CONTEXT, NULL)) : NULL;
    if (shared.web_context != NULL) {
        // Network process policy: must be set before the first session.
        webkit_network_session_set_memory_pressure_settings(pressure);
        // Same persistent directories/settings as WebKit's default session,
        // but owned here, for the lifetime of the WebKit thread. The default
        // session has a C++ static destructor: exit() on the platform thread
        // would finalize it on the wrong thread (and abort in WebKit).
        shared.network_session = webkit_network_session_new(NULL, NULL);
        // The cache model is process-global. WebKit 2.54 sets the process-cache
        // capacity when constructing a context, but changing the cache model
        // afterwards only updates the page/resource caches. Set the model on
        // this temporary context, then create the actual context with it in
        // effect. Use public APIs rather than terminating shared web processes.
        webkit_web_context_set_cache_model(shared.web_context, WEBKIT_CACHE_MODEL_DOCUMENT_VIEWER);
        g_object_unref(shared.web_context);
        // Web process policy: a construct-only property of the context.
        shared.web_context = WEBKIT_WEB_CONTEXT(g_object_new(WEBKIT_TYPE_WEB_CONTEXT, "memory-pressure-settings", pressure, NULL));
        // Workers can still legitimately retain processes after their last
        // view closes. DocumentViewer is not a worker-termination policy.
    }
    if (pressure != NULL) webkit_memory_pressure_settings_free(pressure);
    shared.ready = true;
    g_cond_broadcast(&shared.cond);
    g_mutex_unlock(&shared.lock);

    if (display == NULL) {
        g_main_context_pop_thread_default(shared.context);
        return NULL;
    }

    // Runs for the life of the process.
    loop = g_main_loop_new(shared.context, FALSE);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    return NULL;
}

static GMainContext *webkit_context(void) {
    return shared.context;
}

static bool ensure_thread(void) {
    bool ok;
    g_mutex_lock(&shared.lock);
    if (!shared.started) {
        shared.started = true;
        shared.context = g_main_context_new();
        shared.thread = g_thread_new("flutterpi-webkit", run_webkit_thread, NULL);
    }
    while (!shared.ready) g_cond_wait(&shared.cond, &shared.lock);
    ok = shared.display != NULL;
    g_mutex_unlock(&shared.lock);
    return ok;
}

struct sync_call {
    GSourceFunc func;
    void *data;
    GMutex lock;
    GCond cond;
    bool done;
};

static gboolean run_sync_call(void *userdata) {
    struct sync_call *call = userdata;
    call->func(call->data);
    g_mutex_lock(&call->lock);
    call->done = true;
    g_cond_signal(&call->cond);
    g_mutex_unlock(&call->lock);
    return G_SOURCE_REMOVE;
}

/// Runs @func on the WebKit thread and waits for it.
static void call_sync(GSourceFunc func, void *data) {
    struct sync_call call = { .func = func, .data = data, .done = false };

    if (g_thread_self() == shared.thread) {
        func(data);
        return;
    }
    g_mutex_init(&call.lock);
    g_cond_init(&call.cond);
    g_main_context_invoke(shared.context, run_sync_call, &call);
    g_mutex_lock(&call.lock);
    while (!call.done) g_cond_wait(&call.cond, &call.lock);
    g_mutex_unlock(&call.lock);
    g_mutex_clear(&call.lock);
    g_cond_clear(&call.cond);
}

/* ------------------------------------------------------------------------- */
/* Creating and closing views                                                */
/* ------------------------------------------------------------------------- */

struct create_args {
    struct webview_direct *view;
    const char *location;
};

/// Turns the newest pushed frame to the current display rotation, so the page
/// shows right without waiting for WebKit. WebKit draws again only when the
/// page changes; at 180 degrees the size stays the same, so a still page would
/// otherwise stay upside down. At 90 and 270 degrees Flutter also resizes the
/// view, and WebKit's next frame then has the new size.
static gboolean rotate_on_thread(void *userdata) {
    struct webview_direct *view = userdata;
    struct dmabuf_surface_buffer *newest;
    struct dmabuf shown, turned;
    int rotation, delta, ok;

    if (view->web_view == NULL) return G_SOURCE_REMOVE;

    rotation = display_rotation(view);
    if (rotation == view->pushed_rotation) return G_SOURCE_REMOVE;

    newest = dmabuf_surface_ref_newest(view->surface, &shown);
    if (newest == NULL) {
        // Nothing on screen yet; the first frame gets the new rotation.
        return G_SOURCE_REMOVE;
    }

    delta = (rotation - view->pushed_rotation + 360) % 360;
    ok = webview_gpu_copy_dmabuf(
        view->gpu,
        &(struct webview_gpu_source){
            .width = shown.width,
            .height = shown.height,
            .fourcc = get_pixfmt_info(shown.format)->drm_format,
            .fd = shown.fds[0],
            .stride = (uint32_t) shown.strides[0],
            .offset = (uint32_t) shown.offsets[0],
            .modifier = shown.has_modifiers ? shown.modifiers[0] : DRM_FORMAT_MOD_INVALID,
        },
        delta,
        &turned
    );
    // The copy has finished reading the frame.
    dmabuf_surface_buffer_unref(newest);
    if (ok != 0) {
        LOG_ERROR("webview: could not turn the shown frame by %d degrees: %s\n", delta, strerror(ok));
        return G_SOURCE_REMOVE;
    }

    ok = dmabuf_surface_push_dmabuf(view->surface, &turned, webview_gpu_release_dmabuf);
    if (ok != 0) {
        webview_gpu_release_dmabuf(&turned);
        return G_SOURCE_REMOVE;
    }
    view->pushed_rotation = rotation;

    // Put it on screen even if Flutter has nothing new to draw. EAGAIN (no
    // frame yet) and EBUSY are fine: the next frame shows it.
    compositor_request_repaint(view->compositor, NULL, NULL);
    return G_SOURCE_REMOVE;
}

static void view_unref_void(void *userdata) {
    view_unref(userdata);
}

/// Any thread: the thread that changed the rotation.
static enum listener_return on_rotation_changed(void *arg, void *userdata) {
    struct webview_direct *view = userdata;
    (void) arg;

    g_main_context_invoke_full(webkit_context(), G_PRIORITY_HIGH, rotate_on_thread, view_ref(view), view_unref_void);
    return kNoAction;
}

static gboolean create_on_thread(void *userdata) {
    struct create_args *args = userdata;
    struct webview_direct *view = args->view;
    WebKitWebView *web_view;
    WPEView *wpe_view;

    web_view = WEBKIT_WEB_VIEW(g_object_new(
        WEBKIT_TYPE_WEB_VIEW,
        "web-context",
        shared.web_context,
        "network-session",
        shared.network_session,
        "display",
        shared.display,
        NULL
    ));
    wpe_view = webkit_web_view_get_wpe_view(web_view);
    if (wpe_view == NULL || !G_TYPE_CHECK_INSTANCE_TYPE(wpe_view, flutterpi_wpe_view_get_type())) {
        LOG_ERROR("webview direct: WebKit did not create its view on the flutter-pi display.\n");
        g_object_unref(web_view);
        return G_SOURCE_REMOVE;
    }

    view->web_view = web_view;
    view->wpe_view = wpe_view;
    view->created_us = g_get_monotonic_time();
    ((FlutterpiWpeView *) wpe_view)->owner = view;

    webkit_settings_set_enable_webaudio(webkit_web_view_get_settings(web_view), TRUE);
    // Scroll physics come from Flutter, which sends precise pixel deltas each
    // frame. WebKit's own scroll animation would smooth them a second time,
    // making the page lag behind the fingers.
    webkit_settings_set_enable_smooth_scrolling(webkit_web_view_get_settings(web_view), FALSE);
    // Below 2 GB RAM, no back/forward page cache (TEL-2980). The cache keeps
    // the page that was left alive, in its own process after a cross-site
    // navigation: on 2026-11-30 a 1 GB Pi had five page processes and full
    // swap for 40 s while one news page loaded. Back then reloads the page.
    if (device_ram_mb() < 2048) {
        webkit_settings_set_enable_page_cache(webkit_web_view_get_settings(web_view), FALSE);
    }
    if (view->configure != NULL) {
        view->configure(G_OBJECT(web_view), view->userdata);
    }

    wpe_toplevel_resize(wpe_view_get_toplevel(wpe_view), view->width, view->height);
    wpe_view_map(wpe_view);
    wpe_view_focus_in(wpe_view);

    if (args->location != NULL && args->location[0] != '\0') {
        webkit_web_view_load_uri(web_view, args->location);
    }
    return G_SOURCE_REMOVE;
}

struct webview_direct *webview_direct_new(
    struct webview_gpu *gpu,
    struct dmabuf_surface *surface,
    struct compositor *compositor,
    int width,
    int height,
    const char *location,
    webview_direct_configure_cb configure,
    void *userdata
) {
    struct webview_direct *view;

    if (gpu == NULL || surface == NULL || compositor == NULL || width <= 0 || height <= 0) {
        LOG_ERROR("webview direct: needs the GPU frame path, a plane surface, and a size.\n");
        return NULL;
    }
    if (!ensure_thread()) {
        return NULL;
    }

    view = calloc(1, sizeof *view);
    if (view == NULL) return NULL;
    g_atomic_ref_count_init(&view->n_refs);
    g_mutex_init(&view->move_lock);
    view->gpu = gpu;
    view->surface = surface;
    view->compositor = compositor;
    view->scanout = scanout_allowed();
    view->width = width;
    view->height = height;
    view->configure = configure;
    view->userdata = userdata;

    call_sync(create_on_thread, &(struct create_args){ .view = view, .location = location });
    if (view->web_view == NULL) {
        view_unref(view);
        return NULL;
    }

    // Without the listener a still page keeps its old rotation until it
    // changes; the view still works.
    view->rotation_listener = compositor_listen_rotation(compositor, on_rotation_changed, view_unref_void, view_ref(view));
    if (view->rotation_listener == NULL) {
        view_unref(view);  // The listener's reference.
        LOG_ERROR("webview direct: could not listen for display rotation.\n");
    }
    return view;
}

static gboolean destroy_on_thread(void *userdata) {
    struct webview_direct *view = userdata;
    WebKitWebView *web_view = view->web_view;
    WebKitUserContentManager *manager;
    gint64 now = g_get_monotonic_time();

    if (web_view == NULL) return G_SOURCE_REMOVE;

    // After this, render_buffer still returns buffers to WebKit but no longer
    // touches the surface, and no signal reaches the owner's userdata.
    ((FlutterpiWpeView *) view->wpe_view)->owner = NULL;
    finish_waiting_frame(view);
    manager = webkit_web_view_get_user_content_manager(web_view);
    if (view->userdata != NULL) {
        WebKitBackForwardList *history = webkit_web_view_get_back_forward_list(web_view);
        g_signal_handlers_disconnect_by_data(web_view, view->userdata);
        if (manager != NULL) g_signal_handlers_disconnect_by_data(manager, view->userdata);
        // WebKit can keep the list alive past the view's last unref.
        if (history != NULL) g_signal_handlers_disconnect_by_data(history, view->userdata);
    }

    LOG_STATS(
        "closed after %.1f s, %" G_GUINT64_FORMAT " frames (%.1f fps)\n",
        (now - view->created_us) / 1e6,
        view->n_frames,
        view->first_frame_us != 0 && now > view->first_frame_us ? view->n_frames / ((now - view->first_frame_us) / 1e6) : 0.0
    );

    view->web_view = NULL;
    view->wpe_view = NULL;
    wpe_view_unmap(webkit_web_view_get_wpe_view(web_view));
    g_object_unref(web_view);
    return G_SOURCE_REMOVE;
}

void webview_direct_destroy(struct webview_direct *view) {
    if (view == NULL) return;
    if (view->rotation_listener != NULL) {
        // Drops the listener's reference. A queued rotate task keeps its own
        // and does nothing once destroy_on_thread has run.
        compositor_unlisten_rotation(view->compositor, view->rotation_listener);
        view->rotation_listener = NULL;
    }
    call_sync(destroy_on_thread, view);
    view_unref(view);
}

/* ------------------------------------------------------------------------- */
/* Page control                                                              */
/* ------------------------------------------------------------------------- */

struct resize_task {
    struct webview_direct *view;
    int width, height;
};

static gboolean run_resize_task(void *userdata) {
    struct resize_task *task = userdata;
    struct webview_direct *view = task->view;
    if (view->web_view == NULL) return G_SOURCE_REMOVE;
    view->width = task->width;
    view->height = task->height;
    wpe_toplevel_resize(wpe_view_get_toplevel(view->wpe_view), view->width, view->height);
    LOG_STATS("viewport resized to %dx%d (existing document).\n", view->width, view->height);
    return G_SOURCE_REMOVE;
}

static void destroy_resize_task(void *userdata) {
    struct resize_task *task = userdata;
    view_unref(task->view);
    g_free(task);
}

int webview_direct_resize(struct webview_direct *view, int width, int height) {
    if (width < 1 || width > 4096 || height < 1 || height > 4096) return EINVAL;
    struct resize_task *task = g_new0(struct resize_task, 1);
    task->view = view_ref(view);
    task->width = width;
    task->height = height;
    g_main_context_invoke_full(shared.context, G_PRIORITY_DEFAULT, run_resize_task, task, destroy_resize_task);
    return 0;
}

enum page_task_type { kLoadUrl, kLoadBytes, kRunJavaScript, kAddUserScript };

struct page_task {
    struct webview_direct *view;
    enum page_task_type type;
    char *string;
    GBytes *bytes;
};

static void destroy_page_task(void *userdata) {
    struct page_task *task = userdata;
    view_unref(task->view);
    g_free(task->string);
    if (task->bytes != NULL) g_bytes_unref(task->bytes);
    g_free(task);
}

static gboolean run_page_task(void *userdata) {
    struct page_task *task = userdata;
    WebKitWebView *web_view = task->view->web_view;
    if (web_view == NULL) return G_SOURCE_REMOVE;
    switch (task->type) {
        case kLoadUrl: webkit_web_view_load_uri(web_view, task->string); break;
        case kLoadBytes: webkit_web_view_load_bytes(web_view, task->bytes, NULL, NULL, NULL); break;
        case kRunJavaScript: webkit_web_view_evaluate_javascript(web_view, task->string, -1, NULL, NULL, NULL, NULL, NULL); break;
        case kAddUserScript: {
            WebKitUserContentManager *manager = webkit_web_view_get_user_content_manager(web_view);
            WebKitUserScript *script;
            if (manager == NULL) break;
            script = webkit_user_script_new(
                task->string,
                WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
                NULL,
                NULL
            );
            webkit_user_content_manager_add_script(manager, script);
            webkit_user_script_unref(script);
            break;
        }
    }
    return G_SOURCE_REMOVE;
}

static int queue_page_task(struct webview_direct *view, enum page_task_type type, char *string, GBytes *bytes) {
    struct page_task *task = g_new0(struct page_task, 1);
    task->view = view_ref(view);
    task->type = type;
    task->string = string;
    task->bytes = bytes;
    g_main_context_invoke_full(shared.context, G_PRIORITY_DEFAULT, run_page_task, task, destroy_page_task);
    return 0;
}

int webview_direct_load_url(struct webview_direct *view, const char *url) {
    return queue_page_task(view, kLoadUrl, g_strdup(url), NULL);
}

int webview_direct_load_bytes(struct webview_direct *view, const uint8_t *data, size_t size) {
    return queue_page_task(view, kLoadBytes, NULL, g_bytes_new(data, size));
}

int webview_direct_run_javascript(struct webview_direct *view, const char *source) {
    return queue_page_task(view, kRunJavaScript, g_strdup(source), NULL);
}

struct stop_task {
    struct webview_direct *view;
    void (*done)(void *userdata);
    void *userdata;
};

static gboolean run_stop_task(void *userdata) {
    struct stop_task *task = userdata;
    if (task->view->web_view != NULL) webkit_web_view_stop_loading(task->view->web_view);
    task->done(task->userdata);
    return G_SOURCE_REMOVE;
}

static void destroy_stop_task(void *userdata) {
    struct stop_task *task = userdata;
    view_unref(task->view);
    g_free(task);
}

int webview_direct_stop_loading(struct webview_direct *view, void (*done)(void *userdata), void *userdata) {
    struct stop_task *task = g_new0(struct stop_task, 1);
    task->view = view_ref(view);
    task->done = done;
    task->userdata = userdata;
    g_main_context_invoke_full(shared.context, G_PRIORITY_DEFAULT, run_stop_task, task, destroy_stop_task);
    return 0;
}

struct clear_task {
    void (*done)(const char *error, void *userdata);
    void *userdata;
};

static void on_data_cleared(GObject *manager, GAsyncResult *result, void *userdata) {
    struct clear_task *task = userdata;
    GError *error = NULL;
    if (webkit_website_data_manager_clear_finish(WEBKIT_WEBSITE_DATA_MANAGER(manager), result, &error)) {
        task->done(NULL, task->userdata);
    } else {
        task->done(error != NULL ? error->message : "WebKit did not clear the website data", task->userdata);
    }
    g_clear_error(&error);
    g_free(task);
}

static gboolean run_clear_task(void *userdata) {
    // A timespan of 0 is all data, not only recent data.
    webkit_website_data_manager_clear(
        webkit_network_session_get_website_data_manager(shared.network_session),
        WEBKIT_WEBSITE_DATA_ALL,
        0,
        NULL,
        on_data_cleared,
        userdata
    );
    return G_SOURCE_REMOVE;
}

int webview_direct_clear_data(void (*done)(const char *error, void *userdata), void *userdata) {
    // Data of an earlier run is on disk even if this run opened no view.
    if (!ensure_thread()) return EIO;
    struct clear_task *task = g_new0(struct clear_task, 1);
    task->done = done;
    task->userdata = userdata;
    g_main_context_invoke(shared.context, run_clear_task, task);
    return 0;
}

int webview_direct_add_user_script(struct webview_direct *view, const char *source) {
    return queue_page_task(view, kAddUserScript, g_strdup(source), NULL);
}

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

static WPEModifiers modifiers_from_navigation(GstEvent *event) {
    GstNavigationModifierType state = 0;
    WPEModifiers modifiers = 0;
    if (!gst_navigation_event_parse_modifier_state(event, &state)) return 0;
    if (state & GST_NAVIGATION_MODIFIER_SHIFT_MASK) modifiers |= WPE_MODIFIER_KEYBOARD_SHIFT;
    if (state & GST_NAVIGATION_MODIFIER_LOCK_MASK) modifiers |= WPE_MODIFIER_KEYBOARD_CAPS_LOCK;
    if (state & GST_NAVIGATION_MODIFIER_CONTROL_MASK) modifiers |= WPE_MODIFIER_KEYBOARD_CONTROL;
    if (state & GST_NAVIGATION_MODIFIER_MOD1_MASK) modifiers |= WPE_MODIFIER_KEYBOARD_ALT;
    if (state & (GST_NAVIGATION_MODIFIER_META_MASK | GST_NAVIGATION_MODIFIER_SUPER_MASK)) modifiers |= WPE_MODIFIER_KEYBOARD_META;
    if (state & GST_NAVIGATION_MODIFIER_BUTTON1_MASK) modifiers |= WPE_MODIFIER_POINTER_BUTTON1;
    if (state & GST_NAVIGATION_MODIFIER_BUTTON2_MASK) modifiers |= WPE_MODIFIER_POINTER_BUTTON2;
    if (state & GST_NAVIGATION_MODIFIER_BUTTON3_MASK) modifiers |= WPE_MODIFIER_POINTER_BUTTON3;
    if (state & GST_NAVIGATION_MODIFIER_BUTTON4_MASK) modifiers |= WPE_MODIFIER_POINTER_BUTTON4;
    if (state & GST_NAVIGATION_MODIFIER_BUTTON5_MASK) modifiers |= WPE_MODIFIER_POINTER_BUTTON5;
    return modifiers;
}

static guint32 event_time(void) {
    return (guint32) (g_get_monotonic_time() / 1000);
}

static guint keyval_from_name(const char *key) {
    xkb_keysym_t keysym = XKB_KEY_NoSymbol;
    // One character: the character itself ("a", "é", "1"). Longer: a keysym
    // name ("Return", "BackSpace", "Left").
    if (g_utf8_strlen(key, -1) == 1) {
        keysym = xkb_utf32_to_keysym(g_utf8_get_char(key));
    }
    if (keysym == XKB_KEY_NoSymbol) {
        keysym = xkb_keysym_from_name(key, XKB_KEYSYM_NO_FLAGS);
    }
    if (keysym == XKB_KEY_NoSymbol) {
        keysym = xkb_keysym_from_name(key, XKB_KEYSYM_CASE_INSENSITIVE);
    }
    return keysym;
}

static guint keycode_for_keyval(guint keyval) {
    WPEKeymap *keymap = wpe_display_get_keymap(shared.display);
    WPEKeymapEntry *entries = NULL;
    guint n_entries = 0, keycode = 0;
    if (keymap != NULL && wpe_keymap_get_entries_for_keyval(keymap, keyval, &entries, &n_entries) && n_entries > 0) {
        keycode = entries[0].keycode;
    }
    g_free(entries);
    return keycode;
}

static WPEEvent *wpe_event_from_navigation(WPEView *wpe_view, GstEvent *event) {
    WPEModifiers modifiers = modifiers_from_navigation(event);
    guint32 time = event_time();
    double x = 0, y = 0, delta_x = 0, delta_y = 0;
    const char *key = NULL;
    guint touch_id = 0;
    int button = 0;

    switch (gst_navigation_event_get_type(event)) {
        case GST_NAVIGATION_EVENT_MOUSE_MOVE:
            if (!gst_navigation_event_parse_mouse_move_event(event, &x, &y)) return NULL;
            return wpe_event_pointer_move_new(WPE_EVENT_POINTER_MOVE, wpe_view, WPE_INPUT_SOURCE_MOUSE, time, modifiers, x, y, 0, 0);
        case GST_NAVIGATION_EVENT_MOUSE_BUTTON_PRESS:
            if (!gst_navigation_event_parse_mouse_button_event(event, &button, &x, &y)) return NULL;
            if (button <= 0) button = WPE_BUTTON_PRIMARY;
            return wpe_event_pointer_button_new(
                WPE_EVENT_POINTER_DOWN,
                wpe_view,
                WPE_INPUT_SOURCE_MOUSE,
                time,
                modifiers,
                (guint) button,
                x,
                y,
                wpe_view_compute_press_count(wpe_view, x, y, (guint) button, time)
            );
        case GST_NAVIGATION_EVENT_MOUSE_BUTTON_RELEASE:
            if (!gst_navigation_event_parse_mouse_button_event(event, &button, &x, &y)) return NULL;
            if (button <= 0) button = WPE_BUTTON_PRIMARY;
            return wpe_event_pointer_button_new(WPE_EVENT_POINTER_UP, wpe_view, WPE_INPUT_SOURCE_MOUSE, time, modifiers, (guint) button, x, y, 0);
        case GST_NAVIGATION_EVENT_MOUSE_SCROLL:
            if (!gst_navigation_event_parse_mouse_scroll_event(event, &x, &y, &delta_x, &delta_y)) return NULL;
            // Same sign as the old path: negative delta_y advances down the page.
            // Pixel deltas, so touch drags track the finger exactly.
            return wpe_event_scroll_new(wpe_view, WPE_INPUT_SOURCE_MOUSE, time, modifiers, delta_x, delta_y, TRUE, FALSE, x, y);
        case GST_NAVIGATION_EVENT_TOUCH_DOWN:
        case GST_NAVIGATION_EVENT_TOUCH_MOTION:
        case GST_NAVIGATION_EVENT_TOUCH_UP: {
            WPEEventType type = gst_navigation_event_get_type(event) == GST_NAVIGATION_EVENT_TOUCH_DOWN ? WPE_EVENT_TOUCH_DOWN :
                                gst_navigation_event_get_type(event) == GST_NAVIGATION_EVENT_TOUCH_UP   ? WPE_EVENT_TOUCH_UP :
                                                                                                          WPE_EVENT_TOUCH_MOVE;
            // Touch-up has its own parser; the generic one asserts on it.
            if (type == WPE_EVENT_TOUCH_UP ? !gst_navigation_event_parse_touch_up_event(event, &touch_id, &x, &y)
                                           : !gst_navigation_event_parse_touch_event(event, &touch_id, &x, &y, NULL)) {
                return NULL;
            }
            return wpe_event_touch_new(type, wpe_view, WPE_INPUT_SOURCE_TOUCHSCREEN, time, modifiers, touch_id, x, y);
        }
        case GST_NAVIGATION_EVENT_KEY_PRESS:
        case GST_NAVIGATION_EVENT_KEY_RELEASE: {
            guint keyval;
            if (!gst_navigation_event_parse_key_event(event, &key) || key == NULL) return NULL;
            keyval = keyval_from_name(key);
            if (keyval == XKB_KEY_NoSymbol) {
                LOG_DEBUG("webview direct: unknown key \"%s\"\n", key);
                return NULL;
            }
            return wpe_event_keyboard_new(
                gst_navigation_event_get_type(event) == GST_NAVIGATION_EVENT_KEY_PRESS ? WPE_EVENT_KEYBOARD_KEY_DOWN : WPE_EVENT_KEYBOARD_KEY_UP,
                wpe_view,
                WPE_INPUT_SOURCE_KEYBOARD,
                time,
                modifiers,
                keycode_for_keyval(keyval),
                keyval
            );
        }
        default:
            // Touch frames carry nothing here: each touch point goes to WebKit
            // as it arrives.
            return NULL;
    }
}

struct input_task {
    struct webview_direct *view;
    GstEvent *event;  // NULL: take the pending pointer move.
};

static void destroy_input_task(void *userdata) {
    struct input_task *task = userdata;
    if (task->event != NULL) gst_event_unref(task->event);
    view_unref(task->view);
    g_free(task);
}

static gboolean run_input_task(void *userdata) {
    struct input_task *task = userdata;
    struct webview_direct *view = task->view;
    GstEvent *event = task->event;
    WPEEvent *wpe_event;

    if (event == NULL) {
        g_mutex_lock(&view->move_lock);
        event = view->pending_move;
        view->pending_move = NULL;
        g_mutex_unlock(&view->move_lock);
        task->event = event;
    }
    if (event == NULL || view->wpe_view == NULL) return G_SOURCE_REMOVE;

    wpe_event = wpe_event_from_navigation(view->wpe_view, event);
    if (wpe_event != NULL) {
        wpe_view_event(view->wpe_view, wpe_event);
        wpe_event_unref(wpe_event);
    }
    return G_SOURCE_REMOVE;
}

int webview_direct_send_navigation_event(struct webview_direct *view, GstEvent *event) {
    struct input_task *task;

    if (view == NULL || event == NULL) {
        if (event != NULL) gst_event_unref(event);
        return EINVAL;
    }

    if (gst_navigation_event_get_type(event) == GST_NAVIGATION_EVENT_MOUSE_MOVE) {
        // Only the newest move matters; queue one task per burst.
        bool queued;
        g_mutex_lock(&view->move_lock);
        queued = view->pending_move != NULL;
        if (queued) gst_event_unref(view->pending_move);
        view->pending_move = event;
        g_mutex_unlock(&view->move_lock);
        if (queued) return 0;
        event = NULL;
    }

    task = g_new0(struct input_task, 1);
    task->view = view_ref(view);
    task->event = event;
    g_main_context_invoke_full(shared.context, G_PRIORITY_DEFAULT, run_input_task, task, destroy_input_task);
    return 0;
}
