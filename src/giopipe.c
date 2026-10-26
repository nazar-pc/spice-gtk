/*
  Copyright (C) 2015 Red Hat, Inc.

  This library is free software; you can redistribute it and/or
  modify it under the terms of the GNU Lesser General Public
  License as published by the Free Software Foundation; either
  version 2.1 of the License, or (at your option) any later version.

  This library is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
  Lesser General Public License for more details.

  You should have received a copy of the GNU Lesser General Public
  License along with this library; if not, see <http://www.gnu.org/licenses/>.
*/

#include <string.h>
#include <errno.h>

#include "giopipe.h"

#define TYPE_PIPE_INPUT_STREAM         (pipe_input_stream_get_type ())
#define PIPE_INPUT_STREAM(o)           (G_TYPE_CHECK_INSTANCE_CAST ((o), TYPE_PIPE_INPUT_STREAM, PipeInputStream))
#define PIPE_INPUT_STREAM_CLASS(k)     (G_TYPE_CHECK_CLASS_CAST((k), TYPE_PIPE_INPUT_STREAM, PipeInputStreamClass))
#define IS_PIPE_INPUT_STREAM(o)        (G_TYPE_CHECK_INSTANCE_TYPE ((o), TYPE_PIPE_INPUT_STREAM))
#define IS_PIPE_INPUT_STREAM_CLASS(k)  (G_TYPE_CHECK_CLASS_TYPE ((k), TYPE_PIPE_INPUT_STREAM))
#define PIPE_INPUT_STREAM_GET_CLASS(o) (G_TYPE_INSTANCE_GET_CLASS ((o), TYPE_PIPE_INPUT_STREAM, PipeInputStreamClass))

typedef struct _PipeInputStreamClass                              PipeInputStreamClass;
typedef struct _PipeInputStream                                   PipeInputStream;
typedef struct _PipeOutputStream                                  PipeOutputStream;

struct _PipeInputStream
{
    GInputStream parent_instance;

    PipeOutputStream *peer;
    gssize read;

    /* GIOstream:closed is protected against pending operations, so we
     * use an additional close flag to cancel those when the peer is
     * closing.
     */
    gboolean peer_closed;
    GList *sources;

    /* Data from blocking writes, which can't be lent until read like the
     * non-blocking ones.  It belongs to the input so that it can be
     * drained after the output is gone.  Blocking writes may come from
     * another thread (libsoup closes a chunked body, writing its trailer,
     * from a GTask thread): the lock protects the queue and the sources.
     */
    GMutex lock;
    GByteArray *queue;
};

struct _PipeInputStreamClass
{
    GInputStreamClass parent_class;
};

#define TYPE_PIPE_OUTPUT_STREAM         (pipe_output_stream_get_type ())
#define PIPE_OUTPUT_STREAM(o)           (G_TYPE_CHECK_INSTANCE_CAST ((o), TYPE_PIPE_OUTPUT_STREAM, PipeOutputStream))
#define PIPE_OUTPUT_STREAM_CLASS(k)     (G_TYPE_CHECK_CLASS_CAST((k), TYPE_PIPE_OUTPUT_STREAM, PipeOutputStreamClass))
#define IS_PIPE_OUTPUT_STREAM(o)        (G_TYPE_CHECK_INSTANCE_TYPE ((o), TYPE_PIPE_OUTPUT_STREAM))
#define IS_PIPE_OUTPUT_STREAM_CLASS(k)  (G_TYPE_CHECK_CLASS_TYPE ((k), TYPE_PIPE_OUTPUT_STREAM))
#define PIPE_OUTPUT_STREAM_GET_CLASS(o) (G_TYPE_INSTANCE_GET_CLASS ((o), TYPE_PIPE_OUTPUT_STREAM, PipeOutputStreamClass))

typedef struct _PipeOutputStreamClass                             PipeOutputStreamClass;

struct _PipeOutputStream
{
    GOutputStream parent_instance;

    PipeInputStream *peer;
    const gchar *buffer;
    gsize count;
    gboolean peer_closed;
    GList *sources;
};

struct _PipeOutputStreamClass
{
    GOutputStreamClass parent_class;
};

static void pipe_input_stream_pollable_iface_init (GPollableInputStreamInterface *iface);
static void pipe_input_stream_check_source (PipeInputStream *self);
static void pipe_output_stream_check_source (PipeOutputStream *self);

static GType pipe_input_stream_get_type(void);

