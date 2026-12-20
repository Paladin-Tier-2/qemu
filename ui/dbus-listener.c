/*
 * QEMU DBus display console
 *
 * Copyright (c) 2021 Marc-André Lureau <marcandre.lureau@redhat.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "system/system.h"
#include "dbus.h"
#include "glib.h"
#ifdef G_OS_UNIX
#include <gio/gunixfdlist.h>
#endif
#ifdef WIN32
#include <d3d11.h>
#include <dxgi1_2.h>
#endif

#ifdef CONFIG_OPENGL
#include "ui/shader.h"
#include "ui/egl-helpers.h"
#include "ui/egl-context.h"
#include "ui/qemu-pixman.h"
#endif
#include "trace.h"

static void dbus_gfx_switch(DisplayChangeListener *dcl,
                            struct DisplaySurface *new_surface);
#if defined(CONFIG_OPENGL) && defined(CONFIG_GBM) && defined(CONFIG_PIXMAN)
#define DBUS_DMABUF3
static void dbus_display_listener_dmabuf3_reset(DBusDisplayListener *ddl);
static bool
dbus_display_listener_dmabuf3_present_buffer(DBusDisplayListener *ddl);

#define QEMU_DMABUF3_VERSION                   1
#define QEMU_DMABUF3_FLAG_IMPORTABLE           (1u << 0)
#define QEMU_DMABUF3_DEFAULT_MAX_BUFFERS       8
#define QEMU_DMABUF3_DEFAULT_MAX_PLANES        4
#define QEMU_DMABUF3_DEFAULT_MAX_DAMAGE_RECTS  256
#define QEMU_DMABUF3_DEFAULT_MAX_DIMENSION     G_MAXUINT16
#define QEMU_DMABUF3_METADATA_SOURCE_X         "source-x"
#define QEMU_DMABUF3_METADATA_SOURCE_Y         "source-y"
#define QEMU_DMABUF3_METADATA_SOURCE_WIDTH     "source-width"
#define QEMU_DMABUF3_METADATA_SOURCE_HEIGHT    "source-height"
#define QEMU_DMABUF3_METADATA_Y0_TOP           "y0-top"
#define QEMU_DMABUF3_METADATA_PREMULTIPLIED    "premultiplied"

#define QEMU_DMABUF3_REGISTER_STATUS_OK             0

typedef struct {
    guint32 fourcc;
    guint64 modifier;
    guint32 flags;
} QemuDisplayListenerDmabuf3Format;

typedef struct {
    uint32_t fourcc;
    uint64_t modifier;
    uint32_t x, y, width, height;
    uint32_t backing_width, backing_height;
    bool y0_top;
    uint32_t num_planes;
    struct {
        dev_t device;
        ino_t inode;
        uint32_t offset;
        uint32_t stride;
    } planes[DMABUF_MAX_PLANES];
} Dmabuf3Key;

typedef struct {
    Dmabuf3Key key;
    GUnixFDList *fds;
    uint64_t id;
} Dmabuf3Buffer;
#endif

enum share_kind {
    SHARE_KIND_NONE,
    SHARE_KIND_MAPPED,
    SHARE_KIND_D3DTEX,
};

struct _DBusDisplayListener {
    GObject parent;

    char *bus_name;
    DBusDisplayConsole *console;
    GDBusConnection *conn;

    QemuDBusDisplay1Listener *proxy;

#ifdef CONFIG_PIXMAN
    /* Keep track of the damage region */
    pixman_region32_t gl_damage;
#else
    int gl_damage;
#endif

    DisplayChangeListener dcl;
    DisplaySurface *ds;
    enum share_kind ds_share;

    bool ds_mapped;
    bool can_share_map;

#ifdef WIN32
    QemuDBusDisplay1ListenerWin32Map *map_proxy;
    QemuDBusDisplay1ListenerWin32D3d11 *d3d11_proxy;
    HANDLE peer_process;
    ID3D11Texture2D *d3d_texture;
#ifdef CONFIG_OPENGL
    egl_fb fb;
#endif
#else /* !WIN32 */
    QemuDBusDisplay1ListenerUnixMap *map_proxy;
    QemuDBusDisplay1ListenerUnixScanoutDMABUF2 *scanout_dmabuf_v2_proxy;
#ifdef DBUS_DMABUF3
    QemuDBusDisplay1ListenerUnixDMABUF3 *scanout_dmabuf3_proxy;
    GArray *scanout_dmabuf3_formats;
    guint dmabuf3_max_buffers;
    guint dmabuf3_max_planes;
    guint dmabuf3_max_damage_rects;
    guint dmabuf3_max_width;
    guint dmabuf3_max_height;
    guint64 dmabuf3_next_buffer_id;
    guint64 dmabuf3_active_buffer_id;
    guint64 dmabuf3_next_frame_serial;
    Dmabuf3Buffer dmabuf3_buffers[QEMU_DMABUF3_DEFAULT_MAX_BUFFERS];
    guint dmabuf3_n_buffers;
    bool dmabuf3_present_in_flight;
    bool dmabuf3_present_queued;
    bool dmabuf3_import_failed;
#endif
#endif

    guint dbus_filter;
    guint32 display_serial_to_discard;
    guint32 cursor_serial_to_discard;

    QemuDmaBuf *scanout_dmabuf;
};

G_DEFINE_TYPE(DBusDisplayListener, dbus_display_listener, G_TYPE_OBJECT)

static void dbus_gfx_update(DisplayChangeListener *dcl,
                            int x, int y, int w, int h);

static void ddl_discard_display_messages(DBusDisplayListener *ddl)
{
    guint32 serial = g_dbus_connection_get_last_serial(
        g_dbus_proxy_get_connection(G_DBUS_PROXY(ddl->proxy)));

    g_atomic_int_set(&ddl->display_serial_to_discard, serial);
}

static void ddl_discard_cursor_messages(DBusDisplayListener *ddl)
{
    guint32 serial = g_dbus_connection_get_last_serial(
        g_dbus_proxy_get_connection(G_DBUS_PROXY(ddl->proxy)));

    g_atomic_int_set(&ddl->cursor_serial_to_discard, serial);
}

#ifdef CONFIG_OPENGL
static void dbus_scanout_disable(DisplayChangeListener *dcl)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    ddl->scanout_dmabuf = NULL;
    ddl_discard_display_messages(ddl);

#ifdef DBUS_DMABUF3
    ddl->dmabuf3_import_failed = false;
    if (ddl->dmabuf3_active_buffer_id) {
        dbus_display_listener_dmabuf3_reset(ddl);
        qemu_dbus_display1_listener_unix_dmabuf3_call_disable(
            ddl->scanout_dmabuf3_proxy, G_DBUS_CALL_FLAGS_NONE,
            -1, NULL, NULL, NULL);
        return;
    }
