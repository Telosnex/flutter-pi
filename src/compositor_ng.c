// SPDX-License-Identifier: MIT
/*
 * compositor-ng
 *
 * - a reimplementation of the flutter compositor
 * - takes flutter layers as input, composits them into multiple hw planes, outputs them to the modesetting interface
 *
 * Copyright (c) 2022, Hannes Winkler <hanneswinkler2000@web.de>
 */

#define _GNU_SOURCE
#include "compositor_ng.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>

#include <pthread.h>
#include <semaphore.h>

#include <flutter_embedder.h>
#include <systemd/sd-event.h>

#include "cursor.h"
#include "dummy_render_surface.h"
#include "flutter-pi.h"
#include "frame_scheduler.h"
#include "modesetting.h"
#include "notifier_listener.h"
#include "pixel_format.h"
#include "render_surface.h"
#include "surface.h"
#include "tracer.h"
#include "util/collection.h"
#include "util/dynarray.h"
#include "util/logging.h"
#include "util/refcounting.h"
#include "window.h"

#include "config.h"

#ifdef HAVE_GBM
    #include <gbm.h>
#endif

#ifdef HAVE_EGL_GLES2
    #include "egl.h"
    #include "egl_gbm_render_surface.h"
    #include "gl_renderer.h"
#endif

#ifdef HAVE_VULKAN
    #include "vk_gbm_render_surface.h"
    #include "vk_renderer.h"
#endif

/**
 * @brief A nicer, ref-counted version of the FlutterLayer's passed by the engine to the present layer callback.
 *
 * Differences to the FlutterLayer's passed to the present layer callback:
 *  - for platform views:
 *    - struct platform_view* object as the platform view instead of int64_t view id
 *    - position is given as a quadrilateral or axis-aligned rectangle instead of a bunch of (broken) transforms
 *    - same for clip rects
 *    - opacity and rotation as individual numbers
 *  - for backing stores:
 *    - struct render_surface* object instead of FlutterBackingStore
 *    - offset & size as as a struct aa_rect
 *  - refcounted
 */

struct fl_layer_composition *fl_layer_composition_new(size_t n_layers) {
    struct fl_layer_composition *composition;
    struct fl_layer *layers;

    composition = calloc(1, (sizeof *composition) + (n_layers * sizeof *layers));
    if (composition == NULL) {
        return NULL;
    }

    composition->n_refs = REFCOUNT_INIT_1;
    composition->n_layers = n_layers;
    return composition;
}

size_t fl_layer_composition_get_n_layers(struct fl_layer_composition *composition) {
    ASSERT_NOT_NULL(composition);
    return composition->n_layers;
}

struct fl_layer *fl_layer_composition_peek_layer(struct fl_layer_composition *composition, int layer) {
    ASSERT_NOT_NULL(composition);
    ASSERT_NOT_NULL(composition->layers);
    assert(layer >= 0 && layer < composition->n_layers);
    return composition->layers + layer;
}

void fl_layer_composition_destroy(struct fl_layer_composition *composition) {
    ASSERT_NOT_NULL(composition);

    for (int i = 0; i < composition->n_layers; i++) {
        if (composition->layers[i].surface != NULL)
            surface_unref(composition->layers[i].surface);
        if (composition->layers[i].props.clip_rects != NULL) {
            free(composition->layers[i].props.clip_rects);
        }
    }

    free(composition);
}

DEFINE_REF_OPS(fl_layer_composition, n_refs)

/**
 * @brief The flutter compositor. Responsible for taking the FlutterLayers, processing them into a struct fl_layer_composition*, then passing
 * those to the window so it can show it on screen.
 *
 * Right now this is only supports a single output screen only, but in the future we might add multi-screen support.
 * (Possibly one Flutter Engine per view)
 */
struct compositor {
    refcount_t n_refs;
    pthread_mutex_t mutex;

    struct tracer *tracer;
    struct window *main_window;
    struct util_dynarray views;

    FlutterCompositor flutter_compositor;

    struct vec2f cursor_pos;

    /// Notified (argument NULL) after the rotation changed.
    struct notifier rotation_notifier;
};

struct platform_view_with_id {
    int64_t id;
    struct surface *surface;
};

static bool on_flutter_present_layers(const FlutterLayer **layers, size_t layers_count, void *userdata);

static bool
on_flutter_create_backing_store(const FlutterBackingStoreConfig *config, FlutterBackingStore *backing_store_out, void *userdata);

static bool on_flutter_collect_backing_store(const FlutterBackingStore *fl_store, void *userdata);

