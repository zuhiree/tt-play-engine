/*
 * TT Vulkan - showing Vulkan pictures on TT Display (VK_KHR_wayland_surface + VK_KHR_swapchain).
 *
 * The phone's driver draws into ordinary Vulkan images. When a game presents,
 * the image is copied into memory the CPU can read and handed to TT Display
 * as a Wayland shared-memory picture on the window Wine made for the game.
 *
 * Copyright (c) 2026 Top Tutorials. MIT License.
 */
#define _GNU_SOURCE
#include "ttvk.h"

#include <android/native_window.h>
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#define MAX_IMAGES 8
#define MAX_WL_BUFFERS 4

typedef struct ttvk_surface {
    uint32_t magic;
    struct wl_display *display;
    struct wl_surface *surface;
} ttvk_surface;
#define SURFACE_MAGIC 0x54545653u

typedef struct wl_buf {
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    bool busy;
} wl_buf;

typedef struct sc_image {
    VkImage image;
    VkDeviceMemory memory;
    VkBuffer readback;
    VkDeviceMemory readback_memory;
    void *readback_ptr;
    VkCommandBuffer cmd;
    VkFence fence;
    bool acquired;
} sc_image;

typedef struct ttvk_swapchain {
    uint32_t magic;
    ttvk_device *dev;
    ttvk_surface *surf;
    VkExtent2D extent;
    VkFormat format;
    VkPresentModeKHR mode;
    bool swap_rb;          /* RGBA images: red and blue change places for Wayland */
    bool coherent;
    VkDeviceSize atom;
    uint32_t count, next;
    sc_image img[MAX_IMAGES];
    VkCommandPool pool;
    uint32_t pool_family;
    bool recorded;
    pthread_mutex_t lock;

    /* Wayland side: our own event queue on Wine's connection */
    struct wl_event_queue *queue;
    struct wl_display *display_wrapper;
    struct wl_surface *surface_wrapper;
    struct wl_registry *registry;
    struct wl_shm *shm;
    uint32_t shm_format;
    wl_buf bufs[MAX_WL_BUFFERS];
    int nbufs;
    struct wl_callback *frame_cb;
    uint64_t presents;

    /* direct presentation: see ttdisplay_* functions below */
    ANativeWindow *direct_window;
    bool direct_active;
} ttvk_swapchain;
#define SWAPCHAIN_MAGIC 0x54545357u

/* ================================================================== direct presentation
 *
 * TT Display is TT Play's own (software) Wayland compositor: wl_surface_commit() above
 * keeps it correctly informed of this window (mapped state, size, input hit-testing), but
 * whether it actually draws the window's picture depends on its own, separately evolving
 * compositing logic - logic that has already needed more than one fix for 3D windows
 * specifically. Rather than depend on that composited path for the one thing a game truly
 * needs (its own picture reliably reaching the screen), the same ANativeWindow TT Display
 * draws into is used here directly: once TT Display hands over producer rights (see
 * ttdisplay_set_external_producer() in ttd_android.c), each presented picture is written
 * straight to it with the same ANativeWindow_lock()/unlockAndPost() TT Display itself uses,
 * bypassing its composited draw path entirely. TT Display keeps tracking window state from
 * the commits below as before, which is still what keyboard and pointer routing relies on.
 */

typedef ANativeWindow *(*ttdisplay_acquire_window_fn)(void);
typedef void (*ttdisplay_set_external_producer_fn)(bool);

static ttdisplay_acquire_window_fn g_ttd_acquire_window;
static ttdisplay_set_external_producer_fn g_ttd_set_external_producer;
static bool g_ttd_resolved;