#endif
    qemu_dbus_display1_listener_call_disable(
        ddl->proxy, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

#ifdef WIN32
static bool d3d_texture2d_share(ID3D11Texture2D *d3d_texture,
                                HANDLE *handle, Error **errp)
{
    IDXGIResource1 *dxgiResource = NULL;
    HRESULT hr;

    hr = d3d_texture->lpVtbl->QueryInterface(d3d_texture,
                                             &IID_IDXGIResource1,
                                             (void **)&dxgiResource);
    if (FAILED(hr)) {
        goto fail;
    }

    hr = dxgiResource->lpVtbl->CreateSharedHandle(
        dxgiResource,
        NULL,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        NULL,
        handle
        );

    dxgiResource->lpVtbl->Release(dxgiResource);

    if (SUCCEEDED(hr)) {
        return true;
    }

fail:
    error_setg_win32(errp, GetLastError(), "failed to create shared handle");
    return false;
}

static bool d3d_texture2d_acquire0(ID3D11Texture2D *d3d_texture, Error **errp)
{
    IDXGIKeyedMutex *dxgiMutex = NULL;
    HRESULT hr;

    hr = d3d_texture->lpVtbl->QueryInterface(d3d_texture,
                                             &IID_IDXGIKeyedMutex,
                                             (void **)&dxgiMutex);
    if (FAILED(hr)) {
        goto fail;
    }

    hr = dxgiMutex->lpVtbl->AcquireSync(dxgiMutex, 0, INFINITE);

    dxgiMutex->lpVtbl->Release(dxgiMutex);

    if (SUCCEEDED(hr)) {
        return true;
    }

fail:
    error_setg_win32(errp, GetLastError(), "failed to acquire texture mutex");
    return false;
}

static bool d3d_texture2d_release0(ID3D11Texture2D *d3d_texture, Error **errp)
{
    IDXGIKeyedMutex *dxgiMutex = NULL;
    HRESULT hr;

    hr = d3d_texture->lpVtbl->QueryInterface(d3d_texture,
                                             &IID_IDXGIKeyedMutex,
                                             (void **)&dxgiMutex);
    if (FAILED(hr)) {
        goto fail;
    }

    hr = dxgiMutex->lpVtbl->ReleaseSync(dxgiMutex, 0);

    dxgiMutex->lpVtbl->Release(dxgiMutex);

    if (SUCCEEDED(hr)) {
        return true;
    }

fail:
    error_setg_win32(errp, GetLastError(), "failed to release texture mutex");
    return false;
}
#endif /* WIN32 */

#if defined(CONFIG_GBM) || defined(WIN32)
static void dbus_update_gl_cb(GObject *source_object,
                              GAsyncResult *res,
                              gpointer user_data)
{
    g_autoptr(GError) gerr = NULL;
#ifdef WIN32
    Error *err = NULL;
#endif
    DBusDisplayListener *ddl = user_data;
    bool success;

#ifdef CONFIG_GBM
    success = qemu_dbus_display1_listener_call_update_dmabuf_finish(
        ddl->proxy, res, &gerr);
    if (!success) {
        error_report("Failed to call update: %s", gerr->message);
    }
#endif

#ifdef WIN32
    success = qemu_dbus_display1_listener_win32_d3d11_call_update_texture2d_finish(
        ddl->d3d11_proxy, res, &gerr);
    if (!success) {
        error_report("Failed to call update: %s", gerr->message);
    }

    if (!d3d_texture2d_acquire0(ddl->d3d_texture, &err)) {
        error_report_err(err);
    }
#endif

    qemu_console_hw_gl_block(ddl->dcl.con, false);
    g_object_unref(ddl);
}

#endif /* CONFIG_GBM || WIN32 */

#ifdef DBUS_DMABUF3
static void
dbus_dmabuf3_present_cb(GObject *source_object,
                        GAsyncResult *res,
                        gpointer user_data)
{
    DBusDisplayListener *ddl = user_data;
    g_autoptr(GError) gerr = NULL;

    trace_dbus_dmabuf3_reply(g_get_monotonic_time());
    if (!qemu_dbus_display1_listener_unix_dmabuf3_call_present_finish(
            ddl->scanout_dmabuf3_proxy,
            NULL, res, &gerr)) {
        g_debug("Failed to call DMABUF3 Present: %s", gerr->message);
    }
    ddl->dmabuf3_present_in_flight = false;
    if (ddl->dmabuf3_present_queued) {
        ddl->dmabuf3_present_queued = false;
        dbus_display_listener_dmabuf3_present_buffer(ddl);
    }
    qemu_console_hw_gl_block(ddl->dcl.con, false);
    g_object_unref(ddl);
}

static void dbus_display_listener_dmabuf3_reset(DBusDisplayListener *ddl)
{
    for (unsigned i = 0; i < ddl->dmabuf3_n_buffers; i++) {
        Dmabuf3Buffer *entry = &ddl->dmabuf3_buffers[i];

        qemu_dbus_display1_listener_unix_dmabuf3_call_unregister_buffer(
            ddl->scanout_dmabuf3_proxy, entry->id, G_DBUS_CALL_FLAGS_NONE,
            -1, NULL, NULL, NULL);
        g_clear_object(&entry->fds);
    }

    /* Only the completion callback may release a pending renderer block. */
    ddl->dmabuf3_n_buffers = 0;
    ddl->dmabuf3_active_buffer_id = 0;
    ddl->dmabuf3_present_queued = false;
    pixman_region32_clear(&ddl->gl_damage);
}

static bool dmabuf3_key(Dmabuf3Key *key, QemuDmaBuf *dma)
{
    const int *fds = qemu_dmabuf_get_fds(dma, NULL);
    const uint32_t *offsets = qemu_dmabuf_get_offsets(dma, NULL);
    const uint32_t *strides = qemu_dmabuf_get_strides(dma, NULL);

    /*
     * A GL name or a file descriptor number can be recycled. Venus also
     * rotates several blob resources without any GL texture name. Compare
     * the underlying storage and the way each plane is interpreted.
     */
    memset(key, 0, sizeof(*key));
    key->fourcc = qemu_dmabuf_get_fourcc(dma);
    key->modifier = qemu_dmabuf_get_modifier(dma);
    key->x = qemu_dmabuf_get_x(dma);
    key->y = qemu_dmabuf_get_y(dma);
    key->width = qemu_dmabuf_get_width(dma);
    key->height = qemu_dmabuf_get_height(dma);
    key->backing_width = qemu_dmabuf_get_backing_width(dma);
    key->backing_height = qemu_dmabuf_get_backing_height(dma);
    key->y0_top = qemu_dmabuf_get_y0_top(dma);
    key->num_planes = qemu_dmabuf_get_num_planes(dma);
    for (unsigned i = 0; i < key->num_planes; i++) {
        struct stat st;

        if (fstat(fds[i], &st) || !st.st_ino) {
            return false;
        }
        key->planes[i].device = st.st_dev;
        key->planes[i].inode = st.st_ino;
        key->planes[i].offset = offsets[i];
        key->planes[i].stride = strides[i];
    }
    return true;
}

static guint64
dbus_display_listener_dmabuf3_next_serial(DBusDisplayListener *ddl)
{
    if (ddl->dmabuf3_next_frame_serial == 0) {
        ddl->dmabuf3_next_frame_serial = 1;
    }

    return ddl->dmabuf3_next_frame_serial++;
}

static GVariant *
dbus_display_listener_dmabuf3_build_metadata(DBusDisplayListener *ddl,
                                             QemuDmaBuf *dmabuf)
{
    GVariantBuilder metadata;
    guint32 source_x;
    guint32 source_y;
    guint32 source_w;
    guint32 source_h;

    source_x = qemu_dmabuf_get_x(dmabuf);
    source_y = qemu_dmabuf_get_y(dmabuf);
    source_w = qemu_dmabuf_get_width(dmabuf);
    source_h = qemu_dmabuf_get_height(dmabuf);

    g_variant_builder_init(&metadata, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&metadata,
        "{sv}",
        QEMU_DMABUF3_METADATA_SOURCE_X,
        g_variant_new_uint32(source_x));
    g_variant_builder_add(&metadata,
        "{sv}",
        QEMU_DMABUF3_METADATA_SOURCE_Y,
        g_variant_new_uint32(source_y));
    g_variant_builder_add(&metadata,
        "{sv}",
        QEMU_DMABUF3_METADATA_SOURCE_WIDTH,
        g_variant_new_uint32(source_w));
    g_variant_builder_add(&metadata,
        "{sv}",
        QEMU_DMABUF3_METADATA_SOURCE_HEIGHT,
        g_variant_new_uint32(source_h));
    g_variant_builder_add(&metadata,
        "{sv}",
        QEMU_DMABUF3_METADATA_Y0_TOP,
        g_variant_new_boolean(qemu_dmabuf_get_y0_top(dmabuf)));
    g_variant_builder_add(&metadata,
        "{sv}",
        QEMU_DMABUF3_METADATA_PREMULTIPLIED,
        g_variant_new_boolean(true));

    return g_variant_builder_end(&metadata);
}

static gboolean
dbus_display_listener_dmabuf3_register_buffer(DBusDisplayListener *ddl,
                                              QemuDmaBuf *dmabuf)
{
    g_autoptr(GUnixFDList) fd_list = NULL;
    g_autoptr(GError) gerr = NULL;
    g_autoptr(GVariant) offsets = NULL;
    g_autoptr(GVariant) strides = NULL;
    g_autoptr(GVariant) fd_handles = NULL;
    g_autoptr(GVariant) metadata = NULL;
    g_autofree gchar *message = NULL;
    GVariant *fd_handle_values[DMABUF_MAX_PLANES] = { NULL };
    guint status;
    const int *fds;
    int n_fds;
    int n_offsets;
    int n_strides;
    const uint32_t *offsets_in;
    const uint32_t *strides_in;
    guint i;
    int fd_index;
    guint num_planes;
    guint64 buffer_id;

    Dmabuf3Key key;
    Dmabuf3Buffer *entry;

    if (!dmabuf3_key(&key, dmabuf)) {
        return false;
    }
    for (i = 0; i < ddl->dmabuf3_n_buffers; i++) {
        entry = &ddl->dmabuf3_buffers[i];
        if (memcmp(&entry->key, &key, sizeof(key)) == 0) {
            ddl->dmabuf3_active_buffer_id = entry->id;
            return true;
        }
    }

    if (ddl->dmabuf3_n_buffers == ddl->dmabuf3_max_buffers) {
        dbus_display_listener_dmabuf3_reset(ddl);
    }

    num_planes = qemu_dmabuf_get_num_planes(dmabuf);
    offsets_in = qemu_dmabuf_get_offsets(dmabuf, &n_offsets);
    strides_in = qemu_dmabuf_get_strides(dmabuf, &n_strides);
    fds = qemu_dmabuf_get_fds(dmabuf, &n_fds);

    if (num_planes == 0 ||
        num_planes > ddl->dmabuf3_max_planes ||
        n_fds < num_planes ||
        n_offsets < num_planes ||
        n_strides < num_planes) {
        return false;
    }

    fd_list = g_unix_fd_list_new();
    for (i = 0; i < num_planes; i++) {
        fd_index = g_unix_fd_list_append(fd_list, fds[i], &gerr);
        if (fd_index < 0) {
            g_debug("Failed to setup DMABUF3 fdlist: %s", gerr->message);
            return false;
        }
        fd_handle_values[i] = g_variant_new_handle(fd_index);
    }

    metadata = dbus_display_listener_dmabuf3_build_metadata(ddl, dmabuf);
    if (!metadata) {
        return false;
    }

    offsets = g_variant_new_fixed_array(G_VARIANT_TYPE_UINT32,
        offsets_in, num_planes, sizeof(uint32_t));
    strides = g_variant_new_fixed_array(G_VARIANT_TYPE_UINT32,
        strides_in, num_planes, sizeof(uint32_t));
    fd_handles = g_variant_new_array(G_VARIANT_TYPE_HANDLE,
        fd_handle_values, num_planes);

    buffer_id = ddl->dmabuf3_next_buffer_id;
    if (buffer_id == 0) {
        buffer_id = 1;
    }

    if (!qemu_dbus_display1_listener_unix_dmabuf3_call_register_buffer_sync(
            ddl->scanout_dmabuf3_proxy,
            buffer_id,
            g_steal_pointer(&fd_handles),
            g_steal_pointer(&offsets),
            g_steal_pointer(&strides),
            qemu_dmabuf_get_fourcc(dmabuf),
            qemu_dmabuf_get_modifier(dmabuf),
            qemu_dmabuf_get_backing_width(dmabuf),
            qemu_dmabuf_get_backing_height(dmabuf),
            g_steal_pointer(&metadata),
            G_DBUS_CALL_FLAGS_NONE,
            DBUS_DEFAULT_TIMEOUT,
            fd_list,
            &status,
            &message,
            NULL,
            NULL,
            &gerr)) {
        g_debug("Failed to call DMABUF3 RegisterBuffer: %s", gerr->message);
        return false;
    }

    if (status != QEMU_DMABUF3_REGISTER_STATUS_OK) {
        g_debug("DMABUF3 RegisterBuffer returned status %u: %s",
                status,
                message ?: "<no message>");
        return false;
    }

    pixman_region32_clear(&ddl->gl_damage);

    entry = &ddl->dmabuf3_buffers[ddl->dmabuf3_n_buffers++];
    memcpy(&entry->key, &key, sizeof(key));
    /* Keep the inode alive for as long as it identifies a registration. */
    entry->fds = g_steal_pointer(&fd_list);
    entry->id = buffer_id;
    ddl->dmabuf3_next_buffer_id = buffer_id + 1;
    ddl->dmabuf3_active_buffer_id = buffer_id;

    /*
     * Damage queued before this registration belongs to the previous scanout
     * and was discarded by reset().  Ensure that the new scanout is presented
     * even when its first GL update arrived before RegisterBuffer completed.
     */
    pixman_region32_union_rect(&ddl->gl_damage, &ddl->gl_damage,
                              0, 0,
                              qemu_dmabuf_get_width(dmabuf),
                              qemu_dmabuf_get_height(dmabuf));

    return true;
}

static bool
dbus_display_listener_dmabuf3_present_buffer(DBusDisplayListener *ddl)
{
    g_autoptr(GVariant) damage = NULL;
    g_autoptr(GVariant) fences = NULL;
    gsize i;
    int n_rects;
    pixman_box32_t *boxes;
    GVariantBuilder builder;
    guint64 frame_serial;

    if (!ddl->scanout_dmabuf3_proxy || ddl->dmabuf3_active_buffer_id == 0) {
        return false;
    }

    if (ddl->dmabuf3_present_in_flight) {
        ddl->dmabuf3_present_queued = true;
        return false;
    }

    n_rects = pixman_region32_n_rects(&ddl->gl_damage);
    if (!n_rects || n_rects > ddl->dmabuf3_max_damage_rects) {
        damage = g_variant_new_array(G_VARIANT_TYPE("(uuuu)"), NULL, 0);
    } else {
        g_variant_builder_init(&builder, G_VARIANT_TYPE("a(uuuu)"));
        boxes = pixman_region32_rectangles(&ddl->gl_damage, NULL);
        for (i = 0; i < (gsize)n_rects; i++) {
            pixman_box32_t *b = &boxes[i];
            guint32 w = b->x2 - b->x1;
            guint32 h = b->y2 - b->y1;

            g_variant_builder_add(&builder,
                                  "(uuuu)",
                                  (guint32)b->x1,
                                  (guint32)b->y1,
                                  w,
                                  h);
        }
        damage = g_variant_builder_end(&builder);
    }

    fences = g_variant_new_array(G_VARIANT_TYPE_HANDLE, NULL, 0);
    frame_serial = dbus_display_listener_dmabuf3_next_serial(ddl);
    glFlush();
    qemu_console_hw_gl_block(ddl->dcl.con, true);

    trace_dbus_dmabuf3_send(g_get_monotonic_time(),
                            ddl->dmabuf3_active_buffer_id, frame_serial);
    qemu_dbus_display1_listener_unix_dmabuf3_call_present(
        ddl->scanout_dmabuf3_proxy,
        ddl->dmabuf3_active_buffer_id,
        frame_serial,
        g_steal_pointer(&damage),
        g_steal_pointer(&fences),
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        NULL,
        NULL,
        dbus_dmabuf3_present_cb,
        g_object_ref(ddl));

    ddl->dmabuf3_present_in_flight = true;
    pixman_region32_clear(&ddl->gl_damage);

    return true;
}

static bool
dbus_display_listener_dmabuf3_supports_format(DBusDisplayListener *ddl,
                                              QemuDmaBuf *dmabuf)
{
    guint num_formats;
    guint i;

    if (!ddl->scanout_dmabuf3_formats) {
        return false;
    }

    num_formats = ddl->scanout_dmabuf3_formats->len;
    for (i = 0; i < num_formats; i++) {
        QemuDisplayListenerDmabuf3Format format =
            g_array_index(ddl->scanout_dmabuf3_formats,
                          QemuDisplayListenerDmabuf3Format,
                          i);
        if ((format.flags & QEMU_DMABUF3_FLAG_IMPORTABLE) &&
            format.fourcc == qemu_dmabuf_get_fourcc(dmabuf) &&
            format.modifier == qemu_dmabuf_get_modifier(dmabuf)) {
            return true;
        }
    }

    return false;
}

static bool
dbus_display_listener_dmabuf3_validate(DBusDisplayListener *ddl,
                                       QemuDmaBuf *dmabuf)
{
    guint32 num_planes = qemu_dmabuf_get_num_planes(dmabuf);
    const uint32_t *strides;
    int n_offsets;
    int n_strides;
    guint i;

    qemu_dmabuf_get_offsets(dmabuf, &n_offsets);
    strides = qemu_dmabuf_get_strides(dmabuf, &n_strides);

    if (num_planes == 0 ||
        num_planes > ddl->dmabuf3_max_planes ||
        n_offsets < num_planes ||
        n_strides < num_planes) {
        return false;
    }

    if (!qemu_dmabuf_get_width(dmabuf) ||
        !qemu_dmabuf_get_height(dmabuf) ||
        !qemu_dmabuf_get_backing_width(dmabuf) ||
        !qemu_dmabuf_get_backing_height(dmabuf)) {
        return false;
    }

    if (qemu_dmabuf_get_backing_width(dmabuf) > ddl->dmabuf3_max_width ||
        qemu_dmabuf_get_backing_height(dmabuf) > ddl->dmabuf3_max_height) {
        return false;
    }

    if ((uint64_t)qemu_dmabuf_get_x(dmabuf) + qemu_dmabuf_get_width(dmabuf) >
        qemu_dmabuf_get_backing_width(dmabuf) ||
        (uint64_t)qemu_dmabuf_get_y(dmabuf) + qemu_dmabuf_get_height(dmabuf) >
        qemu_dmabuf_get_backing_height(dmabuf)) {
        return false;
    }

    if (qemu_dmabuf_get_strides(dmabuf, NULL)[0] == 0) {
        return false;
    }

    for (i = 0; i < num_planes; i++) {
        if (strides[i] == 0) {
            return false;
        }
    }

    if (qemu_dmabuf_get_fds(dmabuf, NULL) == NULL) {
        return false;
    }

    return true;
}

static bool
dbus_display_listener_dmabuf3_setup_formats(DBusDisplayListener *ddl)
{
    g_autoptr(GError) gerr = NULL;
    g_autoptr(GVariant) formats = NULL;
    g_autoptr(GVariant) limits = NULL;
    g_autoptr(GVariantIter) iter = NULL;
    g_autoptr(GVariant) fmt = NULL;
    guint version = 0;
    guint flags = 0;

    if (!qemu_dbus_display1_listener_unix_dmabuf3_call_get_capabilities_sync(
            ddl->scanout_dmabuf3_proxy, G_DBUS_CALL_FLAGS_NONE,
            DBUS_DEFAULT_TIMEOUT, &version, &flags, &formats, &limits,
            NULL, &gerr)) {
        g_debug("Failed to call DMABUF3 GetCapabilities: %s", gerr->message);
        return false;
    }

    if (version != QEMU_DMABUF3_VERSION) {
        return false;
    }

    ddl->dmabuf3_next_buffer_id = 1;
    ddl->dmabuf3_next_frame_serial = 1;
    ddl->dmabuf3_max_buffers = QEMU_DMABUF3_DEFAULT_MAX_BUFFERS;
    ddl->dmabuf3_max_planes = QEMU_DMABUF3_DEFAULT_MAX_PLANES;
    ddl->dmabuf3_max_damage_rects = QEMU_DMABUF3_DEFAULT_MAX_DAMAGE_RECTS;
    ddl->dmabuf3_max_width = QEMU_DMABUF3_DEFAULT_MAX_DIMENSION;
    ddl->dmabuf3_max_height = QEMU_DMABUF3_DEFAULT_MAX_DIMENSION;

    g_variant_lookup(limits, "max-buffers", "u", &ddl->dmabuf3_max_buffers);
    g_variant_lookup(limits, "max-planes", "u", &ddl->dmabuf3_max_planes);
    g_variant_lookup(limits, "max-damage-rects",
        "u", &ddl->dmabuf3_max_damage_rects);
    g_variant_lookup(limits, "max-width", "u", &ddl->dmabuf3_max_width);
    g_variant_lookup(limits, "max-height", "u", &ddl->dmabuf3_max_height);

    if (!ddl->dmabuf3_max_buffers || !ddl->dmabuf3_max_planes) {
        return false;
    }
    ddl->dmabuf3_max_buffers = MIN(ddl->dmabuf3_max_buffers,
                                   G_N_ELEMENTS(ddl->dmabuf3_buffers));
    ddl->dmabuf3_max_planes = MIN(ddl->dmabuf3_max_planes, DMABUF_MAX_PLANES);
    ddl->dmabuf3_max_damage_rects = MIN(ddl->dmabuf3_max_damage_rects,
                                        QEMU_DMABUF3_DEFAULT_MAX_DAMAGE_RECTS);
    g_clear_pointer(&ddl->scanout_dmabuf3_formats, g_array_unref);
    ddl->scanout_dmabuf3_formats =
        g_array_new(FALSE, FALSE, sizeof(QemuDisplayListenerDmabuf3Format));

    if (!formats || g_variant_n_children(formats) == 0) {
        return false;
    }

    iter = g_variant_iter_new(formats);
    while ((fmt = g_variant_iter_next_value(iter)) != NULL) {
        QemuDisplayListenerDmabuf3Format f;
        g_variant_get(fmt, "(utu)", &f.fourcc, &f.modifier, &f.flags);
        g_array_append_val(ddl->scanout_dmabuf3_formats, f);
        g_clear_pointer(&fmt, g_variant_unref);
    }

    return ddl->scanout_dmabuf3_formats->len > 0;
}
#endif

static void dbus_call_update_gl(DisplayChangeListener *dcl,
                                int x, int y, int w, int h)
{
#if defined(CONFIG_GBM) || defined(WIN32)
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);
#endif

    trace_dbus_update_gl(x, y, w, h);

#ifdef DBUS_DMABUF3
    if (ddl->dmabuf3_active_buffer_id) {
        pixman_region32_union_rect(&ddl->gl_damage, &ddl->gl_damage,
                                   x, y, w, h);
        dbus_display_listener_dmabuf3_present_buffer(ddl);
        return;
    }
#endif
    glFlush();
#ifdef CONFIG_GBM
    qemu_console_hw_gl_block(ddl->dcl.con, true);
    qemu_dbus_display1_listener_call_update_dmabuf(ddl->proxy,
        x, y, w, h,
        G_DBUS_CALL_FLAGS_NONE,
        DBUS_DEFAULT_TIMEOUT, NULL,
        dbus_update_gl_cb,
        g_object_ref(ddl));
#endif

#ifdef WIN32
    switch (ddl->ds_share) {
    case SHARE_KIND_MAPPED:
        egl_fb_read_rect(ddl->ds, &ddl->fb, x, y, w, h);
        dbus_gfx_update(dcl, x, y, w, h);
        break;
    case SHARE_KIND_D3DTEX: {
        Error *err = NULL;
        assert(ddl->d3d_texture);

        qemu_console_hw_gl_block(ddl->dcl.con, true);
        if (!d3d_texture2d_release0(ddl->d3d_texture, &err)) {
            error_report_err(err);
            return;
        }
        qemu_dbus_display1_listener_win32_d3d11_call_update_texture2d(
            ddl->d3d11_proxy,
            x, y, w, h,
            G_DBUS_CALL_FLAGS_NONE,
            DBUS_DEFAULT_TIMEOUT, NULL,
            dbus_update_gl_cb,
            g_object_ref(ddl));
        break;
    }
    default:
        g_warn_if_reached();
    }
#endif
}