MUST_CHECK struct compositor *compositor_new(struct tracer *tracer, struct window *main_window) {
    struct compositor *compositor;
    int ok;

    compositor = malloc(sizeof *compositor);
    if (compositor == NULL) {
        goto fail_return_null;
    }

    ok = pthread_mutex_init(&compositor->mutex, NULL);
    if (ok != 0) {
        goto fail_free_compositor;
    }

    ok = change_notifier_init(&compositor->rotation_notifier);
    if (ok != 0) {
        goto fail_destroy_mutex;
    }

    util_dynarray_init(&compositor->views);

    compositor->n_refs = REFCOUNT_INIT_1;
    compositor->main_window = window_ref(main_window);

    // just so we get an error if the FlutterCompositor struct was updated
    COMPILE_ASSERT(sizeof(FlutterCompositor) == 24 || sizeof(FlutterCompositor) == 48);
    memset(&compositor->flutter_compositor, 0, sizeof(FlutterCompositor));

    compositor->flutter_compositor.struct_size = sizeof(FlutterCompositor);
    compositor->flutter_compositor.user_data = compositor;
    compositor->flutter_compositor.create_backing_store_callback = on_flutter_create_backing_store;
    compositor->flutter_compositor.collect_backing_store_callback = on_flutter_collect_backing_store;
    compositor->flutter_compositor.present_layers_callback = on_flutter_present_layers;
    compositor->flutter_compositor.avoid_backing_store_cache = true;

    compositor->tracer = tracer_ref(tracer);
    compositor->cursor_pos = VEC2F(0, 0);
    return compositor;

fail_destroy_mutex:
    pthread_mutex_destroy(&compositor->mutex);

fail_free_compositor:
    free(compositor);

fail_return_null:
    return NULL;
}

void compositor_destroy(struct compositor *compositor) {
    util_dynarray_foreach(&compositor->views, struct platform_view_with_id, view) {
        surface_unref(view->surface);
    }
    util_dynarray_fini(&compositor->views);
    notifier_deinit(&compositor->rotation_notifier);
    tracer_unref(compositor->tracer);
    window_unref(compositor->main_window);
    pthread_mutex_destroy(&compositor->mutex);
    free(compositor);
}

DEFINE_REF_OPS(compositor, n_refs)

DEFINE_STATIC_LOCK_OPS(compositor, mutex)

void compositor_get_view_geometry(struct compositor *compositor, struct view_geometry *view_geometry_out) {
    *view_geometry_out = window_get_view_geometry(compositor->main_window);
}

int compositor_set_rotation(struct compositor *compositor, drm_plane_transform_t rotation) {
    int ok;

    ASSERT_NOT_NULL(compositor);

    ok = window_set_rotation(compositor->main_window, rotation);
    if (ok != 0) {
        return ok;
    }

    // The window now has the new rotation, so a listener that reads the
    // geometry sees it. The argument is NULL: a change notifier keeps the
    // last argument and passes it to new listeners as well.
    notifier_notify(&compositor->rotation_notifier, NULL);
    return 0;
}

struct listener *compositor_listen_rotation(struct compositor *compositor, listener_cb_t notify, void_callback_t destroy, void *userdata) {
    ASSERT_NOT_NULL(compositor);
    return notifier_listen(&compositor->rotation_notifier, notify, destroy, userdata);
}

int compositor_unlisten_rotation(struct compositor *compositor, struct listener *listener) {
    ASSERT_NOT_NULL(compositor);
    return notifier_unlisten(&compositor->rotation_notifier, listener);
}

ATTR_PURE double compositor_get_refresh_rate(struct compositor *compositor) {
    return window_get_refresh_rate(compositor->main_window);
}

int compositor_get_next_vblank(struct compositor *compositor, uint64_t *next_vblank_ns_out) {
    ASSERT_NOT_NULL(compositor);
    ASSERT_NOT_NULL(next_vblank_ns_out);
    return window_get_next_vblank(compositor->main_window, next_vblank_ns_out);
}

static int compositor_push_composition(struct compositor *compositor, struct fl_layer_composition *composition) {
    int ok;

    TRACER_BEGIN(compositor->tracer, "window_push_composition");
    ok = window_push_composition(compositor->main_window, composition);
    TRACER_END(compositor->tracer, "window_push_composition");

    return ok;
}

