/*
 * TT Vulkan - entry points, instance and device handling, feature reporting.
 * Copyright (c) 2026 Top Tutorials. MIT License.
 */
#define _GNU_SOURCE
#include "ttvk.h"

#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#endif

/* ================================================================== logging */

static int g_log_level = -1;
static bool g_any_tf_faked;

int ttvk_env_int(const char *name, int def)
{
    const char *v = getenv(name);
    if (!v || !*v) return def;
    return atoi(v);
}

void ttvk_log(int level, const char *fmt, ...)
{
    if (g_log_level < 0) g_log_level = ttvk_env_int("TTVK_LOG", 1);
    if (level > g_log_level) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "TT Vulkan: %s\n", buf);
#ifdef __ANDROID__
    __android_log_write(level == 0 ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO, "TTVulkan", buf);
#endif
}

/* ================================================================== handle map */

static size_t map_slot(uint64_t key, size_t cap)
{
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdULL;
    key ^= key >> 33;
    return (size_t)key & (cap - 1);
}

static void map_grow(ttvk_map *m)
{
    size_t ncap = m->cap ? m->cap * 2 : 64;
    uint64_t *nk = calloc(ncap, sizeof(*nk));
    void **nv = calloc(ncap, sizeof(*nv));
    if (!nk || !nv) { free(nk); free(nv); return; }
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->keys[i]) continue;
        size_t s = map_slot(m->keys[i], ncap);
        while (nk[s]) s = (s + 1) & (ncap - 1);
        nk[s] = m->keys[i];
        nv[s] = m->vals[i];
    }
    free(m->keys);
    free(m->vals);
    m->keys = nk;
    m->vals = nv;
    m->cap = ncap;
}

void ttvk_map_put(ttvk_map *m, uint64_t key, void *val)
{
    if (!key) return;
    pthread_mutex_lock(&m->lock);
    if ((m->count + 1) * 4 >= m->cap * 3) map_grow(m);
    if (m->cap) {
        size_t s = map_slot(key, m->cap);
        while (m->keys[s] && m->keys[s] != key) s = (s + 1) & (m->cap - 1);
        if (!m->keys[s]) m->count++;
        m->keys[s] = key;
        m->vals[s] = val;
    }
    pthread_mutex_unlock(&m->lock);
}

void *ttvk_map_get(ttvk_map *m, uint64_t key)
{
    void *v = NULL;
    if (!key) return NULL;
    pthread_mutex_lock(&m->lock);
    if (m->cap) {
        size_t s = map_slot(key, m->cap);
        while (m->keys[s]) {
            if (m->keys[s] == key) { v = m->vals[s]; break; }
            s = (s + 1) & (m->cap - 1);
        }
    }
    pthread_mutex_unlock(&m->lock);
    return v;
}

void *ttvk_map_take(ttvk_map *m, uint64_t key)
{
    void *v = NULL;
    if (!key) return NULL;
    pthread_mutex_lock(&m->lock);
    if (m->cap) {
        size_t s = map_slot(key, m->cap);
        while (m->keys[s] && m->keys[s] != key) s = (s + 1) & (m->cap - 1);
        if (m->keys[s] == key) {
            v = m->vals[s];
            m->keys[s] = 0;
            m->vals[s] = NULL;
            m->count--;
            /* re-insert the rest of the cluster (linear probing delete) */
            size_t j = (s + 1) & (m->cap - 1);
            while (m->keys[j]) {
                uint64_t k = m->keys[j];
                void *val = m->vals[j];
                m->keys[j] = 0;
                m->vals[j] = NULL;
                size_t t = map_slot(k, m->cap);
                while (m->keys[t]) t = (t + 1) & (m->cap - 1);
                m->keys[t] = k;
                m->vals[t] = val;
                j = (j + 1) & (m->cap - 1);
            }
        }
    }
    pthread_mutex_unlock(&m->lock);
    return v;
}

ttvk_map ttvk_instances = TTVK_MAP_INIT, ttvk_pdevs = TTVK_MAP_INIT,
         ttvk_devices = TTVK_MAP_INIT, ttvk_queues = TTVK_MAP_INIT;

ttvk_pdev *ttvk_pdev_get(VkPhysicalDevice pd) { return ttvk_map_get(&ttvk_pdevs, HKEY(pd)); }
ttvk_device *ttvk_device_get(VkDevice d) { return ttvk_map_get(&ttvk_devices, HKEY(d)); }
ttvk_queue *ttvk_queue_get(VkQueue q) { return ttvk_map_get(&ttvk_queues, HKEY(q)); }

const void *ttvk_find_struct(const void *chain, VkStructureType type)
{
    for (const VkBaseInStructure *s = chain; s; s = s->pNext)
        if (s->sType == type) return s;
    return NULL;
}

uint32_t ttvk_find_memory_type(const ttvk_pdev *pd, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid)
{
    for (uint32_t i = 0; i < pd->mem.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = pd->mem.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (f & want) == want && !(f & avoid)) return i;
    }
    for (uint32_t i = 0; i < pd->mem.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = pd->mem.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (f & want) == want) return i;
    }
    return UINT32_MAX;
}

/* ================================================================== the real loader */

static void *g_real;
static PFN_vkGetInstanceProcAddr g_real_gipa;
static pthread_once_t g_real_once = PTHREAD_ONCE_INIT;

static void load_real(void)
{
    const char *path = getenv("TTVK_REAL_LOADER");
    int flags = RTLD_NOW | RTLD_LOCAL;
#ifdef __GLIBC__
    flags |= RTLD_DEEPBIND;     /* keep the real loader from calling back into us */
#endif
    if (!path || !*path) {
#ifdef __ANDROID__
        path = sizeof(void *) == 8 ? "/system/lib64/libvulkan.so" : "/system/lib/libvulkan.so";
#else
        path = "libvulkan.so.1";
#endif
    }
    g_real = dlopen(path, flags);
#ifdef __ANDROID__
    if (!g_real) g_real = dlopen("libvulkan.so", flags);
#endif
    if (!g_real) {
        TTVK_ERR("cannot open the phone's Vulkan loader %s: %s", path, dlerror());
        return;
    }
    g_real_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_real, "vkGetInstanceProcAddr");
    if (!g_real_gipa || (void *)g_real_gipa == (void *)&vkGetInstanceProcAddr) {
        TTVK_ERR("the Vulkan loader %s has no usable vkGetInstanceProcAddr", path);
        g_real_gipa = NULL;
        return;
    }
    TTVK_INFO("started (real Vulkan loader: %s)", path);
}

static bool real_ready(void)
{
    pthread_once(&g_real_once, load_real);
    return g_real_gipa != NULL;
}

/* ================================================================== extension lists */

/* instance extensions about windows: TT Vulkan replaces them all */
static const char *const hidden_instance_exts[] = {
    "VK_KHR_surface", "VK_KHR_wayland_surface", "VK_KHR_xlib_surface", "VK_KHR_xcb_surface",
    "VK_KHR_android_surface", "VK_KHR_win32_surface", "VK_KHR_display", "VK_KHR_get_display_properties2",
    "VK_EXT_direct_mode_display", "VK_EXT_acquire_xlib_display", "VK_EXT_acquire_drm_display",
    "VK_EXT_display_surface_counter", "VK_KHR_get_surface_capabilities2", "VK_EXT_surface_maintenance1",
    "VK_KHR_surface_maintenance1", "VK_KHR_surface_protected_capabilities", "VK_EXT_swapchain_colorspace",
    "VK_EXT_headless_surface", "VK_GOOGLE_surfaceless_query", "VK_EXT_metal_surface",
    "VK_MVK_macos_surface", "VK_MVK_ios_surface", "VK_EXT_directfb_surface", "VK_QNX_screen_surface",
    "VK_NN_vi_surface", "VK_FUCHSIA_imagepipe_surface", "VK_GGP_stream_descriptor_surface",
    "VK_LUNARG_direct_driver_loading",
};

static const VkExtensionProperties added_instance_exts[] = {
    { "VK_KHR_surface", 25 },
    { "VK_KHR_wayland_surface", 6 },
    { "VK_KHR_get_surface_capabilities2", 1 },
};