G_DEFINE_TYPE_WITH_CODE (PipeInputStream, pipe_input_stream, G_TYPE_INPUT_STREAM,
                         G_IMPLEMENT_INTERFACE (G_TYPE_POLLABLE_INPUT_STREAM,
                                                pipe_input_stream_pollable_iface_init))

static gssize
pipe_input_stream_read (GInputStream  *stream,
                        void          *buffer,
                        gsize          count,
                        GCancellable  *cancellable,
                        GError       **error)
{
    PipeInputStream *self = PIPE_INPUT_STREAM (stream);
    PipeOutputStream *peer = self->peer;

    g_return_val_if_fail(count > 0, -1);

    if (g_input_stream_is_closed (stream)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED,
                             "Stream is already closed");
        return -1;
    }

    if (!self->peer_closed && peer && peer->buffer) {
        /* a lent buffer is older than the queue, since non-blocking
         * writes wait for the queue to be drained */
        count = MIN(peer->count, count);
        memcpy(buffer, peer->buffer, count);
        self->read = count;
        peer->buffer = NULL;
    } else {
        g_mutex_lock(&self->lock);
        count = MIN(self->queue->len, count);
        memcpy(buffer, self->queue->data, count);
        g_byte_array_remove_range(self->queue, 0, count);
        g_mutex_unlock(&self->lock);

        /* drain the queue before reporting EOF */
        if (count == 0) {
            if (self->peer_closed) {
                return 0;
            }
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK,
                                 g_strerror(EAGAIN));
            return -1;
        }
    }

    //g_debug("read %p :%"G_GSIZE_FORMAT, peer, count);
    /* schedule peer source */
    if (peer)
        pipe_output_stream_check_source(peer);

    return count;
}

static GList *
set_all_sources_ready (GList *sources)
{
    GList *it = sources;
    while (it != NULL) {
        GSource *s = it->data;
        GList *next = it->next;

        if (s == NULL || g_source_is_destroyed(s)) {
            /* remove */
            sources = g_list_delete_link(sources, it);
            g_source_unref(s);
        } else {
            /* dispatch */
            g_source_set_ready_time(s, 0);
        }
        it = next;
    }
    return sources;
}

static void
pipe_input_stream_check_source (PipeInputStream *self)
{
    if (g_pollable_input_stream_is_readable(G_POLLABLE_INPUT_STREAM(self))) {
        /* dropping a destroyed source may drop the last stream ref */
        g_object_ref(self);
        g_mutex_lock(&self->lock);
        self->sources = set_all_sources_ready(self->sources);
        g_mutex_unlock(&self->lock);
        g_object_unref(self);
    }
}

static gboolean
pipe_input_stream_close (GInputStream  *stream,
                         GCancellable   *cancellable,
                         GError        **error)
{
    PipeInputStream *self;

    self = PIPE_INPUT_STREAM(stream);

    if (self->peer) {
        /* ignore any pending errors */
        self->peer->peer_closed = TRUE;
        g_output_stream_close(G_OUTPUT_STREAM(self->peer), cancellable, NULL);
        pipe_output_stream_check_source(self->peer);
    }

    return TRUE;
}