static void fill_platform_view_layer_props(
    struct fl_layer_props *props_out,
    const FlutterPoint *offset,
    const FlutterSize *size,
    const FlutterPlatformViewMutation **mutations,
    size_t n_mutations,
    const struct mat3f *display_to_view_transform,
    const struct mat3f *view_to_display_transform,
    double device_pixel_ratio
) {
    (void) view_to_display_transform;

    /**
	 * inversion for
	 * ```
	 * const auto transformed_layer_bounds =
     *     root_surface_transformation_.mapRect(layer_bounds);
	 * ```
	 */

    struct quad quad = transform_aa_rect(
        FLUTTER_TRANSFORM_AS_MAT3F(*display_to_view_transform),
        (struct aa_rect){ .offset.x = offset->x, .offset.y = offset->y, .size.x = size->width, .size.y = size->height }
    );

    struct aa_rect rect = quad_get_aa_bounding_rect(quad);

    /**
	 * inversion for
	 * ```
	 * const auto layer_bounds =
     *     SkRect::MakeXYWH(params.finalBoundingRect().x(),
     *                      params.finalBoundingRect().y(),
     *                      params.sizePoints().width() * device_pixel_ratio_,
     *                      params.sizePoints().height() * device_pixel_ratio_
     *     );
	 * ```
	 */

    rect.size.x /= device_pixel_ratio;
    rect.size.y /= device_pixel_ratio;

    // okay, now we have the params.finalBoundingRect().x() in aa_back_transformed.x and
    // params.finalBoundingRect().y() in aa_back_transformed.y.
    // those are flutter view coordinates, so we still need to transform them to display coordinates.

    // However, there are also calculated as a side-product of calculating the size of the quadrangle.
    // So we'll avoid calculating them for now. Calculation of the size may fail when the offset
    // given to `SceneBuilder.addPlatformView` (https://api.flutter.dev/flutter/dart-ui/SceneBuilder/addPlatformView.html)
    // is not zero. (Don't really know what to do in that case)

    rect.offset.x = 0;
    rect.offset.y = 0;
    quad = get_quad(rect);

    double rotation = 0, opacity = 1;
    for (int i = n_mutations - 1; i >= 0; i--) {
        if (mutations[i]->type == kFlutterPlatformViewMutationTypeTransformation) {
            quad = transform_quad(FLUTTER_TRANSFORM_AS_MAT3F(mutations[i]->transformation), quad);

            double rotz = atan2(mutations[i]->transformation.skewX, mutations[i]->transformation.scaleX) * 180.0 / M_PI;
            if (rotz < 0) {
                rotz += 360;
            }

            rotation += rotz;
        } else if (mutations[i]->type == kFlutterPlatformViewMutationTypeOpacity) {
            opacity *= mutations[i]->opacity;
        }
    }

    rotation = fmod(rotation, 360.0);

    // A quad is axis-aligned when its left and right edges are vertical and its
    // top and bottom edges are horizontal. Epsilon because these coordinates come
    // out of float matrix math and exact equality does not survive a device pixel
    // ratio multiply.
    //
    // Upstream left this as a TODO and zeroed the rect unconditionally, which
    // hands every platform view a 0x0 destination: the surface scans out a valid
    // buffer into nothing. Always pass the bounding rect - for a genuinely
    // rotated view it is still a much better destination than zero.
    {
        const double eps = 0.01;
        bool left_edge_vertical = fabs(quad.top_left.x - quad.bottom_left.x) < eps;
        bool right_edge_vertical = fabs(quad.top_right.x - quad.bottom_right.x) < eps;
        bool top_edge_horizontal = fabs(quad.top_left.y - quad.top_right.y) < eps;
        bool bottom_edge_horizontal = fabs(quad.bottom_left.y - quad.bottom_right.y) < eps;

        props_out->is_aa_rect = left_edge_vertical && right_edge_vertical && top_edge_horizontal &&
                                bottom_edge_horizontal;
        props_out->aa_rect = quad_get_aa_bounding_rect(quad);
    }
    props_out->quad = quad;
    props_out->opacity = opacity;
    props_out->rotation = rotation;

    /// TODO: Implement clip rects
    props_out->n_clip_rects = 0;
    props_out->clip_rects = NULL;
}