/* device extensions about presenting that TT Vulkan does not offer */
static const char *const hidden_device_exts[] = {
    "VK_KHR_swapchain", "VK_KHR_swapchain_mutable_format", "VK_EXT_swapchain_maintenance1",
    "VK_KHR_swapchain_maintenance1", "VK_KHR_present_id", "VK_KHR_present_wait", "VK_KHR_present_id2",
    "VK_KHR_present_wait2", "VK_GOOGLE_display_timing", "VK_KHR_incremental_present", "VK_EXT_hdr_metadata",
    "VK_KHR_shared_presentable_image", "VK_KHR_display_swapchain", "VK_EXT_full_screen_exclusive",
    "VK_EXT_image_compression_control_swapchain", "VK_EXT_display_control", "VK_AMD_display_native_hdr",
    "VK_ANDROID_native_buffer", "VK_EXT_present_mode_fifo_latest_ready", "VK_NV_present_barrier",
    "VK_EXT_map_memory_placed", "VK_KHR_map_memory2",
};

static bool name_in(const char *name, const char *const *list, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!strcmp(name, list[i])) return true;
    return false;
}

static bool props_have(const VkExtensionProperties *p, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(p[i].extensionName, name)) return true;
    return false;
}

static VkResult copy_ext_list(const VkExtensionProperties *src, uint32_t n, uint32_t *count, VkExtensionProperties *out)
{
    if (!out) { *count = n; return VK_SUCCESS; }
    uint32_t c = *count < n ? *count : n;
    memcpy(out, src, c * sizeof(*out));
    *count = c;
    return c < n ? VK_INCOMPLETE : VK_SUCCESS;
}

/* ================================================================== instance */

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_EnumerateInstanceExtensionProperties(
    const char *layer, uint32_t *count, VkExtensionProperties *props)
{
    if (!real_ready()) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkEnumerateInstanceExtensionProperties real =
        (PFN_vkEnumerateInstanceExtensionProperties)g_real_gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    if (layer) return real(layer, count, props);

    uint32_t n = 0;
    VkResult r = real(NULL, &n, NULL);
    if (r < 0) return r;
    VkExtensionProperties *all = calloc(n + TTVK_ARRAY_SIZE(added_instance_exts), sizeof(*all));
    if (!all) return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = real(NULL, &n, all);
    if (r < 0) { free(all); return r; }
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!name_in(all[i].extensionName, hidden_instance_exts, TTVK_ARRAY_SIZE(hidden_instance_exts)))
            all[m++] = all[i];
    for (size_t i = 0; i < TTVK_ARRAY_SIZE(added_instance_exts); i++) all[m++] = added_instance_exts[i];
    r = copy_ext_list(all, m, count, props);
    free(all);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_EnumerateInstanceLayerProperties(uint32_t *count, VkLayerProperties *props)
{
    if (!real_ready()) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkEnumerateInstanceLayerProperties real =
        (PFN_vkEnumerateInstanceLayerProperties)g_real_gipa(NULL, "vkEnumerateInstanceLayerProperties");
    return real(count, props);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_EnumerateInstanceVersion(uint32_t *version)
{
    if (!real_ready()) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkEnumerateInstanceVersion real =
        (PFN_vkEnumerateInstanceVersion)g_real_gipa(NULL, "vkEnumerateInstanceVersion");
    if (!real) { *version = VK_API_VERSION_1_0; return VK_SUCCESS; }
    return real(version);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_CreateInstance(const VkInstanceCreateInfo *ci,
    const VkAllocationCallbacks *alloc, VkInstance *out)
{
    if (!real_ready()) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateInstance real = (PFN_vkCreateInstance)g_real_gipa(NULL, "vkCreateInstance");
    PFN_vkEnumerateInstanceExtensionProperties enum_ext =
        (PFN_vkEnumerateInstanceExtensionProperties)g_real_gipa(NULL, "vkEnumerateInstanceExtensionProperties");

    uint32_t n = 0;
    enum_ext(NULL, &n, NULL);
    VkExtensionProperties *have = calloc(n ? n : 1, sizeof(*have));
    if (!have) return VK_ERROR_OUT_OF_HOST_MEMORY;
    enum_ext(NULL, &n, have);

    const char **names = calloc(ci->enabledExtensionCount + 2, sizeof(*names));
    if (!names) { free(have); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    uint32_t m = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char *e = ci->ppEnabledExtensionNames[i];
        if (name_in(e, hidden_instance_exts, TTVK_ARRAY_SIZE(hidden_instance_exts))) continue;
        names[m++] = e;
    }
    /* the real VK_KHR_surface lets the driver accept VK_KHR_swapchain image layouts */
    bool real_surface = props_have(have, n, "VK_KHR_surface");
    if (real_surface) names[m++] = "VK_KHR_surface";

    VkInstanceCreateInfo nci = *ci;
    nci.enabledExtensionCount = m;
    nci.ppEnabledExtensionNames = names;
    VkResult r = real(&nci, alloc, out);
    free(names);
    free(have);
    if (r != VK_SUCCESS) {
        TTVK_ERR("vkCreateInstance failed: %d", r);
        return r;
    }

    ttvk_instance *inst = calloc(1, sizeof(*inst));
    if (!inst) return VK_ERROR_OUT_OF_HOST_MEMORY;
    inst->handle = *out;
    inst->real_surface = real_surface;
    inst->api_version = ci->pApplicationInfo ? ci->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
    inst->gipa = (PFN_vkGetInstanceProcAddr)g_real_gipa(*out, "vkGetInstanceProcAddr");
    if (!inst->gipa) inst->gipa = g_real_gipa;
#define X(fn) inst->fn = (PFN_vk##fn)inst->gipa(*out, "vk" #fn);
    TTVK_INSTANCE_FUNCS(X)
#undef X
    if (!inst->GetPhysicalDeviceFeatures2)
        inst->GetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2)inst->gipa(*out, "vkGetPhysicalDeviceFeatures2KHR");
    if (!inst->GetPhysicalDeviceProperties2)
        inst->GetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)inst->gipa(*out, "vkGetPhysicalDeviceProperties2KHR");
    if (!inst->GetPhysicalDeviceMemoryProperties2)
        inst->GetPhysicalDeviceMemoryProperties2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)inst->gipa(*out, "vkGetPhysicalDeviceMemoryProperties2KHR");
    if (!inst->GetPhysicalDeviceFormatProperties2)
        inst->GetPhysicalDeviceFormatProperties2 = (PFN_vkGetPhysicalDeviceFormatProperties2)inst->gipa(*out, "vkGetPhysicalDeviceFormatProperties2KHR");
    if (!inst->GetPhysicalDeviceImageFormatProperties2)
        inst->GetPhysicalDeviceImageFormatProperties2 = (PFN_vkGetPhysicalDeviceImageFormatProperties2)inst->gipa(*out, "vkGetPhysicalDeviceImageFormatProperties2KHR");
    if (!inst->EnumeratePhysicalDeviceGroups)
        inst->EnumeratePhysicalDeviceGroups = (PFN_vkEnumeratePhysicalDeviceGroups)inst->gipa(*out, "vkEnumeratePhysicalDeviceGroupsKHR");
    ttvk_map_put(&ttvk_instances, HKEY(*out), inst);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc)
{
    ttvk_instance *inst = ttvk_map_take(&ttvk_instances, HKEY(instance));
    if (!inst) return;
    inst->DestroyInstance(instance, alloc);
    /* physical device records stay: their handles may be reused by a later instance
     * and are refreshed when enumerated again */
    free(inst);
}

/* ================================================================== physical devices */

static const char *const fake_feature_names[] = {
    "geometryShader", "tessellationShader", "fillModeNonSolid", "shaderCullDistance", "shaderClipDistance",
    "sampleRateShading", "depthClamp", "depthBiasClamp", "multiViewport", "independentBlend", "dualSrcBlend",
    "imageCubeArray", "shaderStorageImageWriteWithoutFormat", "robustBufferAccess", "occlusionQueryPrecise",
    "fullDrawIndexUint32", "drawIndirectFirstInstance", "multiDrawIndirect", "fragmentStoresAndAtomics",
    "shaderImageGatherExtended", "wideLines", "largePoints", "vertexPipelineStoresAndAtomics",
    "shaderTessellationAndGeometryPointSize",
};

#define FEAT(f) offsetof(VkPhysicalDeviceFeatures, f)
static const size_t fake_feature_offsets[] = {
    FEAT(geometryShader), FEAT(tessellationShader), FEAT(fillModeNonSolid), FEAT(shaderCullDistance),
    FEAT(shaderClipDistance), FEAT(sampleRateShading), FEAT(depthClamp), FEAT(depthBiasClamp),
    FEAT(multiViewport), FEAT(independentBlend), FEAT(dualSrcBlend), FEAT(imageCubeArray),
    FEAT(shaderStorageImageWriteWithoutFormat), FEAT(robustBufferAccess), FEAT(occlusionQueryPrecise),
    FEAT(fullDrawIndexUint32), FEAT(drawIndirectFirstInstance), FEAT(multiDrawIndirect),
    FEAT(fragmentStoresAndAtomics), FEAT(shaderImageGatherExtended), FEAT(wideLines), FEAT(largePoints),
    FEAT(vertexPipelineStoresAndAtomics), FEAT(shaderTessellationAndGeometryPointSize),
};
#undef FEAT