static void
pipe_input_stream_close_async (GInputStream       *stream,
                               int                  io_priority,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             data)
{
    GTask *task;

    task = g_task_new (stream, cancellable, callback, data);

    /* will always return TRUE */
    pipe_input_stream_close (stream, cancellable, NULL);

    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static gboolean
pipe_input_stream_close_finish (GInputStream  *stream,
                                GAsyncResult   *result,
                                GError        **error)
{
    g_return_val_if_fail (g_task_is_valid (result, stream), FALSE);

    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
pipe_input_stream_init (PipeInputStream *self)
{
    self->read = -1;
    g_mutex_init(&self->lock);
    self->queue = g_byte_array_new();
}

static void
pipe_input_stream_dispose(GObject *object)
{
    PipeInputStream *self;

    self = PIPE_INPUT_STREAM(object);

    g_clear_weak_pointer(&self->peer);

    g_clear_list(&self->sources, (GDestroyNotify) g_source_unref);

    G_OBJECT_CLASS(pipe_input_stream_parent_class)->dispose (object);
}

static void
pipe_input_stream_finalize(GObject *object)
{
    PipeInputStream *self = PIPE_INPUT_STREAM(object);

    g_byte_array_unref(self->queue);
    g_mutex_clear(&self->lock);

    G_OBJECT_CLASS(pipe_input_stream_parent_class)->finalize (object);
}

static void
pipe_input_stream_class_init (PipeInputStreamClass *klass)
{
    GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
    GInputStreamClass *istream_class = G_INPUT_STREAM_CLASS (klass);

    istream_class->read_fn  = pipe_input_stream_read;
    istream_class->close_fn = pipe_input_stream_close;
    istream_class->close_async  = pipe_input_stream_close_async;
    istream_class->close_finish = pipe_input_stream_close_finish;

    gobject_class->dispose = pipe_input_stream_dispose;
    gobject_class->finalize = pipe_input_stream_finalize;
}

static gsize
pipe_input_stream_queued (PipeInputStream *self)
{
    gsize len;

    g_mutex_lock(&self->lock);
    len = self->queue->len;
    g_mutex_unlock(&self->lock);

    return len;
}

static gboolean
pipe_input_stream_is_readable (GPollableInputStream *stream)
{
    PipeInputStream *self = PIPE_INPUT_STREAM (stream);
    gboolean readable;

    readable = (self->peer && self->peer->buffer && self->read == -1) ||
        self->peer_closed || pipe_input_stream_queued(self) > 0;
    //g_debug("readable %p %d", self->peer, readable);

    return readable;
}

static GSource *
pipe_input_stream_create_source (GPollableInputStream *stream,
                                 GCancellable         *cancellable)
{
    PipeInputStream *self = PIPE_INPUT_STREAM(stream);
    GSource *pollable_source;

    pollable_source = g_pollable_source_new_full (self, NULL, cancellable);
    g_mutex_lock(&self->lock);
    self->sources = g_list_prepend (self->sources, g_source_ref (pollable_source));
    g_mutex_unlock(&self->lock);

    return pollable_source;
}

static void
pipe_input_stream_pollable_iface_init (GPollableInputStreamInterface *iface)
{
    iface->is_readable   = pipe_input_stream_is_readable;
    iface->create_source = pipe_input_stream_create_source;
}

static void pipe_output_stream_pollable_iface_init (GPollableOutputStreamInterface *iface);

static GType pipe_output_stream_get_type(void);

G_DEFINE_TYPE_WITH_CODE (PipeOutputStream, pipe_output_stream, G_TYPE_OUTPUT_STREAM,
                         G_IMPLEMENT_INTERFACE (G_TYPE_POLLABLE_OUTPUT_STREAM,
                                                pipe_output_stream_pollable_iface_init))

static gboolean
pipe_output_stream_check_closed (PipeOutputStream *self, GError **error)
{
    if (g_output_stream_is_closed (G_OUTPUT_STREAM(self)) || self->peer_closed) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED,
                             "Stream is already closed");
        return FALSE;
    }

    return TRUE;
}

/* A blocking write must not return WOULD_BLOCK, and its buffer can't be
 * lent: copy it.  libsoup writes the last chunk and the trailer of a
 * chunked body this way when closing it. */
static gssize
pipe_output_stream_write (GOutputStream  *stream,
                          const void     *buffer,
                          gsize           count,
                          GCancellable   *cancellable,
                          GError        **error)
{
    PipeOutputStream *self = PIPE_OUTPUT_STREAM(stream);
    PipeInputStream *peer = self->peer;

    //g_debug("write %p :%"G_GSIZE_FORMAT, stream, count);
    if (!pipe_output_stream_check_closed(self, error)) {
        return -1;
    }

    g_mutex_lock(&peer->lock);
    g_byte_array_append(peer->queue, buffer, count);
    g_mutex_unlock(&peer->lock);

    pipe_input_stream_check_source(peer);

    return count;
}

static gboolean pipe_output_stream_is_writable (GPollableOutputStream *stream);
static GSource *pipe_output_stream_create_source (GPollableOutputStream *stream,
                                                  GCancellable          *cancellable);