static int compositor_push_fl_layers(struct compositor *compositor, size_t n_fl_layers, const FlutterLayer **fl_layers) {
    struct fl_layer_composition *composition;
    int ok;

    composition = fl_layer_composition_new(n_fl_layers);
    if (composition == NULL) {
        return ENOMEM;
    }

    compositor_lock(compositor);

    for (int i = 0; i < n_fl_layers; i++) {
        const FlutterLayer *fl_layer = fl_layers[i];
        struct fl_layer *layer = fl_layer_composition_peek_layer(composition, i);


        if (fl_layer->type == kFlutterLayerContentTypeBackingStore) {
            struct render_surface *render_surface = CAST_RENDER_SURFACE(fl_layer->backing_store->user_data);
            ok = render_surface_queue_present(render_surface, fl_layer->backing_store);
            if (ok != 0) {
                compositor_unlock(compositor);
                fl_layer_composition_unref(composition);
                return ok;
            }
            layer->surface = render_surface_get_present_surface(render_surface, fl_layer->backing_store);
            if (layer->surface == NULL) {
                compositor_unlock(compositor);
                fl_layer_composition_unref(composition);
                return ENOMEM;
            }

            layer->props.is_aa_rect = true;
            layer->props.aa_rect = AA_RECT_FROM_COORDS(fl_layer->offset.x, fl_layer->offset.y, fl_layer->size.width, fl_layer->size.height);
            layer->props.quad = get_quad(layer->props.aa_rect);
            layer->props.opacity = 1.0;
            layer->props.rotation = 0.0;
            layer->props.n_clip_rects = 0;
            layer->props.clip_rects = NULL;
        } else {
            ASSERT_EQUALS(fl_layer->type, kFlutterLayerContentTypePlatformView);

            // Resolve even in release builds: Flutter may send a final frame
            // for a platform view after its player has been disposed.
            layer->surface = compositor_get_view_by_id_locked(compositor, fl_layer->platform_view->identifier);
            if (layer->surface != NULL) {
                layer->surface = surface_ref(layer->surface);
            } else {
                layer->surface = CAST_SURFACE_UNCHECKED(
                    dummy_render_surface_new(compositor->tracer, VEC2I(fl_layer->size.width, fl_layer->size.height))
                );
                if (layer->surface == NULL) {
                    compositor_unlock(compositor);
                    fl_layer_composition_unref(composition);
                    return ENOMEM;
                }
            }

            struct view_geometry geometry = window_get_view_geometry(compositor->main_window);

            // The coordinates flutter gives us are a bit buggy, so calculating the right geometry is really a problem on its own
            /// TODO: Don't unconditionally take the geometry from the main window.
            fill_platform_view_layer_props(
                &layer->props,
                &fl_layer->offset,
                &fl_layer->size,
                fl_layer->platform_view->mutations,
                fl_layer->platform_view->mutations_count,
                &geometry.display_to_view_transform,
                &geometry.view_to_display_transform,
                geometry.device_pixel_ratio
            );
        }
    }

    compositor_unlock(compositor);

    TRACER_BEGIN(compositor->tracer, "compositor_push_composition");
    ok = compositor_push_composition(compositor, composition);
    TRACER_END(compositor->tracer, "compositor_push_composition");

    fl_layer_composition_unref(composition);

    return ok;
}

static bool on_flutter_present_layers(const FlutterLayer **layers, size_t layers_count, void *userdata) {
    struct compositor *compositor;
    int ok;

    ASSERT_NOT_NULL(layers);
    assert(layers_count > 0);
    ASSERT_NOT_NULL(userdata);
    compositor = userdata;

    TRACER_BEGIN(compositor->tracer, "compositor_push_fl_layers");
    ok = compositor_push_fl_layers(compositor, layers_count, layers);
    TRACER_END(compositor->tracer, "compositor_push_fl_layers");

    if (ok != 0) {
        return false;
    }

    return true;
}

ATTR_PURE static bool platform_view_with_id_equal(const struct platform_view_with_id lhs, const struct platform_view_with_id rhs) {
    return lhs.id == rhs.id;
}

int compositor_request_repaint(struct compositor *compositor, void_callback_t on_scanout, void *userdata) {
    ASSERT_NOT_NULL(compositor);
    return window_request_repaint(compositor->main_window, on_scanout, userdata);
}

bool compositor_cancel_repaint(struct compositor *compositor, void_callback_t on_scanout, void *userdata) {
    return window_cancel_repaint(compositor->main_window, on_scanout, userdata);
}

int compositor_set_platform_view(struct compositor *compositor, int64_t id, struct surface *surface) {
    struct platform_view_with_id *view;
    struct surface *previous = NULL;

    ASSERT_NOT_NULL(compositor);
    assert(id != 0);

    compositor_lock(compositor);

    view = NULL;
    util_dynarray_foreach(&compositor->views, struct platform_view_with_id, view_iter) {
        if (view_iter->id == id) {
            view = view_iter;
            break;
        }
    }

    if (view == NULL) {
        if (surface != NULL) {
            struct platform_view_with_id v = {
                .id = id,
                .surface = surface_ref(surface),
            };

            util_dynarray_append(&compositor->views, struct platform_view_with_id, v);
        }
    } else {
        ASSERT_NOT_NULL(view->surface);
        if (surface == NULL) {
            // Deletion moves the last element over this inline entry. Save
            // its owned reference first; the entry is not a heap allocation.
            previous = view->surface;
            util_dynarray_delete_unordered_ext(&compositor->views, struct platform_view_with_id, *view, platform_view_with_id_equal);
        } else {
            previous = view->surface;
            view->surface = surface_ref(surface);
        }
    }

    compositor_unlock(compositor);
    // Destruction can call into texture/engine code; do not hold our lock.
    if (previous != NULL)
        surface_unref(previous);
    return 0;
}