#ifdef CONFIG_GBM
static void dbus_scanout_dmabuf_v1(DBusDisplayListener *ddl,
                                   QemuDmaBuf *dmabuf,
                                   GError **err)
{
    g_autoptr(GUnixFDList) fd_list = NULL;
    int fd;
    uint32_t width, height, stride, fourcc;
    uint64_t modifier;
    bool y0_top;

    fd = qemu_dmabuf_get_fds(dmabuf, NULL)[0];
    fd_list = g_unix_fd_list_new();
    if (g_unix_fd_list_append(fd_list, fd, err) != 0) {
        return;
    }

    ddl_discard_display_messages(ddl);

    width = qemu_dmabuf_get_width(dmabuf);
    height = qemu_dmabuf_get_height(dmabuf);
    stride = qemu_dmabuf_get_strides(dmabuf, NULL)[0];
    fourcc = qemu_dmabuf_get_fourcc(dmabuf);
    modifier = qemu_dmabuf_get_modifier(dmabuf);
    y0_top = qemu_dmabuf_get_y0_top(dmabuf);

    /* FIXME: add missing x/y/w/h support */
    qemu_dbus_display1_listener_call_scanout_dmabuf(
        ddl->proxy, g_variant_new_handle(0),
        width, height, stride, fourcc, modifier,
        y0_top, G_DBUS_CALL_FLAGS_NONE,
        -1, fd_list, NULL, NULL, NULL);
}