static gssize
pipe_output_stream_write_nonblocking (GPollableOutputStream  *stream,
                                      const void             *buffer,
                                      gsize                   count,
                                      GError                **error)
{
    PipeOutputStream *self = PIPE_OUTPUT_STREAM(stream);
    PipeInputStream *peer = self->peer;

    //g_debug("write %p :%"G_GSIZE_FORMAT, stream, count);
    if (!pipe_output_stream_check_closed(self, error)) {
        return -1;
    }

    if (!pipe_output_stream_is_writable(stream)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK,
                             g_strerror (EAGAIN));
        return -1;
    }

    /* this abuses pollable stream: the buffer is lent to the reader, and
     * the caller must retry the write with the same buffer until it was
     * read (libsoup does).  pipe_output_stream_write_async() does it, and
     * takes the buffer back if cancelled.
     */
    g_return_val_if_fail(self->buffer == buffer || self->buffer == NULL, -1);
    self->buffer = buffer;
    self->count = count;

    pipe_input_stream_check_source(self->peer);

    if (peer->read < 0) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK,
                             g_strerror (EAGAIN));
        return -1;
    }

    g_assert(peer->read <= self->count);
    count = peer->read;

    self->buffer = NULL;
    self->count = 0;
    peer->read = -1;

    return count;
}

typedef struct {
    const void *buffer;
    gsize count;
} PipeWriteData;

static gboolean pipe_output_stream_write_ready (GObject *stream, gpointer user_data);

static void
pipe_output_stream_write_try (GTask *task)
{
    PipeOutputStream *self = g_task_get_source_object(task);
    PipeWriteData *data = g_task_get_task_data(task);
    GCancellable *cancellable = g_task_get_cancellable(task);
    GError *error = NULL;
    GSource *source;
    gssize count;

    /* if the reader got the data, complete the write to reset the lending
     * state, even if cancelled (GIO still reports the cancellation) */
    if (self->peer_closed || self->peer->read < 0) {
        if (g_cancellable_set_error_if_cancelled(cancellable, &error)) {
            goto error;
        }
    }

    count = pipe_output_stream_write_nonblocking(G_POLLABLE_OUTPUT_STREAM(self),
                                                 data->buffer, data->count, &error);
    if (count >= 0) {
        g_task_return_int(task, count);
        return;
    }
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)) {
        goto error;
    }
    g_clear_error(&error);

    source = pipe_output_stream_create_source(G_POLLABLE_OUTPUT_STREAM(self), cancellable);
    g_task_attach_source(task, source, (GSourceFunc) pipe_output_stream_write_ready);
    g_source_unref(source);
    return;

error:
    /* the caller may free the buffer: the reader must not access it */
    if (self->buffer == data->buffer) {
        self->buffer = NULL;
        self->count = 0;
    }
    g_task_return_error(task, error);
}

static gboolean
pipe_output_stream_write_ready (GObject *stream, gpointer user_data)
{
    pipe_output_stream_write_try(G_TASK(user_data));

    return G_SOURCE_REMOVE;
}

static void
pipe_output_stream_write_async (GOutputStream       *stream,
                                const void          *buffer,
                                gsize                count,
                                int                  io_priority,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    GTask *task;
    PipeWriteData *data;

    task = g_task_new(stream, cancellable, callback, user_data);
    g_task_set_source_tag(task, pipe_output_stream_write_async);
    g_task_set_priority(task, io_priority);

    data = g_new(PipeWriteData, 1);
    data->buffer = buffer;
    data->count = count;
    g_task_set_task_data(task, data, g_free);

    pipe_output_stream_write_try(task);
    g_object_unref(task);
}

static gssize
pipe_output_stream_write_finish (GOutputStream  *stream,
                                 GAsyncResult   *result,
                                 GError        **error)
{
    g_return_val_if_fail(g_task_is_valid(result, stream), -1);

    return g_task_propagate_int(G_TASK(result), error);
}

static void
pipe_output_stream_init (PipeOutputStream *stream)
{
}

static void
pipe_output_stream_dispose(GObject *object)
{
    PipeOutputStream *self;

    self = PIPE_OUTPUT_STREAM(object);

    g_clear_weak_pointer(&self->peer);

    g_clear_list(&self->sources, (GDestroyNotify) g_source_unref);

    G_OBJECT_CLASS(pipe_output_stream_parent_class)->dispose (object);
}

static void
pipe_output_stream_check_source (PipeOutputStream *self)
{
    if (g_pollable_output_stream_is_writable(G_POLLABLE_OUTPUT_STREAM(self))) {
        /* dropping a destroyed source may drop the last stream ref */
        g_object_ref(self);
        self->sources = set_all_sources_ready(self->sources);
        g_object_unref(self);
    }
}

