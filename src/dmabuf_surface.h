// SPDX-License-Identifier: MIT
/*
 * linux dmabuf surface
 *
 * - present dmabufs on screen as optimally as possible
 *
 * Copyright (c) 2022, Hannes Winkler <hanneswinkler2000@web.de>
 */

#ifndef _FLUTTERPI_SRC_DMABUF_SURFACE_H
#define _FLUTTERPI_SRC_DMABUF_SURFACE_H

#include "pixel_format.h"

struct dmabuf_surface;

#define CAST_DMABUF_SURFACE_UNCHECKED(ptr) ((struct dmabuf_surface *) (ptr))
#ifdef DEBUG
    #define CAST_DMABUF_SURFACE(ptr) __checked_cast_dmabuf_surface(ptr)
ATTR_PURE struct dmabuf_surface *__checked_cast_dmabuf_surface(void *ptr);
#else
    #define CAST_DMABUF_SURFACE(ptr) CAST_DMABUF_SURFACE_UNCHECKED(ptr)
#endif

struct dmabuf {
    enum pixfmt format;
    int width, height;
    int fds[4];
    int offsets[4];
    int strides[4];
    bool has_modifiers;
    uint64_t modifiers[4];
    void *userdata;
};

typedef void (*dmabuf_release_cb_t)(struct dmabuf *buf);

struct texture_registry;
struct tracer;

MUST_CHECK struct dmabuf_surface *dmabuf_surface_new(struct tracer *tracer, struct texture_registry *texture_registry);

/// Buffers replaced before ever reaching the screen since the last call
/// (diagnostics, all surfaces).
unsigned dmabuf_surface_take_unshown_count(void);

/// True (once) if the display could not make a framebuffer from a pushed
/// buffer since the last call. Such buffers are skipped, not shown.
bool dmabuf_surface_take_import_failed(struct dmabuf_surface *s);

/// Drop the queued buffer after stopping the producer. In-flight scanout
/// references remain valid until KMS retires them. Safe to call more than once.
void dmabuf_surface_clear(struct dmabuf_surface *s);

int dmabuf_surface_push_dmabuf(struct dmabuf_surface *s, const struct dmabuf *buf, dmabuf_release_cb_t release_cb);

struct dmabuf_surface_buffer;

/// Takes a reference to the newest pushed buffer, the one that the next
/// commit shows, and copies its description into @p dmabuf_out. Returns NULL
/// if there is none. The buffer and its fds stay valid until
/// dmabuf_surface_buffer_unref; a producer uses this to re-render its own
/// last frame, for example after a display rotation.
struct dmabuf_surface_buffer *dmabuf_surface_ref_newest(struct dmabuf_surface *s, struct dmabuf *dmabuf_out);

/// Drops a reference from dmabuf_surface_ref_newest. NULL is a no-op. The
/// last reference releases the buffer to its producer on this thread.
void dmabuf_surface_buffer_unref(struct dmabuf_surface_buffer *buffer);

/// True once the compositor has actually pushed this surface as a KMS layer.
/// Producers must keep their texture fed until this returns true.
bool dmabuf_surface_was_presented(struct dmabuf_surface *s);

ATTR_PURE int64_t dmabuf_surface_get_texture_id(struct dmabuf_surface *s);

#endif  // _FLUTTERPI_SRC_DMABUF_SURFACE_H