static void dbus_scanout_dmabuf_v2(DBusDisplayListener *ddl,
                                   QemuDmaBuf *dmabuf,
                                   GError **err)
{
    g_autoptr(GUnixFDList) fd_list = NULL;
    int i, fd_index[DMABUF_MAX_PLANES], num_fds;
    uint32_t x, y, width, height, fourcc, backing_width, backing_height;
    GVariant *fd, *offset, *stride, *fd_handles[DMABUF_MAX_PLANES];
    uint64_t modifier;
    bool y0_top;
    int nfds, noffsets, nstrides;
    const int *fds = qemu_dmabuf_get_fds(dmabuf, &nfds);
    const uint32_t *offsets = qemu_dmabuf_get_offsets(dmabuf, &noffsets);
    const uint32_t *strides = qemu_dmabuf_get_strides(dmabuf, &nstrides);
    uint32_t num_planes = qemu_dmabuf_get_num_planes(dmabuf);

    assert(nfds >= num_planes);
    assert(noffsets >= num_planes);
    assert(nstrides >= num_planes);

    fd_list = g_unix_fd_list_new();

    for (num_fds = 0; num_fds < num_planes; num_fds++) {
        int plane_fd = fds[num_fds];

        if (plane_fd < 0) {
            break;
        }

        fd_index[num_fds] = g_unix_fd_list_append(fd_list, plane_fd, err);
        if (fd_index[num_fds] < 0) {
            return;
        }
    }

    ddl_discard_display_messages(ddl);

    x = qemu_dmabuf_get_x(dmabuf);
    y = qemu_dmabuf_get_y(dmabuf);
    width = qemu_dmabuf_get_width(dmabuf);
    height = qemu_dmabuf_get_height(dmabuf);
    fourcc = qemu_dmabuf_get_fourcc(dmabuf);
    backing_width = qemu_dmabuf_get_backing_width(dmabuf);
    backing_height = qemu_dmabuf_get_backing_height(dmabuf);
    modifier = qemu_dmabuf_get_modifier(dmabuf);
    y0_top = qemu_dmabuf_get_y0_top(dmabuf);

    offset = g_variant_new_fixed_array(G_VARIANT_TYPE_UINT32,
                                       offsets, num_planes, sizeof(uint32_t));
    stride = g_variant_new_fixed_array(G_VARIANT_TYPE_UINT32,
                                       strides, num_planes, sizeof(uint32_t));

    for (i = 0; i < num_fds; i++) {
        fd_handles[i] = g_variant_new_handle(fd_index[i]);
    }
    fd = g_variant_new_array(G_VARIANT_TYPE_HANDLE, fd_handles, num_fds);

    qemu_dbus_display1_listener_unix_scanout_dmabuf2_call_scanout_dmabuf2(
        ddl->scanout_dmabuf_v2_proxy, fd, x, y, width, height, offset, stride,
        num_planes, fourcc, backing_width, backing_height, modifier, y0_top,
        G_DBUS_CALL_FLAGS_NONE, -1, fd_list, NULL, NULL, NULL);
}