static VkBool32 *feat_at(VkPhysicalDeviceFeatures *f, size_t off) { return (VkBool32 *)((char *)f + off); }

static void pdev_init(ttvk_pdev *pd)
{
    ttvk_instance *inst = pd->inst;
    if (pd->ready) return;
    inst->GetPhysicalDeviceProperties(pd->handle, &pd->props);
    inst->GetPhysicalDeviceMemoryProperties(pd->handle, &pd->mem);
    inst->GetPhysicalDeviceFeatures(pd->handle, &pd->feats);
    /* testing aid: act as if the driver lacked some features (comma separated names) */
    const char *hide = getenv("TTVK_HIDE_FEATURES");
    if (hide) {
        for (size_t i = 0; i < TTVK_ARRAY_SIZE(fake_feature_offsets); i++) {
            const char *p = strstr(hide, fake_feature_names[i]);
            size_t l = strlen(fake_feature_names[i]);
            if (p && (p == hide || p[-1] == ',') && (p[l] == 0 || p[l] == ','))
                *feat_at(&pd->feats, fake_feature_offsets[i]) = VK_FALSE;
        }
    }
    pd->queue_family_count = 16;
    inst->GetPhysicalDeviceQueueFamilyProperties(pd->handle, &pd->queue_family_count, pd->qf);

    uint32_t n = 0;
    inst->EnumerateDeviceExtensionProperties(pd->handle, NULL, &n, NULL);
    VkExtensionProperties *e = calloc(n ? n : 1, sizeof(*e));
    if (e) inst->EnumerateDeviceExtensionProperties(pd->handle, NULL, &n, e);
    else n = 0;
    pd->x_swapchain = props_have(e, n, "VK_KHR_swapchain");
    pd->x_map2 = props_have(e, n, "VK_KHR_map_memory2");
    pd->x_placed = props_have(e, n, "VK_EXT_map_memory_placed");
    pd->x_sem_fd = props_have(e, n, "VK_KHR_external_semaphore_fd");
    pd->x_fence_fd = props_have(e, n, "VK_KHR_external_fence_fd");
    pd->x_tf = props_have(e, n, "VK_EXT_transform_feedback");
    pd->x_host_query_reset = props_have(e, n, "VK_EXT_host_query_reset");
    pd->x_ext_host = props_have(e, n, "VK_EXT_external_memory_host");
    if (getenv("TTVK_HIDE_FEATURES") && strstr(getenv("TTVK_HIDE_FEATURES"), "transform_feedback")) pd->x_tf = false;

    /* BC textures */
    pd->emu_bc = !pd->feats.textureCompressionBC;
    int force_bc = ttvk_env_int("TTVK_EMULATE_BC", -1);
    if (force_bc >= 0) pd->emu_bc = force_bc;

    /* placed memory maps for 32-bit games */
    pd->emu_placed = !pd->x_placed;
    int force_placed = ttvk_env_int("TTVK_EMULATE_PLACED", -1);
    if (force_placed >= 0) pd->emu_placed = force_placed;
    if (ttvk_env_int("TTVK_NO_PLACED", 0)) pd->emu_placed = false;
    pd->emu_map2 = pd->emu_placed && !pd->x_map2;
    pd->hidden_host_types = 0;
    if (pd->emu_placed && ttvk_env_int("TTVK_KEEP_CACHED", 0) == 0) {
        for (uint32_t i = 0; i < pd->mem.memoryTypeCount; i++) {
            VkMemoryPropertyFlags f = pd->mem.memoryTypes[i].propertyFlags;
            if ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                pd->hidden_host_types |= 1u << i;
        }
    }

    /* desktop features DXVK requires */
    memset(&pd->faked, 0, sizeof(pd->faked));
    if (ttvk_env_int("TTVK_FAKE_FEATURES", 1)) {
        for (size_t i = 0; i < TTVK_ARRAY_SIZE(fake_feature_offsets); i++) {
            if (!*feat_at(&pd->feats, fake_feature_offsets[i]))
                *feat_at(&pd->faked, fake_feature_offsets[i]) = VK_TRUE;
        }
    }
    if (pd->emu_bc) pd->faked.textureCompressionBC = VK_TRUE;

    /* transform feedback streams (geometry shaders) */
    pd->tf_faked = pd->tf_streams_faked = pd->tf_ext_faked = false;
    if (!pd->x_tf && ttvk_env_int("TTVK_FAKE_FEATURES", 1)) {
        /* DXVK needs VK_EXT_transform_feedback for Direct3D 10/11: report it; games rarely use it */
        pd->tf_ext_faked = pd->tf_faked = pd->tf_streams_faked = true;
        g_any_tf_faked = true;
    }
    if (pd->x_tf && inst->GetPhysicalDeviceFeatures2 && ttvk_env_int("TTVK_FAKE_FEATURES", 1)) {
        VkPhysicalDeviceTransformFeedbackFeaturesEXT tf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT };
        VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &tf };
        inst->GetPhysicalDeviceFeatures2(pd->handle, &f2);
        pd->tf_faked = !tf.transformFeedback;
        pd->tf_streams_faked = !tf.geometryStreams;
    }

    /* tell the log what this phone's GPU offers: this is how problems get found */
    TTVK_INFO("GPU: %s (Vulkan %u.%u.%u, driver 0x%x, vendor 0x%04x)", pd->props.deviceName,
              VK_API_VERSION_MAJOR(pd->props.apiVersion), VK_API_VERSION_MINOR(pd->props.apiVersion),
              VK_API_VERSION_PATCH(pd->props.apiVersion), pd->props.driverVersion, pd->props.vendorID);
    char line[700] = "";
    size_t len = 0;
    for (size_t i = 0; i < TTVK_ARRAY_SIZE(fake_feature_offsets); i++)
        if (*feat_at(&pd->faked, fake_feature_offsets[i]) && len < sizeof(line) - 40)
            len += (size_t)snprintf(line + len, sizeof(line) - len, " %s", fake_feature_names[i]);
    TTVK_INFO("GPU features added by TT Vulkan:%s%s%s", len ? line : " none",
              pd->tf_streams_faked ? " geometryStreams" : "", pd->tf_ext_faked ? " VK_EXT_transform_feedback" : "");
    TTVK_INFO("BC (DXT) textures: %s; 32-bit memory maps: %s; driver extensions: swapchain=%d map_memory2=%d "
              "external_memory_host=%d semaphore_fd=%d fence_fd=%d transform_feedback=%d",
              pd->emu_bc ? "decoded by TT Vulkan" : "driver", pd->x_placed ? "driver" : (pd->emu_placed ? "TT Vulkan" : "off"),
              pd->x_swapchain, pd->x_map2, pd->x_ext_host, pd->x_sem_fd, pd->x_fence_fd, pd->x_tf);
    for (uint32_t i = 0; i < pd->mem.memoryTypeCount; i++)
        TTVK_DBG("memory type %u: flags 0x%x heap %u%s", i, pd->mem.memoryTypes[i].propertyFlags,
                 pd->mem.memoryTypes[i].heapIndex, (pd->hidden_host_types >> i) & 1 ? " (CPU access hidden)" : "");
    free(e);
    pd->ready = true;
}

static ttvk_pdev *pdev_record(ttvk_instance *inst, VkPhysicalDevice h)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) {
        pd = calloc(1, sizeof(*pd));
        if (!pd) return NULL;
        pd->handle = h;
        pd->inst = inst;
        ttvk_map_put(&ttvk_pdevs, HKEY(h), pd);
    } else if (pd->inst != inst) {
        pd->inst = inst;
        pd->ready = false;
    }
    pdev_init(pd);
    return pd;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_EnumeratePhysicalDevices(VkInstance instance, uint32_t *count, VkPhysicalDevice *out)
{
    ttvk_instance *inst = ttvk_map_get(&ttvk_instances, HKEY(instance));
    if (!inst) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = inst->EnumeratePhysicalDevices(instance, count, out);
    if (r >= 0 && out)
        for (uint32_t i = 0; i < *count; i++) pdev_record(inst, out[i]);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_EnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t *count,
    VkPhysicalDeviceGroupProperties *out)
{
    ttvk_instance *inst = ttvk_map_get(&ttvk_instances, HKEY(instance));
    if (!inst || !inst->EnumeratePhysicalDeviceGroups) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = inst->EnumeratePhysicalDeviceGroups(instance, count, out);
    if (r >= 0 && out)
        for (uint32_t i = 0; i < *count; i++)
            for (uint32_t j = 0; j < out[i].physicalDeviceCount; j++) pdev_record(inst, out[i].physicalDevices[j]);
    return r;
}