static void direct_present_resolve(void)
{
    if (g_ttd_resolved) return;
    g_ttd_resolved = true;
    /* libttdisplay.so is loaded elsewhere, from Java, well before any game can start;
     * RTLD_NOLOAD just looks up the already-loaded library instead of loading a new one. */
    void *h = dlopen("libttdisplay.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) { TTVK_ONCE("TT Display's library is not loaded; pictures will only show through it"); return; }
    g_ttd_acquire_window = (ttdisplay_acquire_window_fn)dlsym(h, "ttdisplay_acquire_window");
    g_ttd_set_external_producer = (ttdisplay_set_external_producer_fn)dlsym(h, "ttdisplay_set_external_producer");
    if (!g_ttd_acquire_window || !g_ttd_set_external_producer)
        TTVK_ONCE("TT Display is missing the direct-presentation functions (old engine on a new app?)");
}

/* called once the swapchain's real Wayland surface is set up (wl_setup() succeeded) */
static void direct_present_start(ttvk_swapchain *sc)
{
    direct_present_resolve();
    if (!g_ttd_acquire_window || !g_ttd_set_external_producer) return;
    sc->direct_window = g_ttd_acquire_window();
    if (!sc->direct_window) return;
    if (ANativeWindow_setBuffersGeometry(sc->direct_window, (int32_t)sc->extent.width,
            (int32_t)sc->extent.height, WINDOW_FORMAT_RGBX_8888) != 0) {
        ANativeWindow_release(sc->direct_window);
        sc->direct_window = NULL;
        return;
    }
    g_ttd_set_external_producer(true);
    sc->direct_active = true;
}

static void direct_present_stop(ttvk_swapchain *sc)
{
    if (sc->direct_active && g_ttd_set_external_producer) g_ttd_set_external_producer(false);
    sc->direct_active = false;
    if (sc->direct_window) { ANativeWindow_release(sc->direct_window); sc->direct_window = NULL; }
}

/* one row of w BGRA/RGBA texels, same byte-order fix-up as copy_picture() further below */
static void direct_copy_row(bool swap_rb, const uint32_t *src, uint32_t *dst, size_t w)
{
    if (!swap_rb) { memcpy(dst, src, w * 4); return; }
    for (size_t i = 0; i < w; i++) {
        uint32_t p = src[i];
        dst[i] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
    }
}

/* writes one picture straight to the real screen */
static void direct_present_show(ttvk_swapchain *sc, const uint8_t *readback_ptr)
{
    if (!sc->direct_active || !sc->direct_window) return;
    ANativeWindow_Buffer buf;
    if (ANativeWindow_lock(sc->direct_window, &buf, NULL) != 0) return;
    if (buf.width < (int32_t)sc->extent.width || buf.height < (int32_t)sc->extent.height) {
        ANativeWindow_unlockAndPost(sc->direct_window);
        return;
    }
    if ((uint32_t)buf.stride == sc->extent.width) {
        /* tightly packed either side: one big "row" */
        direct_copy_row(sc->swap_rb, (const uint32_t *)readback_ptr, (uint32_t *)buf.bits,
                         (size_t)sc->extent.width * sc->extent.height);
    } else {
        const uint8_t *src = readback_ptr;
        uint8_t *dst = (uint8_t *)buf.bits;
        for (uint32_t y = 0; y < sc->extent.height; y++) {
            direct_copy_row(sc->swap_rb, (const uint32_t *)src, (uint32_t *)dst, sc->extent.width);
            src += (size_t)sc->extent.width * 4;
            dst += (size_t)buf.stride * 4;
        }
    }
    ANativeWindow_unlockAndPost(sc->direct_window);
}

static pthread_mutex_t g_fallback_lock = PTHREAD_MUTEX_INITIALIZER;

static ttvk_surface *surface_of(VkSurfaceKHR s)
{
    ttvk_surface *surf = (ttvk_surface *)(uintptr_t)s;
    return surf && surf->magic == SURFACE_MAGIC ? surf : NULL;
}

static ttvk_swapchain *swapchain_of(VkSwapchainKHR s)
{
    ttvk_swapchain *sc = (ttvk_swapchain *)(uintptr_t)s;
    return sc && sc->magic == SWAPCHAIN_MAGIC ? sc : NULL;
}

/* ================================================================== surfaces */

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_CreateWaylandSurfaceKHR(VkInstance instance,
    const VkWaylandSurfaceCreateInfoKHR *ci, const VkAllocationCallbacks *alloc, VkSurfaceKHR *out)
{
    (void)instance; (void)alloc;
    ttvk_surface *s = calloc(1, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->magic = SURFACE_MAGIC;
    s->display = ci->display;
    s->surface = ci->surface;
    *out = (VkSurfaceKHR)(uintptr_t)s;
    TTVK_DBG("surface created on wl_surface %p", (void *)ci->surface);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
    const VkAllocationCallbacks *alloc)
{
    (void)instance; (void)alloc;
    ttvk_surface *s = surface_of(surface);
    if (!s) return;
    s->magic = 0;
    free(s);
}

static bool family_can_present(ttvk_pdev *pd, uint32_t family)
{
    if (family >= pd->queue_family_count) return true;
    return (pd->qf[family].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) != 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice h, uint32_t family,
    VkSurfaceKHR surface, VkBool32 *supported)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    (void)surface;
    *supported = pd ? family_can_present(pd, family) : VK_TRUE;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL ttvk_GetPhysicalDeviceWaylandPresentationSupportKHR(VkPhysicalDevice h,
    uint32_t family, struct wl_display *display)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    (void)display;
    return pd ? family_can_present(pd, family) : VK_TRUE;
}

static bool format_ok(ttvk_pdev *pd, VkFormat f)
{
    VkFormatProperties p;
    pd->inst->GetPhysicalDeviceFormatProperties(pd->handle, f, &p);
    return (p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) &&
           (p.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT);
}

static bool format_storage(ttvk_pdev *pd, VkFormat f)
{
    VkFormatProperties p;
    pd->inst->GetPhysicalDeviceFormatProperties(pd->handle, f, &p);
    return (p.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
}

static const VkFormat wsi_formats[] = {
    VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB,
};

static void fill_caps(ttvk_pdev *pd, VkSurfaceCapabilitiesKHR *c)
{
    memset(c, 0, sizeof(*c));
    c->minImageCount = 2;
    c->maxImageCount = MAX_IMAGES;
    c->currentExtent.width = 0xFFFFFFFFu;
    c->currentExtent.height = 0xFFFFFFFFu;
    c->minImageExtent.width = 1;
    c->minImageExtent.height = 1;
    c->maxImageExtent.width = pd ? pd->props.limits.maxImageDimension2D : 16384;
    c->maxImageExtent.height = c->maxImageExtent.width;
    c->maxImageArrayLayers = 1;
    c->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    c->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR |
                                 VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    c->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    if (pd) {
        bool storage = true;
        for (size_t i = 0; i < TTVK_ARRAY_SIZE(wsi_formats); i++)
            if (format_ok(pd, wsi_formats[i]) && !format_storage(pd, wsi_formats[i]) &&
                wsi_formats[i] != VK_FORMAT_B8G8R8A8_SRGB && wsi_formats[i] != VK_FORMAT_R8G8B8A8_SRGB)
                storage = false;
        if (storage) c->supportedUsageFlags |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice h,
    VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *caps)
{
    (void)surface;
    fill_caps(ttvk_pdev_get(h), caps);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice h,
    const VkPhysicalDeviceSurfaceInfo2KHR *info, VkSurfaceCapabilities2KHR *caps)
{
    (void)info;
    fill_caps(ttvk_pdev_get(h), &caps->surfaceCapabilities);
    for (VkBaseOutStructure *s = caps->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_SURFACE_PROTECTED_CAPABILITIES_KHR)
            ((VkSurfaceProtectedCapabilitiesKHR *)s)->supportsProtected = VK_FALSE;
    }
    return VK_SUCCESS;
}

static uint32_t list_formats(ttvk_pdev *pd, VkSurfaceFormatKHR *out)
{
    uint32_t n = 0;
    for (size_t i = 0; i < TTVK_ARRAY_SIZE(wsi_formats); i++) {
        if (pd && !format_ok(pd, wsi_formats[i])) continue;
        out[n].format = wsi_formats[i];
        out[n].colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        n++;
    }
    return n;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice h,
    VkSurfaceKHR surface, uint32_t *count, VkSurfaceFormatKHR *formats)
{
    (void)surface;
    VkSurfaceFormatKHR all[8];
    uint32_t n = list_formats(ttvk_pdev_get(h), all);
    if (!formats) { *count = n; return VK_SUCCESS; }
    uint32_t c = *count < n ? *count : n;
    memcpy(formats, all, c * sizeof(*formats));
    *count = c;
    return c < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice h,
    const VkPhysicalDeviceSurfaceInfo2KHR *info, uint32_t *count, VkSurfaceFormat2KHR *formats)
{
    (void)info;
    VkSurfaceFormatKHR all[8];
    uint32_t n = list_formats(ttvk_pdev_get(h), all);
    if (!formats) { *count = n; return VK_SUCCESS; }
    uint32_t c = *count < n ? *count : n;
    for (uint32_t i = 0; i < c; i++) formats[i].surfaceFormat = all[i];
    *count = c;
    return c < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice h,
    VkSurfaceKHR surface, uint32_t *count, VkPresentModeKHR *modes)
{
    (void)h; (void)surface;
    static const VkPresentModeKHR all[] = { VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR };
    uint32_t n = TTVK_ARRAY_SIZE(all);
    if (!modes) { *count = n; return VK_SUCCESS; }
    uint32_t c = *count < n ? *count : n;
    memcpy(modes, all, c * sizeof(*modes));
    *count = c;
    return c < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice h,
    VkSurfaceKHR surface, uint32_t *count, VkRect2D *rects)
{
    (void)h; (void)surface;
    if (!rects) { *count = 1; return VK_SUCCESS; }
    if (*count < 1) return VK_INCOMPLETE;
    rects[0].offset.x = rects[0].offset.y = 0;
    rects[0].extent.width = rects[0].extent.height = 16384;
    *count = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetDeviceGroupPresentCapabilitiesKHR(VkDevice device,
    VkDeviceGroupPresentCapabilitiesKHR *caps)
{
    (void)device;
    memset(caps->presentMask, 0, sizeof(caps->presentMask));
    caps->presentMask[0] = 1;
    caps->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetDeviceGroupSurfacePresentModesKHR(VkDevice device,
    VkSurfaceKHR surface, VkDeviceGroupPresentModeFlagsKHR *modes)
{
    (void)device; (void)surface;
    *modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

/* ================================================================== Wayland helpers */

static int make_memfd(size_t size)
{
#ifdef __NR_memfd_create
    int fd = (int)syscall(__NR_memfd_create, "ttvk-picture", 1u /* MFD_CLOEXEC */);
#else
    int fd = -1;
#endif
    if (fd < 0) {
        char path[] = "/tmp/ttvk-XXXXXX";
        const char *dir = getenv("XDG_RUNTIME_DIR");
        char p2[512];
        if (dir) {
            snprintf(p2, sizeof(p2), "%s/ttvk-XXXXXX", dir);
            fd = mkstemp(p2);
            if (fd >= 0) unlink(p2);
        }
        if (fd < 0) { fd = mkstemp(path); if (fd >= 0) unlink(path); }
    }
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
    return fd;
}

static void registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
    ttvk_swapchain *sc = data;
    (void)version;
    if (!strcmp(iface, "wl_shm") && !sc->shm)
        sc->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name) { (void)data; (void)reg; (void)name; }
static const struct wl_registry_listener registry_listener = { registry_global, registry_remove };

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    wl_buf *b = data;
    (void)buffer;
    b->busy = false;
}
static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    ttvk_swapchain *sc = data;
    (void)time;
    wl_callback_destroy(cb);
    if (sc->frame_cb == cb) sc->frame_cb = NULL;
}
static const struct wl_callback_listener frame_listener = { frame_done };

/* reads events for our queue for up to timeout_ms; returns <0 when the connection broke */
static int wl_wait(ttvk_swapchain *sc, int timeout_ms)
{
    struct wl_display *d = sc->surf->display;
    if (wl_display_prepare_read_queue(d, sc->queue) != 0)
        return wl_display_dispatch_queue_pending(d, sc->queue);
    while (wl_display_flush(d) < 0 && errno == EAGAIN) {
        struct pollfd pw = { wl_display_get_fd(d), POLLOUT, 0 };
        if (poll(&pw, 1, timeout_ms) <= 0) break;
    }
    struct pollfd p = { wl_display_get_fd(d), POLLIN, 0 };
    int r = poll(&p, 1, timeout_ms);
    if (r <= 0) {
        wl_display_cancel_read(d);
        return r < 0 && errno != EINTR ? -1 : 0;
    }
    if (wl_display_read_events(d) < 0) return -1;
    return wl_display_dispatch_queue_pending(d, sc->queue);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static bool wl_setup(ttvk_swapchain *sc, bool opaque)
{
    struct wl_display *d = sc->surf->display;
    sc->queue = wl_display_create_queue(d);
    if (!sc->queue) return false;
    sc->display_wrapper = wl_proxy_create_wrapper(d);
    sc->surface_wrapper = wl_proxy_create_wrapper(sc->surf->surface);
    if (!sc->display_wrapper || !sc->surface_wrapper) return false;
    wl_proxy_set_queue((struct wl_proxy *)sc->display_wrapper, sc->queue);
    wl_proxy_set_queue((struct wl_proxy *)sc->surface_wrapper, sc->queue);
    sc->registry = wl_display_get_registry(sc->display_wrapper);
    if (!sc->registry) return false;
    wl_registry_add_listener(sc->registry, &registry_listener, sc);
    if (wl_display_roundtrip_queue(d, sc->queue) < 0 || !sc->shm) {
        TTVK_ERR("TT Display offers no shared-memory pictures");
        return false;
    }
    sc->shm_format = opaque ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888;
    return true;
}

static wl_buf *wl_new_buffer(ttvk_swapchain *sc)
{
    if (sc->nbufs >= MAX_WL_BUFFERS) return NULL;
    wl_buf *b = &sc->bufs[sc->nbufs];
    int stride = (int)sc->extent.width * 4;
    size_t size = (size_t)stride * sc->extent.height;
    int fd = make_memfd(size);
    if (fd < 0) return NULL;
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    struct wl_shm_pool *pool = wl_shm_create_pool(sc->shm, fd, (int32_t)size);
    close(fd);
    if (!pool) { munmap(data, size); return NULL; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)sc->extent.width, (int32_t)sc->extent.height,
                                          stride, sc->shm_format);
    wl_shm_pool_destroy(pool);
    if (!b->buffer) { munmap(data, size); return NULL; }
    wl_buffer_add_listener(b->buffer, &buffer_listener, b);
    b->data = data;
    b->size = size;
    b->busy = false;
    sc->nbufs++;
    return b;
}

static wl_buf *wl_free_buffer(ttvk_swapchain *sc)
{
    uint64_t start = now_ms();
    wl_display_dispatch_queue_pending(sc->surf->display, sc->queue);
    for (;;) {
        for (int i = 0; i < sc->nbufs; i++)
            if (!sc->bufs[i].busy) return &sc->bufs[i];
        if (sc->nbufs < 2) return wl_new_buffer(sc);
        uint64_t waited = now_ms() - start;
        if (waited > 8 && sc->nbufs < MAX_WL_BUFFERS) return wl_new_buffer(sc);
        if (waited > 500) return NULL;
        if (wl_wait(sc, 10) < 0) return NULL;
    }
}

static void wl_teardown(ttvk_swapchain *sc)
{
    if (sc->frame_cb) { wl_callback_destroy(sc->frame_cb); sc->frame_cb = NULL; }
    for (int i = 0; i < sc->nbufs; i++) {
        if (sc->bufs[i].buffer) wl_buffer_destroy(sc->bufs[i].buffer);
        if (sc->bufs[i].data) munmap(sc->bufs[i].data, sc->bufs[i].size);
    }
    sc->nbufs = 0;
    if (sc->shm) wl_shm_destroy(sc->shm);
    if (sc->registry) wl_registry_destroy(sc->registry);
    if (sc->surface_wrapper) wl_proxy_wrapper_destroy(sc->surface_wrapper);
    if (sc->display_wrapper) wl_proxy_wrapper_destroy(sc->display_wrapper);
    if (sc->surf && sc->surf->display) wl_display_flush(sc->surf->display);
    if (sc->queue) wl_event_queue_destroy(sc->queue);
    sc->shm = NULL;
    sc->registry = NULL;
    sc->surface_wrapper = NULL;
    sc->display_wrapper = NULL;
    sc->queue = NULL;
}

/* ================================================================== swapchains */

static void destroy_images(ttvk_swapchain *sc)
{
    ttvk_device *dev = sc->dev;
    VkDevice d = dev->handle;
    for (uint32_t i = 0; i < sc->count; i++) {
        sc_image *im = &sc->img[i];
        if (im->fence) dev->DestroyFence(d, im->fence, NULL);
        if (im->readback_ptr) dev->UnmapMemory(d, im->readback_memory);
        if (im->readback) dev->DestroyBuffer(d, im->readback, NULL);
        if (im->readback_memory) dev->FreeMemory(d, im->readback_memory, NULL);
        if (im->image) dev->DestroyImage(d, im->image, NULL);
        if (im->memory) dev->FreeMemory(d, im->memory, NULL);
    }
    if (sc->pool) dev->DestroyCommandPool(d, sc->pool, NULL);
    sc->pool = VK_NULL_HANDLE;
}

static VkResult create_images(ttvk_swapchain *sc, const VkSwapchainCreateInfoKHR *ci)
{
    ttvk_device *dev = sc->dev;
    ttvk_pdev *pd = dev->pd;
    VkDevice d = dev->handle;
    VkResult r;
    VkDeviceSize row = (VkDeviceSize)sc->extent.width * 4;
    VkDeviceSize size = row * sc->extent.height;

    for (uint32_t i = 0; i < sc->count; i++) {
        sc_image *im = &sc->img[i];
        VkImageCreateInfo ic = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = ci->imageFormat;
        ic.extent.width = sc->extent.width;
        ic.extent.height = sc->extent.height;
        ic.extent.depth = 1;
        ic.mipLevels = 1;
        ic.arrayLayers = ci->imageArrayLayers ? ci->imageArrayLayers : 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.tiling = VK_IMAGE_TILING_OPTIMAL;
        ic.usage = ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ic.sharingMode = ci->imageSharingMode;
        ic.queueFamilyIndexCount = ci->queueFamilyIndexCount;
        ic.pQueueFamilyIndices = ci->pQueueFamilyIndices;
        ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if ((r = dev->CreateImage(d, &ic, NULL, &im->image)) != VK_SUCCESS) return r;
        VkMemoryRequirements req;
        dev->GetImageMemoryRequirements(d, im->image, &req);
        VkMemoryDedicatedAllocateInfo ded = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
        ded.image = im->image;
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded };
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = ttvk_find_memory_type(pd, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (ai.memoryTypeIndex == UINT32_MAX) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        if ((r = dev->AllocateMemory(d, &ai, NULL, &im->memory)) != VK_SUCCESS) return r;
        if ((r = dev->BindImageMemory(d, im->image, im->memory, 0)) != VK_SUCCESS) return r;

        VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bc.size = size;
        bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bc.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if ((r = dev->CreateBuffer(d, &bc, NULL, &im->readback)) != VK_SUCCESS) return r;
        dev->GetBufferMemoryRequirements(d, im->readback, &req);
        ai.pNext = NULL;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = ttvk_find_memory_type(pd, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
        if (ai.memoryTypeIndex == UINT32_MAX)
            ai.memoryTypeIndex = ttvk_find_memory_type(pd, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
        if (ai.memoryTypeIndex == UINT32_MAX) return VK_ERROR_OUT_OF_HOST_MEMORY;
        sc->coherent = (pd->mem.memoryTypes[ai.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        if ((r = dev->AllocateMemory(d, &ai, NULL, &im->readback_memory)) != VK_SUCCESS) return r;
        if ((r = dev->BindBufferMemory(d, im->readback, im->readback_memory, 0)) != VK_SUCCESS) return r;
        if ((r = dev->MapMemory(d, im->readback_memory, 0, VK_WHOLE_SIZE, 0, &im->readback_ptr)) != VK_SUCCESS) return r;

        VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if ((r = dev->CreateFence(d, &fc, NULL, &im->fence)) != VK_SUCCESS) return r;
    }
    sc->atom = pd->props.limits.nonCoherentAtomSize;
    return VK_SUCCESS;
}

/* records the "copy the picture to CPU memory" commands for one queue family */
static VkResult record_copies(ttvk_swapchain *sc, uint32_t family)
{
    ttvk_device *dev = sc->dev;
    VkDevice d = dev->handle;
    VkResult r;
    if (sc->pool && sc->pool_family == family && sc->recorded) return VK_SUCCESS;
    if (sc->pool) { dev->DestroyCommandPool(d, sc->pool, NULL); sc->pool = VK_NULL_HANDLE; }
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pc.queueFamilyIndex = family;
    if ((r = dev->CreateCommandPool(d, &pc, NULL, &sc->pool)) != VK_SUCCESS) return r;
    sc->pool_family = family;
    VkImageLayout present = dev->en_swapchain ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_GENERAL;
    for (uint32_t i = 0; i < sc->count; i++) {
        sc_image *im = &sc->img[i];
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = sc->pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if ((r = dev->AllocateCommandBuffers(d, &ai, &im->cmd)) != VK_SUCCESS) return r;
        /* command buffers made here are the driver's own: give them the driver's dispatch */
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        dev->BeginCommandBuffer(im->cmd, &bi);
        VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = present;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im->image;
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        dev->CmdPipelineBarrier(im->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                0, NULL, 0, NULL, 1, &b);
        VkBufferImageCopy copy = { 0 };
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent.width = sc->extent.width;
        copy.imageExtent.height = sc->extent.height;
        copy.imageExtent.depth = 1;
        dev->CmdCopyImageToBuffer(im->cmd, im->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im->readback, 1, &copy);
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = present;
        VkBufferMemoryBarrier bb = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = im->readback;
        bb.size = VK_WHOLE_SIZE;
        dev->CmdPipelineBarrier(im->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                                0, NULL, 1, &bb, 1, &b);
        if ((r = dev->EndCommandBuffer(im->cmd)) != VK_SUCCESS) return r;
    }
    sc->recorded = true;
    return VK_SUCCESS;
}

static void free_swapchain(ttvk_swapchain *sc)
{
    if (!sc) return;
    direct_present_stop(sc);
    if (sc->dev) destroy_images(sc);
    wl_teardown(sc);
    pthread_mutex_destroy(&sc->lock);
    sc->magic = 0;
    free(sc);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *ci,
    const VkAllocationCallbacks *alloc, VkSwapchainKHR *out)
{
    (void)alloc;
    ttvk_device *dev = ttvk_device_get(device);
    ttvk_surface *surf = surface_of(ci->surface);
    if (!dev || !surf) return VK_ERROR_SURFACE_LOST_KHR;
    ttvk_swapchain *sc = calloc(1, sizeof(*sc));
    if (!sc) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sc->magic = SWAPCHAIN_MAGIC;
    sc->dev = dev;
    sc->surf = surf;
    sc->extent = ci->imageExtent;
    if (!sc->extent.width) sc->extent.width = 1;
    if (!sc->extent.height) sc->extent.height = 1;
    sc->format = ci->imageFormat;
    sc->mode = ci->presentMode;
    sc->swap_rb = ci->imageFormat == VK_FORMAT_R8G8B8A8_UNORM || ci->imageFormat == VK_FORMAT_R8G8B8A8_SRGB;
    sc->count = ci->minImageCount < 2 ? 2 : ci->minImageCount;
    if (sc->count > MAX_IMAGES) sc->count = MAX_IMAGES;
    pthread_mutex_init(&sc->lock, NULL);

    bool opaque = ci->compositeAlpha != VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    VkResult r = VK_ERROR_SURFACE_LOST_KHR;
    if (!wl_setup(sc, opaque)) goto fail;
    if ((r = create_images(sc, ci)) != VK_SUCCESS) goto fail;
    direct_present_start(sc);
    *out = (VkSwapchainKHR)(uintptr_t)sc;
    TTVK_INFO("swapchain %ux%u, %u pictures, format %d, mode %d", sc->extent.width, sc->extent.height,
              sc->count, ci->imageFormat, ci->presentMode);
    return VK_SUCCESS;
fail:
    TTVK_ERR("could not make a swapchain (%d)", r);
    free_swapchain(sc);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
    const VkAllocationCallbacks *alloc)
{
    (void)device; (void)alloc;
    free_swapchain(swapchain_of(swapchain));
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain,
    uint32_t *count, VkImage *images)
{
    (void)device;
    ttvk_swapchain *sc = swapchain_of(swapchain);
    if (!sc) return VK_ERROR_SURFACE_LOST_KHR;
    if (!images) { *count = sc->count; return VK_SUCCESS; }
    uint32_t c = *count < sc->count ? *count : sc->count;
    for (uint32_t i = 0; i < c; i++) images[i] = sc->img[i].image;
    *count = c;
    return c < sc->count ? VK_INCOMPLETE : VK_SUCCESS;
}

/* signals the semaphore and fence of an acquire: the picture is ready at once */
static void signal_ready(ttvk_device *dev, VkSemaphore sem, VkFence fence)
{
    bool sem_done = !sem, fence_done = !fence;
    if (sem && dev->en_sem_fd && dev->ImportSemaphoreFdKHR) {
        VkImportSemaphoreFdInfoKHR in = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR };
        in.semaphore = sem;
        in.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        in.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        in.fd = -1;
        sem_done = dev->ImportSemaphoreFdKHR(dev->handle, &in) == VK_SUCCESS;
        if (!sem_done) TTVK_ONCE("semaphore signal by sync fd failed, using the queue instead");
    }
    if (fence && dev->en_fence_fd && dev->ImportFenceFdKHR) {
        VkImportFenceFdInfoKHR in = { VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR };
        in.fence = fence;
        in.flags = VK_FENCE_IMPORT_TEMPORARY_BIT;
        in.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
        in.fd = -1;
        fence_done = dev->ImportFenceFdKHR(dev->handle, &in) == VK_SUCCESS;
    }
    if (sem_done && fence_done) return;
    if (!dev->any_queue) return;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    if (!sem_done) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &sem; }
    pthread_mutex_lock(&g_fallback_lock);
    dev->QueueSubmit(dev->any_queue, 1, &si, fence_done ? VK_NULL_HANDLE : fence);
    pthread_mutex_unlock(&g_fallback_lock);
}

static VkResult acquire(ttvk_device *dev, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore sem,
                        VkFence fence, uint32_t *index)
{
    ttvk_swapchain *sc = swapchain_of(swapchain);
    if (!sc) return VK_ERROR_SURFACE_LOST_KHR;
    pthread_mutex_lock(&sc->lock);
    uint32_t found = UINT32_MAX;
    for (uint32_t k = 0; k < sc->count; k++) {
        uint32_t i = (sc->next + k) % sc->count;
        if (!sc->img[i].acquired) { found = i; break; }
    }
    if (found != UINT32_MAX) {
        sc->img[found].acquired = true;
        sc->next = (found + 1) % sc->count;
    }
    pthread_mutex_unlock(&sc->lock);
    if (found == UINT32_MAX) return timeout ? VK_TIMEOUT : VK_NOT_READY;
    signal_ready(dev ? dev : sc->dev, sem, fence);
    *index = found;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
    uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t *index)
{
    return acquire(ttvk_device_get(device), swapchain, timeout, sem, fence, index);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_AcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR *info,
    uint32_t *index)
{
    return acquire(ttvk_device_get(device), info->swapchain, info->timeout, info->semaphore, info->fence, index);
}

static void copy_picture(ttvk_swapchain *sc, const uint8_t *src, uint8_t *dst)
{
    size_t row = (size_t)sc->extent.width * 4;
    size_t total = row * sc->extent.height;
    if (!sc->swap_rb) {
        memcpy(dst, src, total);
        return;
    }
    const uint32_t *s = (const uint32_t *)src;
    uint32_t *d = (uint32_t *)dst;
    size_t n = total / 4;
    for (size_t i = 0; i < n; i++) {
        uint32_t p = s[i];
        d[i] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
    }
}

static VkResult present_one(ttvk_swapchain *sc, VkQueue queue, uint32_t family, uint32_t index,
                            uint32_t nwait, const VkSemaphore *waits)
{
    ttvk_device *dev = sc->dev;
    VkResult r;
    if (index >= sc->count) return VK_ERROR_OUT_OF_DATE_KHR;
    pthread_mutex_lock(&sc->lock);
    sc_image *im = &sc->img[index];
    if ((r = record_copies(sc, family)) != VK_SUCCESS) goto out;

    VkPipelineStageFlags stages[16];
    for (uint32_t i = 0; i < nwait && i < 16; i++) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = nwait > 16 ? 16 : nwait;
    si.pWaitSemaphores = waits;
    si.pWaitDstStageMask = stages;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &im->cmd;
    if ((r = dev->QueueSubmit(queue, 1, &si, im->fence)) != VK_SUCCESS) goto out;
    r = dev->WaitForFences(dev->handle, 1, &im->fence, VK_TRUE, 3000000000ull);
    dev->ResetFences(dev->handle, 1, &im->fence);
    if (r != VK_SUCCESS) {
        TTVK_ERR("the GPU did not finish a picture (%d)", r);
        r = r == VK_TIMEOUT ? VK_ERROR_DEVICE_LOST : r;
        goto out;
    }
    if (!sc->coherent) {
        VkMappedMemoryRange mr = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
        mr.memory = im->readback_memory;
        mr.size = VK_WHOLE_SIZE;
        dev->InvalidateMappedMemoryRanges(dev->handle, 1, &mr);
    }
    im->acquired = false;

    /* the picture is valid now: show it on the real screen right away, independent of
     * whatever TT Display's own (wl_shm, below) path does with it */
    direct_present_show(sc, im->readback_ptr);

    /* FIFO: wait (a little) until TT Display drew the previous picture */
    if (sc->mode == VK_PRESENT_MODE_FIFO_KHR || sc->mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR) {
        uint64_t start = now_ms();
        wl_display_dispatch_queue_pending(sc->surf->display, sc->queue);
        while (sc->frame_cb && now_ms() - start < 34)
            if (wl_wait(sc, 34) < 0) break;
        if (sc->frame_cb) { wl_callback_destroy(sc->frame_cb); sc->frame_cb = NULL; }
    }

    wl_buf *b = wl_free_buffer(sc);
    if (!b) {
        TTVK_ONCE("TT Display did not take pictures back in time; a picture was skipped");
        r = VK_SUCCESS;
        goto out;
    }
    copy_picture(sc, im->readback_ptr, b->data);
    wl_surface_attach(sc->surface_wrapper, b->buffer, 0, 0);
    if (wl_proxy_get_version((struct wl_proxy *)sc->surface_wrapper) >= 4)
        wl_surface_damage_buffer(sc->surface_wrapper, 0, 0, (int32_t)sc->extent.width, (int32_t)sc->extent.height);
    else
        wl_surface_damage(sc->surface_wrapper, 0, 0, (int32_t)sc->extent.width, (int32_t)sc->extent.height);
    if (sc->mode == VK_PRESENT_MODE_FIFO_KHR || sc->mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR) {
        sc->frame_cb = wl_surface_frame(sc->surface_wrapper);
        if (sc->frame_cb) wl_callback_add_listener(sc->frame_cb, &frame_listener, sc);
    }
    wl_surface_commit(sc->surface_wrapper);
    b->busy = true;
    wl_display_flush(sc->surf->display);
    if (++sc->presents == 1) TTVK_INFO("first picture shown");
    r = VK_SUCCESS;
out:
    pthread_mutex_unlock(&sc->lock);
    return r;
}

VkResult ttvk_queue_present(VkQueue queue, const VkPresentInfoKHR *info)
{
    ttvk_queue *q = ttvk_queue_get(queue);
    uint32_t family = q ? q->family : 0;
    VkResult final = VK_SUCCESS;
    for (uint32_t i = 0; i < info->swapchainCount; i++) {
        ttvk_swapchain *sc = swapchain_of(info->pSwapchains[i]);
        VkResult r = sc ? present_one(sc, queue, family, info->pImageIndices[i],
                                      i == 0 ? info->waitSemaphoreCount : 0, info->pWaitSemaphores)
                        : VK_ERROR_SURFACE_LOST_KHR;
        if (info->pResults) info->pResults[i] = r;
        if (r < 0 && final >= 0) final = r;
    }
    return final;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info)
{
    return ttvk_queue_present(queue, info);
}

/* ================================================================== lookup */

PFN_vkVoidFunction ttvk_wsi_proc(const char *name)
{
    static const struct { const char *n; PFN_vkVoidFunction f; } t[] = {
#define P(n) { "vk" #n, (PFN_vkVoidFunction)ttvk_##n }
        P(CreateWaylandSurfaceKHR), P(DestroySurfaceKHR), P(GetPhysicalDeviceSurfaceSupportKHR),
        P(GetPhysicalDeviceWaylandPresentationSupportKHR), P(GetPhysicalDeviceSurfaceCapabilitiesKHR),
        P(GetPhysicalDeviceSurfaceCapabilities2KHR), P(GetPhysicalDeviceSurfaceFormatsKHR),
        P(GetPhysicalDeviceSurfaceFormats2KHR), P(GetPhysicalDeviceSurfacePresentModesKHR),
        P(GetPhysicalDevicePresentRectanglesKHR), P(GetDeviceGroupPresentCapabilitiesKHR),
        P(GetDeviceGroupSurfacePresentModesKHR), P(CreateSwapchainKHR), P(DestroySwapchainKHR),
        P(GetSwapchainImagesKHR), P(AcquireNextImageKHR), P(AcquireNextImage2KHR), P(QueuePresentKHR),
#undef P
    };
    for (size_t i = 0; i < TTVK_ARRAY_SIZE(t); i++)
        if (!strcmp(t[i].n, name)) return t[i].f;
    return NULL;
}

/* exported for Wine versions that look these up with dlsym() */
#define EXPORT_ALIAS(ret, name, params, args) \
    TTVK_EXPORT VKAPI_ATTR ret VKAPI_CALL vk##name params { return ttvk_##name args; }
EXPORT_ALIAS(VkResult, CreateWaylandSurfaceKHR, (VkInstance a, const VkWaylandSurfaceCreateInfoKHR *b, const VkAllocationCallbacks *c, VkSurfaceKHR *d), (a, b, c, d))
TTVK_EXPORT VKAPI_ATTR void VKAPI_CALL vkDestroySurfaceKHR(VkInstance a, VkSurfaceKHR b, const VkAllocationCallbacks *c) { ttvk_DestroySurfaceKHR(a, b, c); }
EXPORT_ALIAS(VkResult, GetPhysicalDeviceSurfaceSupportKHR, (VkPhysicalDevice a, uint32_t b, VkSurfaceKHR c, VkBool32 *d), (a, b, c, d))
EXPORT_ALIAS(VkBool32, GetPhysicalDeviceWaylandPresentationSupportKHR, (VkPhysicalDevice a, uint32_t b, struct wl_display *c), (a, b, c))
EXPORT_ALIAS(VkResult, GetPhysicalDeviceSurfaceCapabilitiesKHR, (VkPhysicalDevice a, VkSurfaceKHR b, VkSurfaceCapabilitiesKHR *c), (a, b, c))
EXPORT_ALIAS(VkResult, GetPhysicalDeviceSurfaceCapabilities2KHR, (VkPhysicalDevice a, const VkPhysicalDeviceSurfaceInfo2KHR *b, VkSurfaceCapabilities2KHR *c), (a, b, c))
EXPORT_ALIAS(VkResult, GetPhysicalDeviceSurfaceFormatsKHR, (VkPhysicalDevice a, VkSurfaceKHR b, uint32_t *c, VkSurfaceFormatKHR *d), (a, b, c, d))
EXPORT_ALIAS(VkResult, GetPhysicalDeviceSurfaceFormats2KHR, (VkPhysicalDevice a, const VkPhysicalDeviceSurfaceInfo2KHR *b, uint32_t *c, VkSurfaceFormat2KHR *d), (a, b, c, d))
EXPORT_ALIAS(VkResult, GetPhysicalDeviceSurfacePresentModesKHR, (VkPhysicalDevice a, VkSurfaceKHR b, uint32_t *c, VkPresentModeKHR *d), (a, b, c, d))
EXPORT_ALIAS(VkResult, GetPhysicalDevicePresentRectanglesKHR, (VkPhysicalDevice a, VkSurfaceKHR b, uint32_t *c, VkRect2D *d), (a, b, c, d))
EXPORT_ALIAS(VkResult, GetDeviceGroupSurfacePresentModesKHR, (VkDevice a, VkSurfaceKHR b, VkDeviceGroupPresentModeFlagsKHR *c), (a, b, c))
EXPORT_ALIAS(VkResult, CreateSwapchainKHR, (VkDevice a, const VkSwapchainCreateInfoKHR *b, const VkAllocationCallbacks *c, VkSwapchainKHR *d), (a, b, c, d))
TTVK_EXPORT VKAPI_ATTR void VKAPI_CALL vkDestroySwapchainKHR(VkDevice a, VkSwapchainKHR b, const VkAllocationCallbacks *c) { ttvk_DestroySwapchainKHR(a, b, c); }
EXPORT_ALIAS(VkResult, GetSwapchainImagesKHR, (VkDevice a, VkSwapchainKHR b, uint32_t *c, VkImage *d), (a, b, c, d))
EXPORT_ALIAS(VkResult, AcquireNextImageKHR, (VkDevice a, VkSwapchainKHR b, uint64_t c, VkSemaphore d, VkFence e, uint32_t *f), (a, b, c, d, e, f))
EXPORT_ALIAS(VkResult, QueuePresentKHR, (VkQueue a, const VkPresentInfoKHR *b), (a, b))