static bool dbus_call_scanout_dmabuf(DBusDisplayListener *ddl,
                                     QemuDmaBuf *dmabuf)
{
    g_autoptr(GError) err = NULL;

#ifdef DBUS_DMABUF3
    if (ddl->scanout_dmabuf3_proxy && !ddl->dmabuf3_import_failed &&
        dbus_display_listener_dmabuf3_validate(ddl, dmabuf) &&
        dbus_display_listener_dmabuf3_supports_format(ddl, dmabuf)) {
        if (dbus_display_listener_dmabuf3_register_buffer(ddl, dmabuf)) {
            return true;
        }
        /* Avoid a synchronous failed import on each subsequent flip. */
        ddl->dmabuf3_import_failed = true;
    }
    if (ddl->dmabuf3_active_buffer_id) {
        dbus_display_listener_dmabuf3_reset(ddl);
    }
#endif
    if (ddl->scanout_dmabuf_v2_proxy) {
        dbus_scanout_dmabuf_v2(ddl, dmabuf, &err);
    } else {
        if (qemu_dmabuf_get_num_planes(dmabuf) > 1) {
            error_report("Peer does not support multi plane dmabuf");
            return false;
        }
        dbus_scanout_dmabuf_v1(ddl, dmabuf, &err);
    }

    if (err) {
        error_report("Failed to scanout dmabuf: %s", err->message);
        return false;
    }

    return true;
}

static void dbus_scanout_dmabuf(DisplayChangeListener *dcl,
                                QemuDmaBuf *dmabuf)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    if (dbus_call_scanout_dmabuf(ddl, dmabuf)) {
        ddl->scanout_dmabuf = dmabuf;
    }
}
#endif /* GBM */
#endif /* OPENGL */

#ifdef WIN32
static bool dbus_scanout_map(DBusDisplayListener *ddl)
{
    g_autoptr(GError) err = NULL;
    BOOL success;
    HANDLE target_handle;

    if (ddl->ds_share == SHARE_KIND_MAPPED) {
        return true;
    }

    if (!ddl->can_share_map || !ddl->ds->share_handle) {
        return false;
    }

    success = DuplicateHandle(
        GetCurrentProcess(),
        ddl->ds->share_handle,
        ddl->peer_process,
        &target_handle,
        FILE_MAP_READ | SECTION_QUERY,
        FALSE, 0);
    if (!success) {
        g_autofree char *msg = g_win32_error_message(GetLastError());
        g_debug("Failed to DuplicateHandle: %s", msg);
        ddl->can_share_map = false;
        return false;
    }

    ddl_discard_display_messages(ddl);

    if (!qemu_dbus_display1_listener_win32_map_call_scanout_map_sync(
            ddl->map_proxy,
            GPOINTER_TO_UINT(target_handle),
            ddl->ds->share_handle_offset,
            surface_width(ddl->ds),
            surface_height(ddl->ds),
            surface_stride(ddl->ds),
            surface_format(ddl->ds),
            G_DBUS_CALL_FLAGS_NONE,
            DBUS_DEFAULT_TIMEOUT,
            NULL,
            &err)) {
        g_debug("Failed to call ScanoutMap: %s", err->message);
        ddl->can_share_map = false;
        return false;
    }

    ddl->ds_share = SHARE_KIND_MAPPED;

    return true;
}

#ifdef CONFIG_OPENGL
static bool
dbus_scanout_share_d3d_texture(
    DBusDisplayListener *ddl,
    ID3D11Texture2D *tex,
    bool backing_y_0_top,
    uint32_t backing_width,
    uint32_t backing_height,
    uint32_t x, uint32_t y,
    uint32_t w, uint32_t h)
{
    Error *err = NULL;
    BOOL success;
    HANDLE share_handle, target_handle;

    if (!d3d_texture2d_release0(tex, &err)) {
        error_report_err(err);
        return false;
    }

    if (!d3d_texture2d_share(tex, &share_handle, &err)) {
        error_report_err(err);
        return false;
    }

    success = DuplicateHandle(
        GetCurrentProcess(),
        share_handle,
        ddl->peer_process,
        &target_handle,
        0,
        FALSE, DUPLICATE_SAME_ACCESS);
    if (!success) {
        g_autofree char *msg = g_win32_error_message(GetLastError());
        g_debug("Failed to DuplicateHandle: %s", msg);
        CloseHandle(share_handle);
        return false;
    }

    ddl_discard_display_messages(ddl);

    qemu_dbus_display1_listener_win32_d3d11_call_scanout_texture2d(
        ddl->d3d11_proxy,
        GPOINTER_TO_INT(target_handle),
        backing_width,
        backing_height,
        backing_y_0_top,
        x, y, w, h,
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        NULL, NULL, NULL);

    CloseHandle(share_handle);

    if (!d3d_texture2d_acquire0(tex, &err)) {
        error_report_err(err);
        return false;
    }

    ddl->d3d_texture = tex;
    ddl->ds_share = SHARE_KIND_D3DTEX;

    return true;
}
#endif /* CONFIG_OPENGL */
#else /* !WIN32 */
static bool dbus_scanout_map(DBusDisplayListener *ddl)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GUnixFDList) fd_list = NULL;

    if (ddl->ds_share == SHARE_KIND_MAPPED) {
        return true;
    }

    if (!ddl->can_share_map || ddl->ds->share_handle == SHAREABLE_NONE) {
        return false;
    }

    ddl_discard_display_messages(ddl);
    fd_list = g_unix_fd_list_new();
    if (g_unix_fd_list_append(fd_list, ddl->ds->share_handle, &err) != 0) {
        g_debug("Failed to setup scanout map fdlist: %s", err->message);
        ddl->can_share_map = false;
        return false;
    }

    if (!qemu_dbus_display1_listener_unix_map_call_scanout_map_sync(
            ddl->map_proxy,
            g_variant_new_handle(0),
            ddl->ds->share_handle_offset,
            surface_width(ddl->ds),
            surface_height(ddl->ds),
            surface_stride(ddl->ds),
            surface_format(ddl->ds),
            G_DBUS_CALL_FLAGS_NONE,
            DBUS_DEFAULT_TIMEOUT,
            fd_list,
            NULL,
            NULL,
            &err)) {
        g_debug("Failed to call ScanoutMap: %s", err->message);
        ddl->can_share_map = false;
        return false;
    }

    ddl->ds_share = SHARE_KIND_MAPPED;

    return true;
}
#endif /* WIN32 */