/* ---------------------------------------------------------------- features */

static void apply_fake_features(ttvk_pdev *pd, VkPhysicalDeviceFeatures *f)
{
    for (size_t i = 0; i < TTVK_ARRAY_SIZE(fake_feature_offsets); i++)
        if (*feat_at(&pd->faked, fake_feature_offsets[i])) *feat_at(f, fake_feature_offsets[i]) = VK_TRUE;
    if (pd->emu_bc) f->textureCompressionBC = VK_TRUE;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_GetPhysicalDeviceFeatures(VkPhysicalDevice h, VkPhysicalDeviceFeatures *f)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return;
    pd->inst->GetPhysicalDeviceFeatures(h, f);
    apply_fake_features(pd, f);
}

/* removes structures the driver does not know from a pNext chain; restore() puts them back */
typedef struct chain_cut {
    VkBaseOutStructure *prev, *node;
} chain_cut;

static int cut_structs(void *head, const VkStructureType *types, int ntypes, chain_cut *cuts, int maxcuts)
{
    int n = 0;
    VkBaseOutStructure *prev = head;
    while (prev && prev->pNext) {
        VkBaseOutStructure *s = prev->pNext;
        bool cut = false;
        for (int i = 0; i < ntypes; i++) if (s->sType == types[i]) cut = true;
        if (cut && n < maxcuts) {
            cuts[n].prev = prev;
            cuts[n].node = s;
            n++;
            prev->pNext = s->pNext;
            continue;
        }
        prev = s;
    }
    return n;
}

static void restore_structs(chain_cut *cuts, int n)
{
    for (int i = n - 1; i >= 0; i--) cuts[i].prev->pNext = cuts[i].node;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_GetPhysicalDeviceFeatures2(VkPhysicalDevice h, VkPhysicalDeviceFeatures2 *f)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return;
    VkStructureType ours[2];
    int no = 0;
    if (pd->emu_placed) ours[no++] = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT;
    if (pd->tf_ext_faked) ours[no++] = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT;
    chain_cut cuts[8];
    int nc = no ? cut_structs(f, ours, no, cuts, 8) : 0;
    pd->inst->GetPhysicalDeviceFeatures2(h, f);
    restore_structs(cuts, nc);
    apply_fake_features(pd, &f->features);
    for (VkBaseOutStructure *s = f->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT) {
            VkPhysicalDeviceTransformFeedbackFeaturesEXT *tf = (void *)s;
            if (pd->tf_faked) tf->transformFeedback = VK_TRUE;
            if (pd->tf_streams_faked) tf->geometryStreams = VK_TRUE;
        }
    }
    if (pd->emu_placed) ttvk_mem_fill_features(pd, f->pNext);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_GetPhysicalDeviceProperties2(VkPhysicalDevice h, VkPhysicalDeviceProperties2 *p)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return;
    VkStructureType ours[2];
    int no = 0;
    if (pd->emu_placed) ours[no++] = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT;
    if (pd->tf_ext_faked) ours[no++] = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT;
    chain_cut cuts[8];
    int nc = no ? cut_structs(p, ours, no, cuts, 8) : 0;
    pd->inst->GetPhysicalDeviceProperties2(h, p);
    restore_structs(cuts, nc);
    if (pd->emu_placed) ttvk_mem_fill_properties(pd, p->pNext);
    for (VkBaseOutStructure *s = p->pNext; s; s = s->pNext) {
        if (s->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT) continue;
        VkPhysicalDeviceTransformFeedbackPropertiesEXT *tp = (void *)s;
        if (pd->tf_ext_faked) {
            tp->maxTransformFeedbackStreams = 4;
            tp->maxTransformFeedbackBuffers = 4;
            tp->maxTransformFeedbackBufferSize = 0xffffffffu;
            tp->maxTransformFeedbackStreamDataSize = 512;
            tp->maxTransformFeedbackBufferDataSize = 512;
            tp->maxTransformFeedbackBufferDataStride = 2048;
            tp->transformFeedbackQueries = VK_FALSE;
            tp->transformFeedbackStreamsLinesTriangles = VK_FALSE;
            tp->transformFeedbackRasterizationStreamSelect = VK_FALSE;
            tp->transformFeedbackDraw = VK_FALSE;
        } else if (pd->tf_streams_faked && tp->maxTransformFeedbackStreams < 4) {
            tp->maxTransformFeedbackStreams = 4;
        }
    }
}

static void hide_memory(ttvk_pdev *pd, VkPhysicalDeviceMemoryProperties *m)
{
    for (uint32_t i = 0; i < m->memoryTypeCount; i++)
        if ((pd->hidden_host_types >> i) & 1)
            m->memoryTypes[i].propertyFlags &= ~(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice h, VkPhysicalDeviceMemoryProperties *m)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return;
    pd->inst->GetPhysicalDeviceMemoryProperties(h, m);
    hide_memory(pd, m);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice h, VkPhysicalDeviceMemoryProperties2 *m)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return;
    pd->inst->GetPhysicalDeviceMemoryProperties2(h, m);
    hide_memory(pd, &m->memoryProperties);
}

/* ---------------------------------------------------------------- formats */

static VKAPI_ATTR void VKAPI_CALL ttvk_GetPhysicalDeviceFormatProperties(VkPhysicalDevice h, VkFormat f, VkFormatProperties *p)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return;
    VkFormat sub;
    if (pd->emu_bc && ttvk_bc_substitute(f, &sub)) { ttvk_bc_format_properties(pd, f, p); return; }
    pd->inst->GetPhysicalDeviceFormatProperties(h, f, p);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_GetPhysicalDeviceFormatProperties2(VkPhysicalDevice h, VkFormat f, VkFormatProperties2 *p)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return;
    VkFormat sub;
    if (pd->emu_bc && ttvk_bc_substitute(f, &sub)) {
        ttvk_bc_format_properties(pd, f, &p->formatProperties);
        for (VkBaseOutStructure *s = p->pNext; s; s = s->pNext) {
            if (s->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {
                VkFormatProperties3 *p3 = (void *)s;
                p3->linearTilingFeatures = p->formatProperties.linearTilingFeatures;
                p3->optimalTilingFeatures = p->formatProperties.optimalTilingFeatures;
                p3->bufferFeatures = p->formatProperties.bufferFeatures;
            } else if (s->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT) {
                ((VkDrmFormatModifierPropertiesListEXT *)s)->drmFormatModifierCount = 0;
            } else if (s->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT) {
                ((VkDrmFormatModifierPropertiesList2EXT *)s)->drmFormatModifierCount = 0;
            }
        }
        return;
    }
    pd->inst->GetPhysicalDeviceFormatProperties2(h, f, p);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDeviceImageFormatProperties(VkPhysicalDevice h, VkFormat f,
    VkImageType type, VkImageTiling tiling, VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties *p)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return VK_ERROR_INITIALIZATION_FAILED;
    VkFormat sub;
    if (pd->emu_bc && ttvk_bc_substitute(f, &sub))
        return ttvk_bc_image_format_properties(pd, f, type, tiling, usage, flags, p);
    return pd->inst->GetPhysicalDeviceImageFormatProperties(h, f, type, tiling, usage, flags, p);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_GetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice h,
    const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *p)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return VK_ERROR_INITIALIZATION_FAILED;
    VkFormat sub;
    if (pd->emu_bc && ttvk_bc_substitute(info->format, &sub)) {
        VkResult r = ttvk_bc_image_format_properties(pd, info->format, info->type, info->tiling, info->usage,
                                                     info->flags, &p->imageFormatProperties);
        return r;
    }
    if (pd->emu_bc) {
        /* a format list naming BC formats (for mutable images) must name their stand-ins */
        VkImageFormatListCreateInfo *fl = (void *)ttvk_find_struct(info->pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
        if (fl && fl->viewFormatCount) {
            const VkFormat *orig = fl->pViewFormats;
            VkFormat *tmp = malloc(fl->viewFormatCount * sizeof(VkFormat));
            if (tmp) {
                for (uint32_t i = 0; i < fl->viewFormatCount; i++)
                    if (!ttvk_bc_substitute(orig[i], &tmp[i])) tmp[i] = orig[i];
                fl->pViewFormats = tmp;
                VkResult r = pd->inst->GetPhysicalDeviceImageFormatProperties2(h, info, p);
                fl->pViewFormats = orig;
                free(tmp);
                return r;
            }
        }
    }
    return pd->inst->GetPhysicalDeviceImageFormatProperties2(h, info, p);
}