struct surface *compositor_get_view_by_id_locked(struct compositor *compositor, int64_t view_id) {
    util_dynarray_foreach(&compositor->views, struct platform_view_with_id, view) {
        if (view->id == view_id) {
            return view->surface;
        }
    }

    return NULL;
}

#ifdef HAVE_EGL_GLES2
bool compositor_has_egl_surface(struct compositor *compositor) {
    return window_has_egl_surface(compositor->main_window);
}

EGLSurface compositor_get_egl_surface(struct compositor *compositor) {
    return window_get_egl_surface(compositor->main_window);
}
#endif

static bool
on_flutter_create_backing_store(const FlutterBackingStoreConfig *config, FlutterBackingStore *backing_store_out, void *userdata) {
    struct render_surface *s;
    struct compositor *compositor;
    int ok;

    ASSERT_NOT_NULL(config);
    ASSERT_NOT_NULL(backing_store_out);
    ASSERT_NOT_NULL(userdata);
    compositor = userdata;

    // this will not increase the refcount on the surface.
    s = window_get_render_surface(compositor->main_window, VEC2I((int) config->size.width, (int) config->size.height));
    if (s == NULL) {
        LOG_ERROR("Couldn't create render surface for flutter to render into.\n");
        return false;
    }

    COMPILE_ASSERT(sizeof(FlutterBackingStore) == 56 || sizeof(FlutterBackingStore) == 80);
    memset(backing_store_out, 0, sizeof *backing_store_out);
    backing_store_out->struct_size = sizeof(FlutterBackingStore);

    /// TODO: Make this better
    // compositor_on_event_fd_ready(compositor);

    // render_surface_fill asserts that the user_data is null so it can make sure
    // any concrete render_surface_fill implementation doesn't try to set the user_data.
    // so we set the user_data after the fill
    ok = render_surface_fill(s, backing_store_out);
    if (ok != 0) {
        LOG_ERROR("Couldn't fill Flutter backing store (%.0fx%.0f): %s (%d).\n", config->size.width, config->size.height, strerror(ok), ok);
        return false;
    }

    // now we can set the user_data.
    backing_store_out->user_data = s;

    return true;
}

static bool on_flutter_collect_backing_store(const FlutterBackingStore *fl_store, void *userdata) {
    struct compositor *compositor;

    ASSERT_NOT_NULL(fl_store);
    ASSERT_NOT_NULL(userdata);
    compositor = userdata;

    /// TODO: What should we do here?
    (void) fl_store;
    (void) compositor;

    return true;
}

const FlutterCompositor *compositor_get_flutter_compositor(struct compositor *compositor) {
    ASSERT_NOT_NULL(compositor);
    return &compositor->flutter_compositor;
}

void compositor_set_cursor(
    struct compositor *compositor,
    bool has_enabled,
    bool enabled,
    bool has_kind,
    enum pointer_kind kind,
    bool has_delta,
    struct vec2f delta
) {
    if (!has_enabled && !has_kind && !has_delta) {
        return;
    }

    compositor_lock(compositor);

    if (has_delta) {
        // move cursor
        compositor->cursor_pos = vec2f_add(compositor->cursor_pos, delta);

        struct view_geometry viewgeo = window_get_view_geometry(compositor->main_window);

        // The cursor plane position is in display coordinates (the delta is
        // already transformed), so clamp to the display, not the rotated view.
        if (compositor->cursor_pos.x < 0.0f) {
            compositor->cursor_pos.x = 0.0f;
        } else if (compositor->cursor_pos.x > viewgeo.display_size.x) {
            compositor->cursor_pos.x = viewgeo.display_size.x;
        }

        if (compositor->cursor_pos.y < 0.0f) {
            compositor->cursor_pos.y = 0.0f;
        } else if (compositor->cursor_pos.y > viewgeo.display_size.y) {
            compositor->cursor_pos.y = viewgeo.display_size.y;
        }
    }

    window_set_cursor(
        compositor->main_window,
        has_enabled,
        enabled,
        has_kind,
        kind,
        has_delta,
        VEC2I((int) round(compositor->cursor_pos.x), (int) round(compositor->cursor_pos.y))
    );

    compositor_unlock(compositor);
}