#ifdef CONFIG_OPENGL
static void dbus_scanout_texture(DisplayChangeListener *dcl,
                                 uint32_t tex_id,
                                 bool backing_y_0_top,
                                 uint32_t backing_width,
                                 uint32_t backing_height,
                                 uint32_t x, uint32_t y,
                                 uint32_t w, uint32_t h,
                                 void *d3d_tex2d)
{
#if defined(CONFIG_GBM) || defined(WIN32)
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);
#endif

    trace_dbus_scanout_texture(tex_id, backing_y_0_top,
                               backing_width, backing_height, x, y, w, h);
#ifdef CONFIG_GBM
    g_autoptr(QemuDmaBuf) dmabuf = NULL;
    int fd[DMABUF_MAX_PLANES], num_planes;
    uint32_t offset[DMABUF_MAX_PLANES], stride[DMABUF_MAX_PLANES], fourcc;
    uint64_t modifier;

    assert(tex_id);
    if (!egl_dmabuf_export_texture(tex_id, fd, (EGLint *)offset, (EGLint *)stride,
                                   (EGLint *)&fourcc, &num_planes, &modifier)) {
        error_report("%s: failed to export dmabuf for texture", __func__);
        return;
    }
    dmabuf = qemu_dmabuf_new(w, h, offset, stride, x, y, backing_width,
                             backing_height, fourcc, modifier, fd, num_planes,
                             false, backing_y_0_top);

    if (dbus_call_scanout_dmabuf(ddl, dmabuf)) {
        ddl->scanout_dmabuf = NULL;
    }
    qemu_dmabuf_close(dmabuf);
#endif

#ifdef WIN32
    /* there must be a matching gfx_switch before */
    assert(surface_width(ddl->ds) == w);
    assert(surface_height(ddl->ds) == h);

    if (d3d_tex2d) {
        dbus_scanout_share_d3d_texture(ddl, d3d_tex2d, backing_y_0_top,
                                       backing_width, backing_height, x, y, w, h);
    } else {
        dbus_scanout_map(ddl);
        egl_fb_setup_for_tex(&ddl->fb, backing_width, backing_height, tex_id, false);
    }
#endif
}

#ifdef CONFIG_GBM
static void dbus_cursor_dmabuf(DisplayChangeListener *dcl,
                               QemuDmaBuf *dmabuf, bool have_hot,
                               uint32_t hot_x, uint32_t hot_y)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);
    DisplaySurface *ds;
    GVariant *v_data = NULL;
    egl_fb cursor_fb = EGL_FB_INIT;
    uint32_t width, height, texture;

    if (!dmabuf) {
        qemu_dbus_display1_listener_call_mouse_set(
            ddl->proxy, 0, 0, false,
            G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
        return;
    }

    ddl_discard_cursor_messages(ddl);

    egl_dmabuf_import_texture(dmabuf);
    texture = qemu_dmabuf_get_texture(dmabuf);
    if (!texture) {
        return;
    }

    width = qemu_dmabuf_get_width(dmabuf);
    height = qemu_dmabuf_get_height(dmabuf);

    egl_fb_setup_for_tex(&cursor_fb, width, height, texture, false);
    ds = qemu_create_displaysurface(width, height);
    egl_fb_read(ds, &cursor_fb);
    egl_fb_destroy(&cursor_fb);

    v_data = g_variant_new_from_data(
        G_VARIANT_TYPE("ay"),
        surface_data(ds),
        surface_width(ds) * surface_height(ds) * 4,
        TRUE,
        (GDestroyNotify)qemu_free_displaysurface,
        ds);
    qemu_dbus_display1_listener_call_cursor_define(
        ddl->proxy,
        surface_width(ds),
        surface_height(ds),
        hot_x,
        hot_y,
        v_data,
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        NULL,
        NULL,
        NULL);
}

static void dbus_release_dmabuf(DisplayChangeListener *dcl,
                                QemuDmaBuf *dmabuf)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    if (ddl->scanout_dmabuf != dmabuf) {
        return;
    }

    dbus_scanout_disable(dcl);
    ddl->scanout_dmabuf = NULL;
}
#endif /* GBM */

static void dbus_gl_cursor_position(DisplayChangeListener *dcl,
                                 uint32_t pos_x, uint32_t pos_y)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    qemu_dbus_display1_listener_call_mouse_set(
        ddl->proxy, pos_x, pos_y, true,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void dbus_scanout_update(DisplayChangeListener *dcl,
                                uint32_t x, uint32_t y,
                                uint32_t w, uint32_t h)
{
    dbus_call_update_gl(dcl, x, y, w, h);
}

static void dbus_gl_refresh(DisplayChangeListener *dcl)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    qemu_console_hw_update(dcl->con);

    if (!ddl->ds || qemu_console_is_gl_blocked(ddl->dcl.con)) {
        return;
    }

#ifdef DBUS_DMABUF3
    if (ddl->dmabuf3_active_buffer_id) {
        /*
         * Present consumes the complete region. Never mutate the pixman
         * rectangle list while iterating over it below.
         */
        if (pixman_region32_not_empty(&ddl->gl_damage)) {
            dbus_display_listener_dmabuf3_present_buffer(ddl);
        }
        return;
    }
#endif
#ifdef CONFIG_PIXMAN
    int n_rects = pixman_region32_n_rects(&ddl->gl_damage);

    for (int i = 0; i < n_rects; i++) {
        pixman_box32_t *box;
        box = pixman_region32_rectangles(&ddl->gl_damage, NULL) + i;
        /* TODO: Add a UpdateList call to send multiple updates at once */
        dbus_call_update_gl(dcl, box->x1, box->y1,
                            box->x2 - box->x1, box->y2 - box->y1);
    }
    pixman_region32_clear(&ddl->gl_damage);
#else
    if (ddl->gl_damage) {
        dbus_call_update_gl(dcl, 0, 0,
                            surface_width(ddl->ds), surface_height(ddl->ds));
        ddl->gl_damage = 0;
    }
#endif
}
#endif /* OPENGL */

static void dbus_refresh(DisplayChangeListener *dcl)
{
    qemu_console_hw_update(dcl->con);
}

#ifdef CONFIG_OPENGL
static void dbus_gl_gfx_update(DisplayChangeListener *dcl,
                               int x, int y, int w, int h)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

#ifdef CONFIG_PIXMAN
    pixman_region32_t rect_region;
    pixman_region32_init_rect(&rect_region, x, y, w, h);
    pixman_region32_union(&ddl->gl_damage, &ddl->gl_damage, &rect_region);
    pixman_region32_fini(&rect_region);
#else
    ddl->gl_damage++;
#endif
}
#endif

static void dbus_gfx_update_sub(DBusDisplayListener *ddl,
                                int x, int y, int w, int h)
{
    pixman_image_t *img;
    size_t stride;
    GVariant *v_data;

    /* make a copy, since gvariant only handles linear data */
    stride = w * DIV_ROUND_UP(PIXMAN_FORMAT_BPP(surface_format(ddl->ds)), 8);
    img = pixman_image_create_bits(surface_format(ddl->ds),
                                   w, h, NULL, stride);
#ifdef CONFIG_PIXMAN
    pixman_image_composite(PIXMAN_OP_SRC, ddl->ds->image, NULL, img,
                           x, y, 0, 0, 0, 0, w, h);
#else
    {
        uint8_t *src = (uint8_t *)pixman_image_get_data(ddl->ds->image);
        uint8_t *dst = (uint8_t *)pixman_image_get_data(img);
        int bp = PIXMAN_FORMAT_BPP(surface_format(ddl->ds)) / 8;
        int hh;

        for (hh = 0; hh < h; hh++) {
            memcpy(&dst[stride * hh],
                   &src[surface_stride(ddl->ds) * (hh + y) + x * bp],
                   stride);
        }
    }
#endif
    v_data = g_variant_new_from_data(
        G_VARIANT_TYPE("ay"),
        pixman_image_get_data(img),
        pixman_image_get_stride(img) * h,
        TRUE,
        (GDestroyNotify)pixman_image_unref,
        img);
    qemu_dbus_display1_listener_call_update(ddl->proxy,
        x, y, w, h, pixman_image_get_stride(img), pixman_image_get_format(img),
        v_data,
        G_DBUS_CALL_FLAGS_NONE,
        DBUS_DEFAULT_TIMEOUT, NULL, NULL, NULL);
}