/* ---------------------------------------------------------------- device extensions */

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_EnumerateDeviceExtensionProperties(VkPhysicalDevice h, const char *layer,
    uint32_t *count, VkExtensionProperties *props)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return VK_ERROR_INITIALIZATION_FAILED;
    if (layer) return pd->inst->EnumerateDeviceExtensionProperties(h, layer, count, props);
    uint32_t n = 0;
    VkResult r = pd->inst->EnumerateDeviceExtensionProperties(h, NULL, &n, NULL);
    if (r < 0) return r;
    VkExtensionProperties *all = calloc(n + 4, sizeof(*all));
    if (!all) return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = pd->inst->EnumerateDeviceExtensionProperties(h, NULL, &n, all);
    if (r < 0) { free(all); return r; }
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        const char *e = all[i].extensionName;
        if (!strcmp(e, "VK_KHR_map_memory2") || !strcmp(e, "VK_EXT_map_memory_placed")) {
            if (!pd->emu_placed) all[m++] = all[i];   /* the driver's own, kept */
            continue;
        }
        if (name_in(e, hidden_device_exts, TTVK_ARRAY_SIZE(hidden_device_exts))) continue;
        all[m++] = all[i];
    }
    VkExtensionProperties sw = { "VK_KHR_swapchain", 70 };
    all[m++] = sw;
    if (pd->tf_ext_faked) {
        VkExtensionProperties tf = { "VK_EXT_transform_feedback", 1 };
        all[m++] = tf;
    }
    if (pd->emu_placed) {
        VkExtensionProperties m2 = { "VK_KHR_map_memory2", 1 }, pl = { "VK_EXT_map_memory_placed", 1 };
        all[m++] = m2;
        all[m++] = pl;
    }
    r = copy_ext_list(all, m, count, props);
    free(all);
    return r;
}

/* ================================================================== device */

/* the driver's support for one feature structure, queried by type */
static bool query_feature_struct(ttvk_pdev *pd, VkStructureType type, size_t size, void *out)
{
    if (!pd->inst->GetPhysicalDeviceFeatures2 || size < sizeof(VkBaseOutStructure) || size > 1024) return false;
    memset(out, 0, size);
    ((VkBaseOutStructure *)out)->sType = type;
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, out };
    pd->inst->GetPhysicalDeviceFeatures2(pd->handle, &f2);
    return true;
}