static gboolean
pipe_output_stream_close (GOutputStream  *stream,
                          GCancellable   *cancellable,
                          GError        **error)
{
    PipeOutputStream *self;

    self = PIPE_OUTPUT_STREAM(stream);

    /* the lent buffer may not outlive the close */
    self->buffer = NULL;

    if (self->peer) {
        /* don't close the input, it must drain the queue before EOF */
        self->peer->peer_closed = TRUE;
        pipe_input_stream_check_source(self->peer);
    }

    return TRUE;
}

static void
pipe_output_stream_close_async (GOutputStream       *stream,
                                int                  io_priority,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             data)
{
    GTask *task;

    task = g_task_new (stream, cancellable, callback, data);

    /* will always return TRUE */
    pipe_output_stream_close (stream, cancellable, NULL);

    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static gboolean
pipe_output_stream_close_finish (GOutputStream  *stream,
                                 GAsyncResult   *result,
                                 GError        **error)
{
    g_return_val_if_fail (g_task_is_valid (result, stream), FALSE);

    return g_task_propagate_boolean (G_TASK (result), error);
}


static void
pipe_output_stream_class_init (PipeOutputStreamClass *klass)
{
    GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
    GOutputStreamClass *ostream_class = G_OUTPUT_STREAM_CLASS (klass);

    ostream_class->write_fn = pipe_output_stream_write;
    ostream_class->write_async = pipe_output_stream_write_async;
    ostream_class->write_finish = pipe_output_stream_write_finish;
    ostream_class->close_fn = pipe_output_stream_close;
    ostream_class->close_async  = pipe_output_stream_close_async;
    ostream_class->close_finish = pipe_output_stream_close_finish;

    gobject_class->dispose = pipe_output_stream_dispose;
}

static gboolean
pipe_output_stream_is_writable (GPollableOutputStream *stream)
{
    PipeOutputStream *self = PIPE_OUTPUT_STREAM(stream);
    gboolean writable;

    /* non-blocking writes wait for the queue to be drained, to keep the
     * order with blocking writes */
    writable = self->peer_closed || self->peer->read >= 0 ||
        (self->buffer == NULL && pipe_input_stream_queued(self->peer) == 0);
    //g_debug("writable %p %d", self, writable);

    return writable;
}

static GSource *
pipe_output_stream_create_source (GPollableOutputStream *stream,
                                  GCancellable          *cancellable)
{
    PipeOutputStream *self = PIPE_OUTPUT_STREAM(stream);
    GSource *pollable_source;

    pollable_source = g_pollable_source_new_full (self, NULL, cancellable);
    self->sources = g_list_prepend (self->sources, g_source_ref (pollable_source));

    return pollable_source;
}

static void
pipe_output_stream_pollable_iface_init (GPollableOutputStreamInterface *iface)
{
    iface->is_writable = pipe_output_stream_is_writable;
    iface->create_source = pipe_output_stream_create_source;
    iface->write_nonblocking = pipe_output_stream_write_nonblocking;
}

static void
make_gio_pipe(GInputStream **input, GOutputStream **output)
{
    PipeInputStream *in;
    PipeOutputStream *out;

    g_return_if_fail(input != NULL && *input == NULL);
    g_return_if_fail(output != NULL && *output == NULL);

    in = g_object_new(TYPE_PIPE_INPUT_STREAM, NULL);
    out = g_object_new(TYPE_PIPE_OUTPUT_STREAM, NULL);

    out->peer = in;
    g_object_add_weak_pointer(G_OBJECT(in), (gpointer*)&out->peer);

    in->peer = out;
    g_object_add_weak_pointer(G_OBJECT(out), (gpointer*)&in->peer);

    *input = G_INPUT_STREAM(in);
    *output = G_OUTPUT_STREAM(out);
}

G_GNUC_INTERNAL void
spice_make_pipe(GIOStream **p1, GIOStream **p2)
{
    GInputStream *in1 = NULL, *in2 = NULL;
    GOutputStream *out1 = NULL, *out2 = NULL;

    g_return_if_fail(p1 != NULL);
    g_return_if_fail(p2 != NULL);
    g_return_if_fail(*p1 == NULL);
    g_return_if_fail(*p2 == NULL);

    make_gio_pipe(&in1, &out2);
    make_gio_pipe(&in2, &out1);

    *p1 = g_simple_io_stream_new(in1, out1);
    *p2 = g_simple_io_stream_new(in2, out2);

    g_object_unref(in1);
    g_object_unref(in2);
    g_object_unref(out1);
    g_object_unref(out2);
}