static void ddl_scanout(DBusDisplayListener *ddl)
{
    GVariant *v_data;

    v_data = g_variant_new_from_data(
        G_VARIANT_TYPE("ay"), surface_data(ddl->ds),
        surface_stride(ddl->ds) * surface_height(ddl->ds), TRUE,
        (GDestroyNotify)pixman_image_unref, pixman_image_ref(ddl->ds->image));

    ddl_discard_display_messages(ddl);

    qemu_dbus_display1_listener_call_scanout(
        ddl->proxy, surface_width(ddl->ds), surface_height(ddl->ds),
        surface_stride(ddl->ds), surface_format(ddl->ds), v_data,
        G_DBUS_CALL_FLAGS_NONE, DBUS_DEFAULT_TIMEOUT, NULL, NULL, NULL);
}

static void dbus_gfx_update(DisplayChangeListener *dcl,
                            int x, int y, int w, int h)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    assert(ddl->ds);

    trace_dbus_update(x, y, w, h);

    if (dbus_scanout_map(ddl)) {
#ifdef WIN32
        qemu_dbus_display1_listener_win32_map_call_update_map(
            ddl->map_proxy,
            x, y, w, h,
            G_DBUS_CALL_FLAGS_NONE,
            DBUS_DEFAULT_TIMEOUT, NULL, NULL, NULL);
#else
        qemu_dbus_display1_listener_unix_map_call_update_map(
            ddl->map_proxy,
            x, y, w, h,
            G_DBUS_CALL_FLAGS_NONE,
            DBUS_DEFAULT_TIMEOUT, NULL, NULL, NULL);
#endif
        return;
    }

    if (x == 0 && y == 0 && w == surface_width(ddl->ds) && h == surface_height(ddl->ds)) {
        return ddl_scanout(ddl);
    }

    dbus_gfx_update_sub(ddl, x, y, w, h);
}

#ifdef CONFIG_OPENGL
static void dbus_gl_gfx_switch(DisplayChangeListener *dcl,
                               struct DisplaySurface *new_surface)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    trace_dbus_gl_gfx_switch(new_surface);

    ddl->ds = new_surface;
    ddl->ds_share = SHARE_KIND_NONE;
    if (ddl->ds) {
        int width = surface_width(ddl->ds);
        int height = surface_height(ddl->ds);

        /* TODO: lazy send dmabuf (there are unnecessary sent otherwise) */
        dbus_scanout_texture(&ddl->dcl, ddl->ds->texture, false,
                             width, height, 0, 0, width, height, NULL);
    }
}
#endif

static void dbus_gfx_switch(DisplayChangeListener *dcl,
                            struct DisplaySurface *new_surface)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    ddl->ds = new_surface;
    ddl->ds_share = SHARE_KIND_NONE;
}