/* sizes of the feature structures DXVK and Wine send (all members are VkBool32) */
static size_t feature_struct_size(VkStructureType t)
{
    switch (t) {
#define S(type, st) case st: return sizeof(type);
    S(VkPhysicalDeviceVulkan11Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES)
    S(VkPhysicalDeviceVulkan12Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
    S(VkPhysicalDeviceVulkan13Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)
    S(VkPhysicalDeviceTransformFeedbackFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT)
    S(VkPhysicalDeviceRobustness2FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT)
    S(VkPhysicalDeviceCustomBorderColorFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT)
    S(VkPhysicalDeviceDepthClipEnableFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT)
    S(VkPhysicalDeviceHostQueryResetFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES)
    S(VkPhysicalDeviceShaderDrawParametersFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES)
    S(VkPhysicalDeviceTimelineSemaphoreFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES)
    S(VkPhysicalDeviceMemoryPriorityFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT)
    S(VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES)
    S(VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR)
    S(VkPhysicalDeviceExtendedDynamicStateFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT)
    S(VkPhysicalDeviceExtendedDynamicState2FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT)
    S(VkPhysicalDeviceExtendedDynamicState3FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT)
    S(VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT)
    S(VkPhysicalDevice4444FormatsFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT)
    S(VkPhysicalDeviceBufferDeviceAddressFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)
    S(VkPhysicalDeviceDescriptorIndexingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES)
    S(VkPhysicalDeviceSynchronization2Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES)
    S(VkPhysicalDeviceDynamicRenderingFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES)
    S(VkPhysicalDeviceMaintenance4Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES)
    S(VkPhysicalDeviceMaintenance5FeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR)
    S(VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT)
    S(VkPhysicalDeviceLineRasterizationFeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_KHR)
    S(VkPhysicalDeviceDepthClipControlFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT)
    S(VkPhysicalDeviceImageRobustnessFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES)
    S(VkPhysicalDeviceShaderFloat16Int8Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES)
    S(VkPhysicalDevice16BitStorageFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES)
    S(VkPhysicalDeviceScalarBlockLayoutFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES)
    S(VkPhysicalDeviceSamplerYcbcrConversionFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES)
    S(VkPhysicalDeviceMultiviewFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES)
    S(VkPhysicalDeviceVariablePointersFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES)
    S(VkPhysicalDeviceProtectedMemoryFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES)
    S(VkPhysicalDevicePipelineCreationCacheControlFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES)
    S(VkPhysicalDeviceIndexTypeUint8FeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR)
    S(VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT)
    S(VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT)
    S(VkPhysicalDeviceShaderIntegerDotProductFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES)
    S(VkPhysicalDeviceUniformBufferStandardLayoutFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES)
    S(VkPhysicalDeviceVulkanMemoryModelFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES)
    S(VkPhysicalDeviceShaderAtomicInt64Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES)
    S(VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES)
    S(VkPhysicalDeviceImagelessFramebufferFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES)
    S(VkPhysicalDevicePrivateDataFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES)
    S(VkPhysicalDeviceInlineUniformBlockFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES)
    S(VkPhysicalDeviceTextureCompressionASTCHDRFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES)
    S(VkPhysicalDeviceSubgroupSizeControlFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES)
    S(VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES)
    S(VkPhysicalDeviceShaderTerminateInvocationFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES)
    S(VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT)
    S(VkPhysicalDeviceProvokingVertexFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT)
    S(VkPhysicalDeviceConditionalRenderingFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT)
    S(VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT)
    S(VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT)
    S(VkPhysicalDeviceDescriptorBufferFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT)
    S(VkPhysicalDeviceFaultFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT)
    S(VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT)
    S(VkPhysicalDevicePresentIdFeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR)
    S(VkPhysicalDevicePresentWaitFeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR)
#undef S
    default: return 0;
    }
}

/* the driver's real features for each feature structure the program enables;
 * features TT Vulkan only pretends to have are switched off for the driver */
typedef struct feat_save {
    VkBool32 *ptr;
    VkBool32 val;
} feat_save;

static int clamp_feature_chain(ttvk_pdev *pd, void *chain, feat_save *saves, int maxsaves)
{
    int ns = 0;
    for (VkBaseOutStructure *s = chain; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            VkPhysicalDeviceFeatures *f = &((VkPhysicalDeviceFeatures2 *)s)->features;
            VkBool32 *a = (VkBool32 *)f, *r = (VkBool32 *)&pd->feats;
            for (size_t i = 0; i < sizeof(*f) / sizeof(VkBool32); i++)
                if (a[i] && !r[i] && ns < maxsaves) { saves[ns].ptr = &a[i]; saves[ns].val = a[i]; ns++; a[i] = VK_FALSE; }
            continue;
        }
        size_t size = feature_struct_size(s->sType);
        if (!size) continue;
        uint8_t real[1024];
        if (!query_feature_struct(pd, s->sType, size, real)) continue;
        VkBool32 *a = (VkBool32 *)((char *)s + sizeof(VkBaseOutStructure));
        VkBool32 *r = (VkBool32 *)(real + sizeof(VkBaseOutStructure));
        size_t nb = (size - sizeof(VkBaseOutStructure)) / sizeof(VkBool32);
        for (size_t i = 0; i < nb; i++)
            if (a[i] && !r[i] && ns < maxsaves) { saves[ns].ptr = &a[i]; saves[ns].val = a[i]; ns++; a[i] = VK_FALSE; }
    }
    return ns;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_CreateDevice(VkPhysicalDevice h, const VkDeviceCreateInfo *ci,
    const VkAllocationCallbacks *alloc, VkDevice *out)
{
    ttvk_pdev *pd = ttvk_pdev_get(h);
    if (!pd) return VK_ERROR_INITIALIZATION_FAILED;
    pdev_init(pd);

    const char **names = calloc(ci->enabledExtensionCount + 4, sizeof(*names));
    if (!names) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint32_t m = 0;
    bool want_placed = false, has_sem_fd = false, has_fence_fd = false, has_map2 = false;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char *e = ci->ppEnabledExtensionNames[i];
        if (!strcmp(e, "VK_KHR_swapchain")) continue;
        if (!strcmp(e, "VK_EXT_transform_feedback") && pd->tf_ext_faked) continue;
        if (!strcmp(e, "VK_EXT_map_memory_placed")) { want_placed = true; if (pd->emu_placed) continue; }
        if (!strcmp(e, "VK_KHR_map_memory2")) { if (pd->emu_map2) continue; has_map2 = true; }
        if (!strcmp(e, "VK_KHR_external_semaphore_fd")) has_sem_fd = true;
        if (!strcmp(e, "VK_KHR_external_fence_fd")) has_fence_fd = true;
        names[m++] = e;
    }
    bool en_swapchain = pd->x_swapchain && pd->inst->real_surface;
    if (en_swapchain) names[m++] = "VK_KHR_swapchain";
    if (pd->x_sem_fd && !has_sem_fd) { names[m++] = "VK_KHR_external_semaphore_fd"; has_sem_fd = true; }
    if (pd->x_fence_fd && !has_fence_fd) { names[m++] = "VK_KHR_external_fence_fd"; has_fence_fd = true; }
    if (pd->emu_placed && pd->x_map2 && !has_map2) { names[m++] = "VK_KHR_map_memory2"; has_map2 = true; }

    VkDeviceCreateInfo nci = *ci;
    nci.enabledExtensionCount = m;
    nci.ppEnabledExtensionNames = names;

    /* features: only what the driver really has */
    VkPhysicalDeviceFeatures core;
    if (ci->pEnabledFeatures) {
        core = *ci->pEnabledFeatures;
        VkBool32 *a = (VkBool32 *)&core, *r = (VkBool32 *)&pd->feats;
        for (size_t i = 0; i < sizeof(core) / sizeof(VkBool32); i++) a[i] = a[i] && r[i];
        nci.pEnabledFeatures = &core;
    }
    VkStructureType ours[2];
    int no = 0;
    if (pd->emu_placed) ours[no++] = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT;
    if (pd->tf_ext_faked) ours[no++] = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT;
    chain_cut cuts[8];
    int nc = no ? cut_structs(&nci, ours, no, cuts, 8) : 0;
    feat_save saves[512];
    int ns = clamp_feature_chain(pd, (void *)nci.pNext, saves, (int)TTVK_ARRAY_SIZE(saves));

    VkPhysicalDeviceFeatures enabled = { 0 };
    if (nci.pEnabledFeatures) enabled = *nci.pEnabledFeatures;
    const VkPhysicalDeviceFeatures2 *f2 = ttvk_find_struct(nci.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    if (f2) enabled = f2->features;

    VkResult r = pd->inst->CreateDevice(h, &nci, alloc, out);

    for (int i = ns - 1; i >= 0; i--) *saves[i].ptr = saves[i].val;
    restore_structs(cuts, nc);
    free(names);
    if (r != VK_SUCCESS) {
        TTVK_ERR("vkCreateDevice failed: %d", r);
        return r;
    }

    ttvk_device *dev = calloc(1, sizeof(*dev));
    if (!dev) return VK_ERROR_OUT_OF_HOST_MEMORY;
    dev->handle = *out;
    dev->pd = pd;
    dev->inst = pd->inst;
    dev->enabled = enabled;
    dev->en_swapchain = en_swapchain;
    dev->en_sem_fd = has_sem_fd;
    dev->en_fence_fd = has_fence_fd;
    dev->en_map2 = has_map2;
    dev->emu_bc = pd->emu_bc;
    dev->emu_placed = pd->emu_placed && want_placed;
    dev->emu_map2 = pd->emu_map2;
    pthread_mutex_init(&dev->lock, NULL);
    dev->gdpa = (PFN_vkGetDeviceProcAddr)pd->inst->GetDeviceProcAddr(*out, "vkGetDeviceProcAddr");
    if (!dev->gdpa) dev->gdpa = pd->inst->GetDeviceProcAddr;
#define X(fn) dev->fn = (PFN_vk##fn)dev->gdpa(*out, "vk" #fn);
    TTVK_DEVICE_FUNCS(X)
#undef X
    if (!dev->BindBufferMemory2) dev->BindBufferMemory2 = (PFN_vkBindBufferMemory2)dev->gdpa(*out, "vkBindBufferMemory2KHR");
    if (!dev->CmdCopyBufferToImage2) dev->CmdCopyBufferToImage2 = (PFN_vkCmdCopyBufferToImage2)dev->gdpa(*out, "vkCmdCopyBufferToImage2KHR");
    if (!dev->CmdCopyImage2) dev->CmdCopyImage2 = (PFN_vkCmdCopyImage2)dev->gdpa(*out, "vkCmdCopyImage2KHR");
    if (!dev->CmdCopyImageToBuffer2) dev->CmdCopyImageToBuffer2 = (PFN_vkCmdCopyImageToBuffer2)dev->gdpa(*out, "vkCmdCopyImageToBuffer2KHR");
    if (!dev->QueueSubmit2) dev->QueueSubmit2 = (PFN_vkQueueSubmit2)dev->gdpa(*out, "vkQueueSubmit2KHR");
    if (!dev->MapMemory2KHR) dev->MapMemory2KHR = (PFN_vkMapMemory2KHR)dev->gdpa(*out, "vkMapMemory2");
    if (!dev->UnmapMemory2KHR) dev->UnmapMemory2KHR = (PFN_vkUnmapMemory2KHR)dev->gdpa(*out, "vkUnmapMemory2");

    /* pipelines need repairs when the program may use features TT Vulkan only pretends */
    const VkPhysicalDeviceFeatures *f = &pd->faked;
    dev->sanitize = f->fillModeNonSolid || f->sampleRateShading || f->depthClamp || f->depthBiasClamp ||
                    f->multiViewport || f->geometryShader || f->tessellationShader || f->wideLines ||
                    pd->tf_streams_faked;
    ttvk_map_put(&ttvk_devices, HKEY(*out), dev);
    TTVK_INFO("device ready (presenting: %s, acquire signal: %s, BC: %s, placed maps: %s)",
              en_swapchain ? "driver layouts" : "plain", has_sem_fd ? "sync fd" : "queue",
              dev->emu_bc ? "TT Vulkan" : "driver", dev->emu_placed ? "TT Vulkan" : (want_placed ? "driver" : "not needed"));
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_DestroyDevice(VkDevice device, const VkAllocationCallbacks *alloc)
{
    ttvk_device *dev = ttvk_map_take(&ttvk_devices, HKEY(device));
    if (!dev) return;
    ttvk_bc_device_destroyed(dev);
    dev->DestroyDevice(device, alloc);
    pthread_mutex_destroy(&dev->lock);
    free(dev);
}

static void remember_queue(ttvk_device *dev, VkQueue q, uint32_t family)
{
    if (!q) return;
    if (!ttvk_queue_get(q)) {
        ttvk_queue *rec = calloc(1, sizeof(*rec));
        if (!rec) return;
        rec->dev = dev;
        rec->family = family;
        ttvk_map_put(&ttvk_queues, HKEY(q), rec);
    }
    if (!dev->any_queue) { dev->any_queue = q; dev->any_queue_family = family; }
}

static VKAPI_ATTR void VKAPI_CALL ttvk_GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue *q)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return;
    dev->GetDeviceQueue(device, family, index, q);
    remember_queue(dev, *q, family);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2 *info, VkQueue *q)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev || !dev->GetDeviceQueue2) return;
    dev->GetDeviceQueue2(device, info, q);
    remember_queue(dev, *q, info->queueFamilyIndex);
}

/* ---------------------------------------------------------------- pipelines */

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache,
    uint32_t count, const VkGraphicsPipelineCreateInfo *cis, const VkAllocationCallbacks *alloc, VkPipeline *out)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    if (!dev->sanitize) return dev->CreateGraphicsPipelines(device, cache, count, cis, alloc, out);
    const VkPhysicalDeviceFeatures *real = &dev->pd->feats;

    VkGraphicsPipelineCreateInfo *n = malloc(count * sizeof(*n));
    VkPipelineRasterizationStateCreateInfo *rs = malloc(count * sizeof(*rs));
    VkPipelineMultisampleStateCreateInfo *ms = malloc(count * sizeof(*ms));
    VkPipelineViewportStateCreateInfo *vs = malloc(count * sizeof(*vs));
    VkPipelineInputAssemblyStateCreateInfo *ia = malloc(count * sizeof(*ia));
    VkPipelineShaderStageCreateInfo *st = malloc((size_t)count * 8 * sizeof(*st));
    feat_save saves[64];
    int ns = 0;
    chain_cut pcuts[64];
    int npc = 0;
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!n || !rs || !ms || !vs || !ia || !st) goto done;
    memcpy(n, cis, count * sizeof(*n));
    for (uint32_t i = 0; i < count; i++) {
        VkGraphicsPipelineCreateInfo *p = &n[i];
        /* shader stages the GPU cannot run */
        bool drop_tess = false;
        if (p->stageCount <= 8) {
            uint32_t k = 0;
            for (uint32_t s = 0; s < p->stageCount; s++) {
                VkShaderStageFlagBits stage = p->pStages[s].stage;
                if (stage == VK_SHADER_STAGE_GEOMETRY_BIT && !real->geometryShader) {
                    TTVK_ONCE("a game asked for a geometry shader; this GPU has none, it is skipped");
                    continue;
                }
                if ((stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT || stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT) &&
                    !real->tessellationShader) {
                    TTVK_ONCE("a game asked for tessellation; this GPU has none, it is skipped");
                    drop_tess = true;
                    continue;
                }
                st[i * 8 + k++] = p->pStages[s];
            }
            p->pStages = &st[i * 8];
            p->stageCount = k;
        }
        if (drop_tess) {
            p->pTessellationState = NULL;
            if (p->pInputAssemblyState && p->pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) {
                ia[i] = *p->pInputAssemblyState;
                ia[i].topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                p->pInputAssemblyState = &ia[i];
            }
        }
        if (p->pRasterizationState) {
            rs[i] = *p->pRasterizationState;
            if (rs[i].polygonMode != VK_POLYGON_MODE_FILL && !real->fillModeNonSolid) rs[i].polygonMode = VK_POLYGON_MODE_FILL;
            if (rs[i].depthClampEnable && !real->depthClamp) rs[i].depthClampEnable = VK_FALSE;
            if (rs[i].depthBiasClamp != 0.0f && !real->depthBiasClamp) rs[i].depthBiasClamp = 0.0f;
            if (rs[i].lineWidth != 1.0f && !real->wideLines) rs[i].lineWidth = 1.0f;
            if (dev->pd->tf_ext_faked && npc < 60) {
                static const VkStructureType stream[] = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT };
                npc += cut_structs(&rs[i], stream, 1, pcuts + npc, 64 - npc);
            }
            /* transform feedback stream selection needs geometry streams */
            if (dev->pd->tf_streams_faked) {
                for (VkBaseOutStructure *s = (void *)rs[i].pNext; s; s = s->pNext) {
                    if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT) {
                        VkPipelineRasterizationStateStreamCreateInfoEXT *ss = (void *)s;
                        if (ss->rasterizationStream && ns < (int)TTVK_ARRAY_SIZE(saves)) {
                            saves[ns].ptr = &ss->rasterizationStream;
                            saves[ns].val = ss->rasterizationStream;
                            ns++;
                            ss->rasterizationStream = 0;
                        }
                    }
                }
            }
            p->pRasterizationState = &rs[i];
        }
        if (p->pMultisampleState && p->pMultisampleState->sampleShadingEnable && !real->sampleRateShading) {
            ms[i] = *p->pMultisampleState;
            ms[i].sampleShadingEnable = VK_FALSE;
            p->pMultisampleState = &ms[i];
        }
        if (p->pViewportState && !real->multiViewport &&
            (p->pViewportState->viewportCount > 1 || p->pViewportState->scissorCount > 1)) {
            vs[i] = *p->pViewportState;
            if (vs[i].viewportCount > 1) vs[i].viewportCount = 1;
            if (vs[i].scissorCount > 1) vs[i].scissorCount = 1;
            p->pViewportState = &vs[i];
        }
    }
    r = dev->CreateGraphicsPipelines(device, cache, count, n, alloc, out);
    if (r != VK_SUCCESS) TTVK_ONCE("a game's drawing setup (pipeline) failed: %d", r);
done:
    for (int i = ns - 1; i >= 0; i--) *saves[i].ptr = saves[i].val;
    restore_structs(pcuts, npc);
    free(n); free(rs); free(ms); free(vs); free(ia); free(st);
    return r;
}