static void dbus_mouse_set(DisplayChangeListener *dcl,
                           int x, int y, bool on)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);

    qemu_dbus_display1_listener_call_mouse_set(
        ddl->proxy, x, y, on, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void dbus_cursor_define(DisplayChangeListener *dcl,
                               QEMUCursor *c)
{
    DBusDisplayListener *ddl = container_of(dcl, DBusDisplayListener, dcl);
    GVariant *v_data = NULL;

    ddl_discard_cursor_messages(ddl);

    v_data = g_variant_new_from_data(
        G_VARIANT_TYPE("ay"),
        c->data,
        c->width * c->height * 4,
        TRUE,
        (GDestroyNotify)cursor_unref,
        cursor_ref(c));

    qemu_dbus_display1_listener_call_cursor_define(
        ddl->proxy,
        c->width,
        c->height,
        c->hot_x,
        c->hot_y,
        v_data,
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        NULL,
        NULL,
        NULL);
}

#ifdef CONFIG_OPENGL
const DisplayChangeListenerOps dbus_gl_dcl_ops = {
    .dpy_name                = "dbus-gl",
    .dpy_gfx_update          = dbus_gl_gfx_update,
    .dpy_gfx_switch          = dbus_gl_gfx_switch,
    .dpy_gfx_check_format    = console_gl_check_format,
    .dpy_refresh             = dbus_gl_refresh,
    .dpy_mouse_set           = dbus_mouse_set,
    .dpy_cursor_define       = dbus_cursor_define,

    .dpy_gl_scanout_disable  = dbus_scanout_disable,
    .dpy_gl_scanout_texture  = dbus_scanout_texture,
#ifdef CONFIG_GBM
    .dpy_gl_scanout_dmabuf   = dbus_scanout_dmabuf,
    .dpy_gl_cursor_dmabuf    = dbus_cursor_dmabuf,
    .dpy_gl_release_dmabuf   = dbus_release_dmabuf,
#endif
    .dpy_gl_cursor_position  = dbus_gl_cursor_position,
    .dpy_gl_update           = dbus_scanout_update,
};
#endif

const DisplayChangeListenerOps dbus_dcl_ops = {
    .dpy_name                = "dbus",
    .dpy_gfx_update          = dbus_gfx_update,
    .dpy_gfx_switch          = dbus_gfx_switch,
    .dpy_refresh             = dbus_refresh,
    .dpy_mouse_set           = dbus_mouse_set,
    .dpy_cursor_define       = dbus_cursor_define,
};

static void
dbus_display_listener_dispose(GObject *object)
{
    DBusDisplayListener *ddl = DBUS_DISPLAY_LISTENER(object);

    qemu_console_unregister_listener(&ddl->dcl);
    g_clear_object(&ddl->conn);
    g_clear_pointer(&ddl->bus_name, g_free);
    g_clear_object(&ddl->proxy);
    g_clear_object(&ddl->map_proxy);
#ifdef WIN32
    g_clear_object(&ddl->d3d11_proxy);
    g_clear_pointer(&ddl->peer_process, CloseHandle);
#ifdef CONFIG_OPENGL
    egl_fb_destroy(&ddl->fb);
#endif
#else /* !WIN32 */
#ifdef DBUS_DMABUF3
    dbus_display_listener_dmabuf3_reset(ddl);
    g_clear_object(&ddl->scanout_dmabuf3_proxy);
    g_clear_pointer(&ddl->scanout_dmabuf3_formats, g_array_unref);
#endif
    g_clear_object(&ddl->scanout_dmabuf_v2_proxy);
#endif
#ifdef CONFIG_PIXMAN
    pixman_region32_fini(&ddl->gl_damage);
#endif

    G_OBJECT_CLASS(dbus_display_listener_parent_class)->dispose(object);
}

static void
dbus_display_listener_class_init(DBusDisplayListenerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = dbus_display_listener_dispose;
}

static void
dbus_display_listener_init(DBusDisplayListener *ddl)
{
#ifdef CONFIG_PIXMAN
    pixman_region32_init(&ddl->gl_damage);
#endif
}

const char *
dbus_display_listener_get_bus_name(DBusDisplayListener *ddl)
{
    return ddl->bus_name ?: "p2p";
}

DBusDisplayConsole *
dbus_display_listener_get_console(DBusDisplayListener *ddl)
{
    return ddl->console;
}

static bool
dbus_display_listener_implements(DBusDisplayListener *ddl, const char *iface)
{
    QemuDBusDisplay1Listener *l = QEMU_DBUS_DISPLAY1_LISTENER(ddl->proxy);
    const char * const *interfaces;
    bool implements;

    interfaces = qemu_dbus_display1_listener_get_interfaces(l);
    implements = interfaces && g_strv_contains(interfaces, iface);
    if (!implements) {
        g_debug("Display listener does not implement: `%s`", iface);
    }

    return implements;
}

#ifdef WIN32
static bool
dbus_display_listener_setup_peer_process(DBusDisplayListener *ddl)
{
    g_autoptr(GError) err = NULL;
    GDBusConnection *conn;
    GIOStream *stream;
    GSocket *sock;
    g_autoptr(GCredentials) creds = NULL;
    DWORD *pid;

    if (ddl->peer_process) {
        return true;
    }

    conn = g_dbus_proxy_get_connection(G_DBUS_PROXY(ddl->proxy));
    stream = g_dbus_connection_get_stream(conn);

    if (!G_IS_UNIX_CONNECTION(stream)) {
        return false;
    }

    sock = g_socket_connection_get_socket(G_SOCKET_CONNECTION(stream));
    creds = g_socket_get_credentials(sock, &err);

    if (!creds) {
        g_debug("Failed to get peer credentials: %s", err->message);
        return false;
    }

    pid = g_credentials_get_native(creds, G_CREDENTIALS_TYPE_WIN32_PID);

    if (pid == NULL) {
        g_debug("Failed to get peer PID");
        return false;
    }

    ddl->peer_process = OpenProcess(
        PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION,
        false, *pid);

    if (!ddl->peer_process) {
        g_autofree char *msg = g_win32_error_message(GetLastError());
        g_debug("Failed to OpenProcess: %s", msg);
        return false;
    }

    return true;
}
#endif

static void
dbus_display_listener_setup_d3d11(DBusDisplayListener *ddl)
{
#ifdef WIN32
    g_autoptr(GError) err = NULL;

    if (!dbus_display_listener_implements(ddl,
            "org.qemu.Display1.Listener.Win32.D3d11")) {
        return;
    }

    if (!dbus_display_listener_setup_peer_process(ddl)) {
        return;
    }

    ddl->d3d11_proxy =
        qemu_dbus_display1_listener_win32_d3d11_proxy_new_sync(ddl->conn,
            G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
            NULL,
            "/org/qemu/Display1/Listener",
            NULL,
            &err);
    if (!ddl->d3d11_proxy) {
        g_debug("Failed to setup win32 d3d11 proxy: %s", err->message);
        return;
    }
#endif
}

static void
dbus_display_listener_setup_shared_map(DBusDisplayListener *ddl)
{
    g_autoptr(GError) err = NULL;

#ifdef WIN32
    if (!dbus_display_listener_implements(
            ddl, "org.qemu.Display1.Listener.Win32.Map")) {
        return;
    }

    if (!dbus_display_listener_setup_peer_process(ddl)) {
        return;
    }

    ddl->map_proxy =
        qemu_dbus_display1_listener_win32_map_proxy_new_sync(ddl->conn,
            G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
            NULL,
            "/org/qemu/Display1/Listener",
            NULL,
            &err);
    if (!ddl->map_proxy) {
        g_debug("Failed to setup win32 map proxy: %s", err->message);
        return;
    }

    ddl->can_share_map = true;
#else /* !WIN32 */
    if (!dbus_display_listener_implements(
            ddl, "org.qemu.Display1.Listener.Unix.Map")) {
        return;
    }
    ddl->map_proxy = qemu_dbus_display1_listener_unix_map_proxy_new_sync(
        ddl->conn, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START, NULL,
        "/org/qemu/Display1/Listener", NULL, &err);
    if (!ddl->map_proxy) {
        g_debug("Failed to setup Unix map proxy: %s", err->message);
        return;
    }

    ddl->can_share_map = true;
#endif
}

static void dbus_display_listener_setup_scanout_dmabuf_v2(DBusDisplayListener *ddl)
{
#ifndef WIN32
    g_autoptr(GError) err = NULL;

    if (!dbus_display_listener_implements(
            ddl, "org.qemu.Display1.Listener.Unix.ScanoutDMABUF2")) {
        return;
    }
    ddl->scanout_dmabuf_v2_proxy =
        qemu_dbus_display1_listener_unix_scanout_dmabuf2_proxy_new_sync(
            ddl->conn, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START, NULL,
            "/org/qemu/Display1/Listener", NULL, &err);
    if (!ddl->scanout_dmabuf_v2_proxy) {
        g_debug("Failed to setup Unix scanout dmabuf v2 proxy: %s", err->message);
        return;
    }
#endif
}

static void dbus_display_listener_setup_dmabuf3(DBusDisplayListener *ddl)
{
#ifdef DBUS_DMABUF3
    g_autoptr(GError) err = NULL;

    if (!dbus_display_listener_implements(
            ddl, "org.qemu.Display1.Listener.Unix.DMABUF3")) {
        return;
    }

    ddl->scanout_dmabuf3_proxy =
        qemu_dbus_display1_listener_unix_dmabuf3_proxy_new_sync(
            ddl->conn, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START, NULL,
            "/org/qemu/Display1/Listener", NULL, &err);
    if (!ddl->scanout_dmabuf3_proxy ||
        !dbus_display_listener_dmabuf3_setup_formats(ddl)) {
        g_debug("Failed to setup Unix DMABUF3 proxy: %s",
                err ? err->message : "capability negotiation failed");
        g_clear_object(&ddl->scanout_dmabuf3_proxy);
        return;
    }

#endif
}

static void
dbus_conn_closed(GDBusConnection *conn,
                 gboolean remote_peer_vanished,
                 GError *error,
                 gpointer user_data)
{
    DBusDisplayListener *ddl = DBUS_DISPLAY_LISTENER(user_data);

    if (ddl->dbus_filter) {
        g_dbus_connection_remove_filter(ddl->conn, ddl->dbus_filter);
        ddl->dbus_filter = 0;
    }
}

static GDBusMessage *
dbus_filter(GDBusConnection *connection,
            GDBusMessage    *message,
            gboolean         incoming,
            gpointer         user_data)
{
    DBusDisplayListener *ddl = DBUS_DISPLAY_LISTENER(user_data);
    guint32 serial, discard_serial;

    if (incoming) {
        return message;
    }

    serial = g_dbus_message_get_serial(message);

    discard_serial = g_atomic_int_get(&ddl->display_serial_to_discard);
    if (serial <= discard_serial) {
        const char *member = g_dbus_message_get_member(message);
        static const char *const display_messages[] = {
            "Scanout",
            "Update",
#ifdef CONFIG_GBM
            "ScanoutDMABUF",
            "UpdateDMABUF",
#endif
            "ScanoutMap",
            "UpdateMap",
            "Disable",
            NULL,
        };

        if (g_strv_contains(display_messages, member)) {
            trace_dbus_filter(serial, discard_serial);
            g_object_unref(message);
            return NULL;
        }
    }

    discard_serial = g_atomic_int_get(&ddl->cursor_serial_to_discard);
    if (serial <= discard_serial) {
        const gchar *member = g_dbus_message_get_member(message);
        static const char *const cursor_messages[] = {
            "CursorDefine",
            NULL
        };

        if (g_strv_contains(cursor_messages, member)) {
            trace_dbus_filter(serial, discard_serial);
            g_object_unref(message);
            return NULL;
        }
    }

    return message;
}

DBusDisplayListener *
dbus_display_listener_new(const char *bus_name,
                          GDBusConnection *conn,
                          DBusDisplayConsole *console)
{
    const DisplayChangeListenerOps *ops = &dbus_dcl_ops;
    DBusDisplayListener *ddl;
    QemuConsole *con;
    g_autoptr(GError) err = NULL;

    ddl = g_object_new(DBUS_DISPLAY_TYPE_LISTENER, NULL);
    ddl->proxy =
        qemu_dbus_display1_listener_proxy_new_sync(conn,
            G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
            NULL,
            "/org/qemu/Display1/Listener",
            NULL,
            &err);
    if (!ddl->proxy) {
        error_report("Failed to setup proxy: %s", err->message);
        g_object_unref(conn);
        g_object_unref(ddl);
        return NULL;
    }

    ddl->dbus_filter = g_dbus_connection_add_filter(conn, dbus_filter, g_object_ref(ddl), g_object_unref);
    g_signal_connect(conn, "closed", G_CALLBACK(dbus_conn_closed), ddl);
    ddl->bus_name = g_strdup(bus_name);
    ddl->conn = conn;
    ddl->console = console;

    dbus_display_listener_setup_shared_map(ddl);
    trace_dbus_can_share_map(ddl->can_share_map);
    dbus_display_listener_setup_d3d11(ddl);
    dbus_display_listener_setup_dmabuf3(ddl);
    dbus_display_listener_setup_scanout_dmabuf_v2(ddl);

    con = qemu_console_lookup_by_index(dbus_display_console_get_index(console));
    assert(con);
#ifdef CONFIG_OPENGL
    if (display_opengl) {
        ops = &dbus_gl_dcl_ops;
    }
#endif
    qemu_console_register_listener(con, &ddl->dcl, ops);
    qemu_console_listener_set_refresh(&ddl->dcl, 8);

    return ddl;
}