static ttvk_device *device_of_cmd(VkCommandBuffer cmd);

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdSetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkViewport *v)
{
    ttvk_device *dev = device_of_cmd(cmd);
    if (!dev) return;
    if (!dev->pd->feats.multiViewport) {
        if (first > 0) return;
        if (count > 1) count = 1;
    }
    dev->CmdSetViewport(cmd, first, count, v);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdSetScissor(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkRect2D *s)
{
    ttvk_device *dev = device_of_cmd(cmd);
    if (!dev) return;
    if (!dev->pd->feats.multiViewport) {
        if (first > 0) return;
        if (count > 1) count = 1;
    }
    dev->CmdSetScissor(cmd, first, count, s);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdSetDepthBias(VkCommandBuffer cmd, float constant, float clamp, float slope)
{
    ttvk_device *dev = device_of_cmd(cmd);
    if (!dev) return;
    if (!dev->pd->feats.depthBiasClamp) clamp = 0.0f;
    dev->CmdSetDepthBias(cmd, constant, clamp, slope);
}

/* transform feedback commands when the driver has no VK_EXT_transform_feedback: stream output is skipped */
static VKAPI_ATTR void VKAPI_CALL ttvk_CmdBindTransformFeedbackBuffersEXT(VkCommandBuffer cmd, uint32_t first, uint32_t count,
    const VkBuffer *bufs, const VkDeviceSize *offs, const VkDeviceSize *sizes)
{ TTVK_ONCE("a game uses stream output (transform feedback); this GPU has none, it is skipped"); }
static VKAPI_ATTR void VKAPI_CALL ttvk_CmdBeginTransformFeedbackEXT(VkCommandBuffer cmd, uint32_t first, uint32_t count,
    const VkBuffer *bufs, const VkDeviceSize *offs) { }
static VKAPI_ATTR void VKAPI_CALL ttvk_CmdEndTransformFeedbackEXT(VkCommandBuffer cmd, uint32_t first, uint32_t count,
    const VkBuffer *bufs, const VkDeviceSize *offs) { }
static VKAPI_ATTR void VKAPI_CALL ttvk_CmdDrawIndirectByteCountEXT(VkCommandBuffer cmd, uint32_t instances, uint32_t first,
    VkBuffer buf, VkDeviceSize off, uint32_t counter_off, uint32_t stride) { }
static VKAPI_ATTR void VKAPI_CALL ttvk_CmdBeginQueryIndexedEXT(VkCommandBuffer cmd, VkQueryPool pool, uint32_t q,
    VkQueryControlFlags flags, uint32_t index);
static VKAPI_ATTR void VKAPI_CALL ttvk_CmdEndQueryIndexedEXT(VkCommandBuffer cmd, VkQueryPool pool, uint32_t q, uint32_t index);

/* command buffers -> device, filled by ttvk_bc.c (which tracks command buffers) */
extern ttvk_device *ttvk_bc_device_of_cmd(VkCommandBuffer cmd);
static ttvk_device *g_last_device;

static ttvk_device *device_of_cmd(VkCommandBuffer cmd)
{
    ttvk_device *dev = ttvk_bc_device_of_cmd(cmd);
    if (dev) return dev;
    if (g_last_device && ttvk_map_get(&ttvk_devices, HKEY(g_last_device->handle)) == g_last_device) return g_last_device;
    /* only one device in practice: use any */
    pthread_mutex_lock(&ttvk_devices.lock);
    for (size_t i = 0; i < ttvk_devices.cap; i++)
        if (ttvk_devices.keys[i]) { dev = ttvk_devices.vals[i]; break; }
    pthread_mutex_unlock(&ttvk_devices.lock);
    g_last_device = dev;
    return dev;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdBeginQueryIndexedEXT(VkCommandBuffer cmd, VkQueryPool pool, uint32_t q,
    VkQueryControlFlags flags, uint32_t index)
{
    ttvk_device *dev = device_of_cmd(cmd);
    if (dev && index == 0) dev->CmdBeginQuery(cmd, pool, q, flags);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdEndQueryIndexedEXT(VkCommandBuffer cmd, VkQueryPool pool, uint32_t q, uint32_t index)
{
    ttvk_device *dev = device_of_cmd(cmd);
    if (dev && index == 0) dev->CmdEndQuery(cmd, pool, q);
}

static const struct { const char *name; PFN_vkVoidFunction fn; } tf_procs[] = {
    { "vkCmdBindTransformFeedbackBuffersEXT", (PFN_vkVoidFunction)ttvk_CmdBindTransformFeedbackBuffersEXT },
    { "vkCmdBeginTransformFeedbackEXT", (PFN_vkVoidFunction)ttvk_CmdBeginTransformFeedbackEXT },
    { "vkCmdEndTransformFeedbackEXT", (PFN_vkVoidFunction)ttvk_CmdEndTransformFeedbackEXT },
    { "vkCmdDrawIndirectByteCountEXT", (PFN_vkVoidFunction)ttvk_CmdDrawIndirectByteCountEXT },
    { "vkCmdBeginQueryIndexedEXT", (PFN_vkVoidFunction)ttvk_CmdBeginQueryIndexedEXT },
    { "vkCmdEndQueryIndexedEXT", (PFN_vkVoidFunction)ttvk_CmdEndQueryIndexedEXT },
};

/* ================================================================== proc address tables */

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ttvk_GetDeviceProcAddr(VkDevice device, const char *name);

typedef struct { const char *name; PFN_vkVoidFunction fn; } proc_entry;
#define P(n, f) { n, (PFN_vkVoidFunction)f }

static const proc_entry global_procs[] = {
    P("vkCreateInstance", ttvk_CreateInstance),
    P("vkEnumerateInstanceExtensionProperties", ttvk_EnumerateInstanceExtensionProperties),
    P("vkEnumerateInstanceLayerProperties", ttvk_EnumerateInstanceLayerProperties),
    P("vkEnumerateInstanceVersion", ttvk_EnumerateInstanceVersion),
};

static const proc_entry instance_procs[] = {
    P("vkDestroyInstance", ttvk_DestroyInstance),
    P("vkEnumeratePhysicalDevices", ttvk_EnumeratePhysicalDevices),
    P("vkEnumeratePhysicalDeviceGroups", ttvk_EnumeratePhysicalDeviceGroups),
    P("vkEnumeratePhysicalDeviceGroupsKHR", ttvk_EnumeratePhysicalDeviceGroups),
    P("vkGetPhysicalDeviceFeatures", ttvk_GetPhysicalDeviceFeatures),
    P("vkGetPhysicalDeviceFeatures2", ttvk_GetPhysicalDeviceFeatures2),
    P("vkGetPhysicalDeviceFeatures2KHR", ttvk_GetPhysicalDeviceFeatures2),
    P("vkGetPhysicalDeviceProperties2", ttvk_GetPhysicalDeviceProperties2),
    P("vkGetPhysicalDeviceProperties2KHR", ttvk_GetPhysicalDeviceProperties2),
    P("vkGetPhysicalDeviceMemoryProperties", ttvk_GetPhysicalDeviceMemoryProperties),
    P("vkGetPhysicalDeviceMemoryProperties2", ttvk_GetPhysicalDeviceMemoryProperties2),
    P("vkGetPhysicalDeviceMemoryProperties2KHR", ttvk_GetPhysicalDeviceMemoryProperties2),
    P("vkGetPhysicalDeviceFormatProperties", ttvk_GetPhysicalDeviceFormatProperties),
    P("vkGetPhysicalDeviceFormatProperties2", ttvk_GetPhysicalDeviceFormatProperties2),
    P("vkGetPhysicalDeviceFormatProperties2KHR", ttvk_GetPhysicalDeviceFormatProperties2),
    P("vkGetPhysicalDeviceImageFormatProperties", ttvk_GetPhysicalDeviceImageFormatProperties),
    P("vkGetPhysicalDeviceImageFormatProperties2", ttvk_GetPhysicalDeviceImageFormatProperties2),
    P("vkGetPhysicalDeviceImageFormatProperties2KHR", ttvk_GetPhysicalDeviceImageFormatProperties2),
    P("vkEnumerateDeviceExtensionProperties", ttvk_EnumerateDeviceExtensionProperties),
    P("vkCreateDevice", ttvk_CreateDevice),
};

static const proc_entry device_procs[] = {
    P("vkGetDeviceProcAddr", ttvk_GetDeviceProcAddr),
    P("vkDestroyDevice", ttvk_DestroyDevice),
    P("vkGetDeviceQueue", ttvk_GetDeviceQueue),
    P("vkGetDeviceQueue2", ttvk_GetDeviceQueue2),
    P("vkCreateGraphicsPipelines", ttvk_CreateGraphicsPipelines),
    P("vkCmdSetViewport", ttvk_CmdSetViewport),
    P("vkCmdSetScissor", ttvk_CmdSetScissor),
    P("vkCmdSetDepthBias", ttvk_CmdSetDepthBias),
};
#undef P

static PFN_vkVoidFunction find_proc(const proc_entry *t, size_t n, const char *name)
{
    for (size_t i = 0; i < n; i++)
        if (!strcmp(t[i].name, name)) return t[i].fn;
    return NULL;
}

/* device-level functions TT Vulkan changes; NULL when the call can go straight to the driver */
static PFN_vkVoidFunction device_proc(ttvk_device *dev, const char *name)
{
    PFN_vkVoidFunction fn = find_proc(device_procs, TTVK_ARRAY_SIZE(device_procs), name);
    if (fn) {
        if (dev && !dev->sanitize && (!strcmp(name, "vkCreateGraphicsPipelines") || !strncmp(name, "vkCmdSet", 8)))
            return NULL;
        if (dev && dev->sanitize && !strncmp(name, "vkCmdSet", 8)) {
            if (!strcmp(name, "vkCmdSetDepthBias") ? dev->pd->feats.depthBiasClamp : dev->pd->feats.multiViewport)
                return NULL;
        }
        return fn;
    }
    if ((fn = ttvk_wsi_proc(name))) return fn;
    if (dev ? dev->pd->tf_ext_faked : g_any_tf_faked)
        for (size_t i = 0; i < TTVK_ARRAY_SIZE(tf_procs); i++)
            if (!strcmp(tf_procs[i].name, name)) return tf_procs[i].fn;
    if ((!dev || dev->emu_placed || dev->emu_map2 || dev->emu_bc) && (fn = ttvk_mem_proc(name))) return fn;
    if ((!dev || dev->emu_bc) && (fn = ttvk_bc_proc(name))) return fn;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ttvk_GetDeviceProcAddr(VkDevice device, const char *name)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!name) return NULL;
    PFN_vkVoidFunction fn = device_proc(dev, name);
    if (fn) return fn;
    if (!dev) return NULL;
    return dev->gdpa(device, name);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ttvk_GetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (!name || !real_ready()) return NULL;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)ttvk_GetInstanceProcAddr;
    PFN_vkVoidFunction fn = find_proc(global_procs, TTVK_ARRAY_SIZE(global_procs), name);
    if (fn) return fn;
    if (!instance) return g_real_gipa(NULL, name);
    if ((fn = find_proc(instance_procs, TTVK_ARRAY_SIZE(instance_procs), name))) return fn;
    if ((fn = device_proc(NULL, name))) return fn;
    ttvk_instance *inst = ttvk_map_get(&ttvk_instances, HKEY(instance));
    return inst ? inst->gipa(instance, name) : g_real_gipa(instance, name);
}

/* ================================================================== exported names */
/* Wine looks these up with dlsym(); a few Wine versions use more than vkGetInstanceProcAddr. */

TTVK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance i, const char *n)
{ return ttvk_GetInstanceProcAddr(i, n); }
TTVK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice d, const char *n)
{ return ttvk_GetDeviceProcAddr(d, n); }
TTVK_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo *c, const VkAllocationCallbacks *a, VkInstance *o)
{ return ttvk_CreateInstance(c, a, o); }
TTVK_EXPORT VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(VkInstance i, const VkAllocationCallbacks *a)
{ ttvk_DestroyInstance(i, a); }
TTVK_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char *l, uint32_t *c, VkExtensionProperties *p)
{ return ttvk_EnumerateInstanceExtensionProperties(l, c, p); }
TTVK_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t *c, VkLayerProperties *p)
{ return ttvk_EnumerateInstanceLayerProperties(c, p); }
TTVK_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t *v)
{ return ttvk_EnumerateInstanceVersion(v); }
TTVK_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkEnumeratePhysicalDevices(VkInstance i, uint32_t *c, VkPhysicalDevice *p)
{ return ttvk_EnumeratePhysicalDevices(i, c, p); }
TTVK_EXPORT VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *m)
{ ttvk_GetPhysicalDeviceMemoryProperties(p, m); }
TTVK_EXPORT VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties2KHR(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties2 *m)
{ ttvk_GetPhysicalDeviceMemoryProperties2(p, m); }
TTVK_EXPORT VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties2KHR(VkPhysicalDevice p, VkPhysicalDeviceProperties2 *m)
{ ttvk_GetPhysicalDeviceProperties2(p, m); }
