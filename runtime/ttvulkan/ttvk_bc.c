/*
 * TT Vulkan - BC (DXT) textures on GPUs without them.
 *
 * Windows games store most textures in BC formats. Phone GPUs such as Arm Mali
 * cannot read them. TT Vulkan reports the BC formats as supported, creates the
 * textures in a plain format instead (RGBA8, R8, RG8 or RGBA16F) and, when a
 * game uploads BC data from a buffer, decodes it on the CPU right before the
 * GPU work is sent (vkQueueSubmit) and copies the decoded pixels instead.
 *
 * Decoding uses bcdec by Sergii Kudlai (MIT or Unlicense, see bcdec-LICENSE.txt).
 *
 * Copyright (c) 2026 Top Tutorials. MIT License.
 */
#define _GNU_SOURCE
#include "ttvk.h"

#include <stdlib.h>
#include <string.h>

#pragma GCC diagnostic ignored "-Wunused-function"
#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE
#include "bcdec.h"

void *ttvk_mem_app_pointer(VkDeviceMemory mem, VkDeviceSize *map_offset, VkDeviceSize *size);
bool ttvk_mem_host_visible(ttvk_device *dev, VkDeviceMemory mem);

enum {
    K_BC1_RGB = 1, K_BC1_RGBA, K_BC2, K_BC3, K_BC4U, K_BC4S, K_BC5U, K_BC5S, K_BC6U, K_BC6S, K_BC7
};

typedef struct bc_fmt {
    VkFormat bc, sub;
    int kind, block_bytes, texel_bytes;
} bc_fmt;

static const bc_fmt bc_formats[] = {
    { VK_FORMAT_BC1_RGB_UNORM_BLOCK,  VK_FORMAT_R8G8B8A8_UNORM, K_BC1_RGB, 8, 4 },
    { VK_FORMAT_BC1_RGB_SRGB_BLOCK,   VK_FORMAT_R8G8B8A8_SRGB,  K_BC1_RGB, 8, 4 },
    { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_R8G8B8A8_UNORM, K_BC1_RGBA, 8, 4 },
    { VK_FORMAT_BC1_RGBA_SRGB_BLOCK,  VK_FORMAT_R8G8B8A8_SRGB,  K_BC1_RGBA, 8, 4 },
    { VK_FORMAT_BC2_UNORM_BLOCK,      VK_FORMAT_R8G8B8A8_UNORM, K_BC2, 16, 4 },
    { VK_FORMAT_BC2_SRGB_BLOCK,       VK_FORMAT_R8G8B8A8_SRGB,  K_BC2, 16, 4 },
    { VK_FORMAT_BC3_UNORM_BLOCK,      VK_FORMAT_R8G8B8A8_UNORM, K_BC3, 16, 4 },
    { VK_FORMAT_BC3_SRGB_BLOCK,       VK_FORMAT_R8G8B8A8_SRGB,  K_BC3, 16, 4 },
    { VK_FORMAT_BC4_UNORM_BLOCK,      VK_FORMAT_R8_UNORM,       K_BC4U, 8, 1 },
    { VK_FORMAT_BC4_SNORM_BLOCK,      VK_FORMAT_R8_SNORM,       K_BC4S, 8, 1 },
    { VK_FORMAT_BC5_UNORM_BLOCK,      VK_FORMAT_R8G8_UNORM,     K_BC5U, 16, 2 },
    { VK_FORMAT_BC5_SNORM_BLOCK,      VK_FORMAT_R8G8_SNORM,     K_BC5S, 16, 2 },
    { VK_FORMAT_BC6H_UFLOAT_BLOCK,    VK_FORMAT_R16G16B16A16_SFLOAT, K_BC6U, 16, 8 },
    { VK_FORMAT_BC6H_SFLOAT_BLOCK,    VK_FORMAT_R16G16B16A16_SFLOAT, K_BC6S, 16, 8 },
    { VK_FORMAT_BC7_UNORM_BLOCK,      VK_FORMAT_R8G8B8A8_UNORM, K_BC7, 16, 4 },
    { VK_FORMAT_BC7_SRGB_BLOCK,       VK_FORMAT_R8G8B8A8_SRGB,  K_BC7, 16, 4 },
};

static const bc_fmt *bc_lookup(VkFormat f)
{
    if (f < VK_FORMAT_BC1_RGB_UNORM_BLOCK || f > VK_FORMAT_BC7_SRGB_BLOCK) return NULL;
    return &bc_formats[f - VK_FORMAT_BC1_RGB_UNORM_BLOCK];
}

bool ttvk_bc_substitute(VkFormat f, VkFormat *sub)
{
    const bc_fmt *b = bc_lookup(f);
    if (!b) return false;
    if (sub) *sub = b->sub;
    return true;
}

static const VkFormatFeatureFlags bc_features =
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT;

void ttvk_bc_format_properties(ttvk_pdev *pd, VkFormat f, VkFormatProperties *out)
{
    const bc_fmt *b = bc_lookup(f);
    VkFormatProperties p;
    pd->inst->GetPhysicalDeviceFormatProperties(pd->handle, b->sub, &p);
    out->linearTilingFeatures = 0;
    out->optimalTilingFeatures = p.optimalTilingFeatures & bc_features;
    out->bufferFeatures = 0;
}

VkResult ttvk_bc_image_format_properties(ttvk_pdev *pd, VkFormat f, VkImageType type, VkImageTiling tiling,
                                         VkImageUsageFlags usage, VkImageCreateFlags flags,
                                         VkImageFormatProperties *out)
{
    const bc_fmt *b = bc_lookup(f);
    memset(out, 0, sizeof(*out));
    if (tiling != VK_IMAGE_TILING_OPTIMAL) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (usage & ~(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    flags &= ~(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT);
    VkResult r = pd->inst->GetPhysicalDeviceImageFormatProperties(pd->handle, b->sub, type, tiling, usage, flags, out);
    if (r == VK_SUCCESS) out->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    return r;
}

/* ================================================================== records */

typedef struct bc_image {
    const bc_fmt *fmt;
} bc_image;

typedef struct buf_rec {
    VkDeviceMemory mem;
    VkDeviceSize offset;
} buf_rec;

typedef struct pending {
    const bc_fmt *fmt;
    VkBuffer src;
    VkBufferImageCopy region;
    uint8_t *dst;
    ttvk_chunk *chunk;
    VkDeviceSize dst_offset, dst_size;
} pending;

typedef struct cmd_rec {
    ttvk_device *dev;
    VkCommandPool pool;
    pthread_mutex_t lock;
    pending *p;
    size_t np, cap;
    ttvk_chunk *chunks;      /* staging memory owned by this command buffer, newest first */
} cmd_rec;

typedef struct pool_rec {
    VkCommandBuffer *cmds;
    size_t n, cap;
} pool_rec;

static ttvk_map g_images = TTVK_MAP_INIT, g_bufs = TTVK_MAP_INIT, g_cmds = TTVK_MAP_INIT, g_pools = TTVK_MAP_INIT;
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;

ttvk_device *ttvk_bc_device_of_cmd(VkCommandBuffer cmd)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    return c ? c->dev : NULL;
}

/* ================================================================== staging memory */

#define CHUNK_MIN (8u << 20)

static void chunk_destroy(ttvk_device *dev, ttvk_chunk *c)
{
    if (c->ptr) dev->UnmapMemory(dev->handle, c->mem);
    if (c->buf) dev->DestroyBuffer(dev->handle, c->buf, NULL);
    if (c->mem) dev->FreeMemory(dev->handle, c->mem, NULL);
    free(c);
}

static ttvk_chunk *chunk_create(ttvk_device *dev, VkDeviceSize size)
{
    ttvk_chunk *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (dev->CreateBuffer(dev->handle, &bi, NULL, &c->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements req;
    dev->GetBufferMemoryRequirements(dev->handle, c->buf, &req);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = ttvk_find_memory_type(dev->pd, req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    if (ai.memoryTypeIndex == UINT32_MAX)
        ai.memoryTypeIndex = ttvk_find_memory_type(dev->pd, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
    if (ai.memoryTypeIndex == UINT32_MAX) goto fail;
    c->coherent = (dev->pd->mem.memoryTypes[ai.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    if (dev->AllocateMemory(dev->handle, &ai, NULL, &c->mem) != VK_SUCCESS) goto fail;
    if (dev->BindBufferMemory(dev->handle, c->buf, c->mem, 0) != VK_SUCCESS) goto fail;
    void *p = NULL;
    if (dev->MapMemory(dev->handle, c->mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) goto fail;
    c->ptr = p;
    c->size = size;
    c->atom = dev->pd->props.limits.nonCoherentAtomSize ? dev->pd->props.limits.nonCoherentAtomSize : 1;
    return c;
fail:
    TTVK_ONCE("could not get memory for decoded textures");
    chunk_destroy(dev, c);
    return NULL;
}

/* space for decoded pixels inside the command buffer's staging memory */
static ttvk_chunk *staging_alloc(cmd_rec *c, VkDeviceSize size, VkDeviceSize *offset)
{
    ttvk_device *dev = c->dev;
    VkDeviceSize align = 16;
    ttvk_chunk *k = c->chunks;
    if (k) {
        VkDeviceSize off = (k->used + align - 1) & ~(align - 1);
        if (off + size <= k->size) { k->used = off + size; *offset = off; return k; }
    }
    /* a free chunk that is big enough */
    pthread_mutex_lock(&dev->lock);
    ttvk_chunk **pp = &dev->free_chunks;
    for (; *pp; pp = &(*pp)->next) if ((*pp)->size >= size) break;
    k = *pp;
    if (k) { *pp = k->next; dev->free_count--; }
    pthread_mutex_unlock(&dev->lock);
    if (!k) {
        VkDeviceSize want = size < CHUNK_MIN ? CHUNK_MIN : ((size + (1u << 20) - 1) & ~(VkDeviceSize)((1u << 20) - 1));
        k = chunk_create(dev, want);
        if (!k) return NULL;
    }
    k->used = size;
    k->next = c->chunks;
    c->chunks = k;
    *offset = 0;
    return k;
}

static void staging_release(cmd_rec *c)
{
    ttvk_device *dev = c->dev;
    ttvk_chunk *k = c->chunks;
    c->chunks = NULL;
    while (k) {
        ttvk_chunk *next = k->next;
        k->used = 0;
        pthread_mutex_lock(&dev->lock);
        if (dev->free_count < 6) {
            k->next = dev->free_chunks;
            dev->free_chunks = k;
            dev->free_count++;
            k = NULL;
        }
        pthread_mutex_unlock(&dev->lock);
        if (k) chunk_destroy(dev, k);
        k = next;
    }
}

static void cmd_reset(cmd_rec *c)
{
    pthread_mutex_lock(&c->lock);
    c->np = 0;
    staging_release(c);
    pthread_mutex_unlock(&c->lock);
}

static void cmd_free(cmd_rec *c)
{
    cmd_reset(c);
    pthread_mutex_destroy(&c->lock);
    free(c->p);
    free(c);
}

void ttvk_bc_device_destroyed(ttvk_device *dev)
{
    /* command buffers of this device die with it */
    pthread_mutex_lock(&g_cmds.lock);
    size_t cap = g_cmds.cap;
    uint64_t *keys = cap ? malloc(cap * sizeof(*keys)) : NULL;
    size_t n = 0;
    for (size_t i = 0; i < cap && keys; i++)
        if (g_cmds.keys[i] && ((cmd_rec *)g_cmds.vals[i])->dev == dev) keys[n++] = g_cmds.keys[i];
    pthread_mutex_unlock(&g_cmds.lock);
    for (size_t i = 0; i < n; i++) {
        cmd_rec *c = ttvk_map_take(&g_cmds, keys[i]);
        if (c) cmd_free(c);
    }
    free(keys);
    while (dev->free_chunks) {
        ttvk_chunk *k = dev->free_chunks;
        dev->free_chunks = k->next;
        chunk_destroy(dev, k);
    }
    dev->free_count = 0;
}

/* ================================================================== decoding */

static void decode_block(const bc_fmt *f, const uint8_t *src, uint8_t *tmp)
{
    switch (f->kind) {
    case K_BC1_RGB:
        bcdec_bc1(src, tmp, 16);
        for (int i = 0; i < 16; i++) tmp[i * 4 + 3] = 255;
        break;
    case K_BC1_RGBA: bcdec_bc1(src, tmp, 16); break;
    case K_BC2: bcdec_bc2(src, tmp, 16); break;
    case K_BC3: bcdec_bc3(src, tmp, 16); break;
    case K_BC4U: bcdec_bc4(src, tmp, 4, 0); break;
    case K_BC4S: bcdec_bc4(src, tmp, 4, 1); break;
    case K_BC5U: bcdec_bc5(src, tmp, 8, 0); break;
    case K_BC5S: bcdec_bc5(src, tmp, 8, 1); break;
    case K_BC6U:
    case K_BC6S: {
        uint16_t rgb[16 * 3];
        bcdec_bc6h_half(src, rgb, 12, f->kind == K_BC6S);
        uint16_t *o = (uint16_t *)tmp;
        for (int i = 0; i < 16; i++) {
            o[i * 4 + 0] = rgb[i * 3 + 0];
            o[i * 4 + 1] = rgb[i * 3 + 1];
            o[i * 4 + 2] = rgb[i * 3 + 2];
            o[i * 4 + 3] = 0x3c00;   /* 1.0 */
        }
        break;
    }
    case K_BC7: bcdec_bc7(src, tmp, 16); break;
    }
}

/* decodes one copy region from BC blocks (src) into tightly packed pixels (dst) */
static void decode_region(const bc_fmt *f, const uint8_t *src, VkDeviceSize src_avail,
                          const VkBufferImageCopy *r, uint8_t *dst)
{
    uint32_t w = r->imageExtent.width, h = r->imageExtent.height;
    uint32_t slices = r->imageExtent.depth * r->imageSubresource.layerCount;
    uint32_t row_len = r->bufferRowLength ? r->bufferRowLength : w;
    uint32_t img_h = r->bufferImageHeight ? r->bufferImageHeight : h;
    size_t src_row = (size_t)((row_len + 3) / 4) * f->block_bytes;
    size_t src_slice = src_row * ((img_h + 3) / 4);
    size_t tb = (size_t)f->texel_bytes;
    size_t dst_row = (size_t)w * tb, dst_slice = dst_row * h;
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    _Alignas(16) uint8_t tmp[16 * 8];

    for (uint32_t s = 0; s < slices; s++) {
        const uint8_t *sb = src + s * src_slice;
        uint8_t *db = dst + s * dst_slice;
        for (uint32_t by = 0; by < bh; by++) {
            for (uint32_t bx = 0; bx < bw; bx++) {
                size_t so = (size_t)(sb - src) + by * src_row + (size_t)bx * f->block_bytes;
                if (so + (size_t)f->block_bytes > src_avail) {
                    memset(tmp, 0, sizeof(tmp));
                } else {
                    decode_block(f, src + so, tmp);
                }
                uint32_t x0 = bx * 4, y0 = by * 4;
                uint32_t cw = w - x0 < 4 ? w - x0 : 4, ch = h - y0 < 4 ? h - y0 : 4;
                for (uint32_t y = 0; y < ch; y++)
                    memcpy(db + (y0 + y) * dst_row + x0 * tb, tmp + y * 4 * tb, cw * tb);
            }
        }
    }
}

/* runs the decodes recorded in a command buffer; called right before it is submitted */
static void run_pending(cmd_rec *c)
{
    pthread_mutex_lock(&c->lock);
    ttvk_device *dev = c->dev;
    for (size_t i = 0; i < c->np; i++) {
        pending *p = &c->p[i];
        buf_rec *b = ttvk_map_get(&g_bufs, HKEY(p->src));
        const uint8_t *src = NULL;
        VkDeviceSize avail = 0;
        bool mapped_here = false;
        void *base = NULL;
        if (b) {
            VkDeviceSize map_off = 0, mem_size = 0;
            base = ttvk_mem_app_pointer(b->mem, &map_off, &mem_size);
            if (!base && ttvk_mem_host_visible(dev, b->mem) &&
                dev->MapMemory(dev->handle, b->mem, 0, VK_WHOLE_SIZE, 0, &base) == VK_SUCCESS) {
                mapped_here = true;
                map_off = 0;
            }
            if (base) {
                VkDeviceSize at = b->offset + p->region.bufferOffset;
                if (at >= map_off) {
                    src = (const uint8_t *)base + (at - map_off);
                    avail = mem_size > at ? mem_size - at : 0;
                    if (!mem_size) avail = (VkDeviceSize)-1;
                }
            }
        }
        if (src) {
            decode_region(p->fmt, src, avail, &p->region, p->dst);
        } else {
            TTVK_ONCE("a BC texture was filled by the GPU itself; it is shown empty");
            memset(p->dst, 0, (size_t)p->dst_size);
        }
        if (mapped_here) dev->UnmapMemory(dev->handle, b->mem);
        if (!p->chunk->coherent) {
            VkMappedMemoryRange mr = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
            mr.memory = p->chunk->mem;
            mr.offset = p->dst_offset & ~(p->chunk->atom - 1);
            mr.size = VK_WHOLE_SIZE;
            dev->FlushMappedMemoryRanges(dev->handle, 1, &mr);
        }
    }
    pthread_mutex_unlock(&c->lock);
}

/* ================================================================== images and views */

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_CreateImage(VkDevice device, const VkImageCreateInfo *ci,
    const VkAllocationCallbacks *alloc, VkImage *out)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    const bc_fmt *f = dev->emu_bc ? bc_lookup(ci->format) : NULL;
    if (!f) return dev->CreateImage(device, ci, alloc, out);

    VkImageCreateInfo n = *ci;
    n.format = f->sub;
    n.flags &= ~(VkImageCreateFlags)(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT);
    if (ci->flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT)
        TTVK_ONCE("a game views a BC texture as raw blocks; that view will look wrong");

    VkImageFormatListCreateInfo *fl = (void *)ttvk_find_struct(ci->pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
    const VkFormat *orig = fl ? fl->pViewFormats : NULL;
    VkFormat *tmp = NULL;
    if (fl && fl->viewFormatCount) {
        tmp = malloc(fl->viewFormatCount * sizeof(VkFormat));
        if (tmp) {
            for (uint32_t i = 0; i < fl->viewFormatCount; i++) {
                const bc_fmt *g = bc_lookup(orig[i]);
                tmp[i] = g ? g->sub : orig[i];
            }
            fl->pViewFormats = tmp;
        }
    }
    VkResult r = dev->CreateImage(device, &n, alloc, out);
    if (fl && tmp) fl->pViewFormats = orig;
    free(tmp);
    if (r == VK_SUCCESS) {
        bc_image *im = calloc(1, sizeof(*im));
        if (im) { im->fmt = f; ttvk_map_put(&g_images, HKEY(*out), im); }
        TTVK_ONCE("BC textures are being decoded by TT Vulkan");
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks *alloc)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return;
    free(ttvk_map_take(&g_images, HKEY(image)));
    dev->DestroyImage(device, image, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_CreateImageView(VkDevice device, const VkImageViewCreateInfo *ci,
    const VkAllocationCallbacks *alloc, VkImageView *out)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    bc_image *im = ttvk_map_get(&g_images, HKEY(ci->image));
    if (!im) return dev->CreateImageView(device, ci, alloc, out);
    VkImageViewCreateInfo n = *ci;
    const bc_fmt *f = bc_lookup(ci->format);
    n.format = f ? f->sub : im->fmt->sub;
    return dev->CreateImageView(device, &n, alloc, out);
}

/* ================================================================== buffers */

static void remember_buffer(VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off)
{
    buf_rec *b = ttvk_map_get(&g_bufs, HKEY(buf));
    if (!b) {
        b = calloc(1, sizeof(*b));
        if (!b) return;
        b->mem = mem;
        b->offset = off;
        ttvk_map_put(&g_bufs, HKEY(buf), b);
        return;
    }
    b->mem = mem;
    b->offset = off;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_BindBufferMemory(VkDevice device, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = dev->BindBufferMemory(device, buf, mem, off);
    if (r == VK_SUCCESS) remember_buffer(buf, mem, off);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_BindBufferMemory2(VkDevice device, uint32_t count, const VkBindBufferMemoryInfo *infos)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev || !dev->BindBufferMemory2) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = dev->BindBufferMemory2(device, count, infos);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < count; i++) remember_buffer(infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_DestroyBuffer(VkDevice device, VkBuffer buf, const VkAllocationCallbacks *alloc)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return;
    free(ttvk_map_take(&g_bufs, HKEY(buf)));
    dev->DestroyBuffer(device, buf, alloc);
}

/* ================================================================== command buffers */

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *ai,
    VkCommandBuffer *out)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = dev->AllocateCommandBuffers(device, ai, out);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&g_pool_lock);
    pool_rec *p = ttvk_map_get(&g_pools, HKEY(ai->commandPool));
    if (!p && (p = calloc(1, sizeof(*p)))) ttvk_map_put(&g_pools, HKEY(ai->commandPool), p);
    for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
        cmd_rec *c = calloc(1, sizeof(*c));
        if (!c) continue;
        c->dev = dev;
        c->pool = ai->commandPool;
        pthread_mutex_init(&c->lock, NULL);
        ttvk_map_put(&g_cmds, HKEY(out[i]), c);
        if (p) {
            if (p->n == p->cap) {
                size_t nc = p->cap ? p->cap * 2 : 16;
                VkCommandBuffer *nv = realloc(p->cmds, nc * sizeof(*nv));
                if (!nv) continue;
                p->cmds = nv;
                p->cap = nc;
            }
            p->cmds[p->n++] = out[i];
        }
    }
    pthread_mutex_unlock(&g_pool_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count,
    const VkCommandBuffer *cmds)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return;
    pthread_mutex_lock(&g_pool_lock);
    pool_rec *p = ttvk_map_get(&g_pools, HKEY(pool));
    for (uint32_t i = 0; i < count; i++) {
        if (!cmds[i]) continue;
        cmd_rec *c = ttvk_map_take(&g_cmds, HKEY(cmds[i]));
        if (c) cmd_free(c);
        if (p) {
            for (size_t j = 0; j < p->n; j++)
                if (p->cmds[j] == cmds[i]) { p->cmds[j] = p->cmds[--p->n]; break; }
        }
    }
    pthread_mutex_unlock(&g_pool_lock);
    dev->FreeCommandBuffers(device, pool, count, cmds);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_DestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks *alloc)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return;
    pthread_mutex_lock(&g_pool_lock);
    pool_rec *p = ttvk_map_take(&g_pools, HKEY(pool));
    if (p) {
        for (size_t j = 0; j < p->n; j++) {
            cmd_rec *c = ttvk_map_take(&g_cmds, HKEY(p->cmds[j]));
            if (c) cmd_free(c);
        }
        free(p->cmds);
        free(p);
    }
    pthread_mutex_unlock(&g_pool_lock);
    dev->DestroyCommandPool(device, pool, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_ResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&g_pool_lock);
    pool_rec *p = ttvk_map_get(&g_pools, HKEY(pool));
    if (p) {
        for (size_t j = 0; j < p->n; j++) {
            cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(p->cmds[j]));
            if (c) cmd_reset(c);
        }
    }
    pthread_mutex_unlock(&g_pool_lock);
    return dev->ResetCommandPool(device, pool, flags);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_BeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo *bi)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    if (!c) return VK_ERROR_INITIALIZATION_FAILED;
    cmd_reset(c);
    return c->dev->BeginCommandBuffer(cmd, bi);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_ResetCommandBuffer(VkCommandBuffer cmd, VkCommandBufferResetFlags flags)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    if (!c) return VK_ERROR_INITIALIZATION_FAILED;
    cmd_reset(c);
    return c->dev->ResetCommandBuffer(cmd, flags);
}

/* ================================================================== copies */

static bool add_pending(cmd_rec *c, const pending *p)
{
    if (c->np == c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 16;
        pending *nv = realloc(c->p, nc * sizeof(*nv));
        if (!nv) return false;
        c->p = nv;
        c->cap = nc;
    }
    c->p[c->np++] = *p;
    return true;
}

static void copy_to_bc_image(cmd_rec *c, VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout layout,
                             const bc_fmt *f, uint32_t count, const VkBufferImageCopy *regions)
{
    ttvk_device *dev = c->dev;
    pthread_mutex_lock(&c->lock);
    for (uint32_t i = 0; i < count; i++) {
        const VkBufferImageCopy *r = &regions[i];
        VkDeviceSize size = (VkDeviceSize)r->imageExtent.width * r->imageExtent.height * r->imageExtent.depth *
                            r->imageSubresource.layerCount * (VkDeviceSize)f->texel_bytes;
        if (!size) continue;
        VkDeviceSize off = 0;
        ttvk_chunk *k = staging_alloc(c, size, &off);
        if (!k) break;
        pending p = { f, src, *r, k->ptr + off, k, off, size };
        if (!add_pending(c, &p)) break;
        VkBufferImageCopy n = *r;
        n.bufferOffset = off;
        n.bufferRowLength = 0;
        n.bufferImageHeight = 0;
        dev->CmdCopyBufferToImage(cmd, k->buf, dst, layout, 1, &n);
    }
    pthread_mutex_unlock(&c->lock);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer src, VkImage dst,
    VkImageLayout layout, uint32_t count, const VkBufferImageCopy *regions)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    if (!c) return;
    bc_image *im = ttvk_map_get(&g_images, HKEY(dst));
    if (!im) { c->dev->CmdCopyBufferToImage(cmd, src, dst, layout, count, regions); return; }
    copy_to_bc_image(c, cmd, src, dst, layout, im->fmt, count, regions);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdCopyBufferToImage2(VkCommandBuffer cmd, const VkCopyBufferToImageInfo2 *info)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    if (!c) return;
    bc_image *im = ttvk_map_get(&g_images, HKEY(info->dstImage));
    if (!im) { c->dev->CmdCopyBufferToImage2(cmd, info); return; }
    for (uint32_t i = 0; i < info->regionCount; i++) {
        const VkBufferImageCopy2 *r2 = &info->pRegions[i];
        VkBufferImageCopy r = { r2->bufferOffset, r2->bufferRowLength, r2->bufferImageHeight,
                                r2->imageSubresource, r2->imageOffset, r2->imageExtent };
        copy_to_bc_image(c, cmd, info->srcBuffer, info->dstImage, info->dstImageLayout, im->fmt, 1, &r);
    }
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdCopyImageToBuffer(VkCommandBuffer cmd, VkImage src, VkImageLayout layout,
    VkBuffer dst, uint32_t count, const VkBufferImageCopy *regions)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    if (!c) return;
    if (ttvk_map_get(&g_images, HKEY(src))) {
        TTVK_ONCE("a game reads a BC texture back; this is not supported and is skipped");
        return;
    }
    c->dev->CmdCopyImageToBuffer(cmd, src, layout, dst, count, regions);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdCopyImageToBuffer2(VkCommandBuffer cmd, const VkCopyImageToBufferInfo2 *info)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    if (!c) return;
    if (ttvk_map_get(&g_images, HKEY(info->srcImage))) {
        TTVK_ONCE("a game reads a BC texture back; this is not supported and is skipped");
        return;
    }
    c->dev->CmdCopyImageToBuffer2(cmd, info);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdCopyImage(VkCommandBuffer cmd, VkImage src, VkImageLayout sl,
    VkImage dst, VkImageLayout dl, uint32_t count, const VkImageCopy *regions)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    if (!c) return;
    bool a = ttvk_map_get(&g_images, HKEY(src)) != NULL, b = ttvk_map_get(&g_images, HKEY(dst)) != NULL;
    if (a != b) {
        TTVK_ONCE("a game copies between a BC texture and raw blocks; this copy is skipped");
        return;
    }
    c->dev->CmdCopyImage(cmd, src, sl, dst, dl, count, regions);
}

static VKAPI_ATTR void VKAPI_CALL ttvk_CmdCopyImage2(VkCommandBuffer cmd, const VkCopyImageInfo2 *info)
{
    cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmd));
    if (!c) return;
    bool a = ttvk_map_get(&g_images, HKEY(info->srcImage)) != NULL, b = ttvk_map_get(&g_images, HKEY(info->dstImage)) != NULL;
    if (a != b) {
        TTVK_ONCE("a game copies between a BC texture and raw blocks; this copy is skipped");
        return;
    }
    c->dev->CmdCopyImage2(cmd, info);
}

/* ================================================================== submission */

static void prepare_cmds(uint32_t n, const VkCommandBuffer *cmds)
{
    for (uint32_t i = 0; i < n; i++) {
        cmd_rec *c = ttvk_map_get(&g_cmds, HKEY(cmds[i]));
        if (c && c->np) run_pending(c);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence)
{
    ttvk_queue *q = ttvk_queue_get(queue);
    if (!q) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; i < count; i++) prepare_cmds(submits[i].commandBufferCount, submits[i].pCommandBuffers);
    return q->dev->QueueSubmit(queue, count, submits, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence)
{
    ttvk_queue *q = ttvk_queue_get(queue);
    if (!q || !q->dev->QueueSubmit2) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; i < count; i++)
        for (uint32_t j = 0; j < submits[i].commandBufferInfoCount; j++)
            prepare_cmds(1, &submits[i].pCommandBufferInfos[j].commandBuffer);
    return q->dev->QueueSubmit2(queue, count, submits, fence);
}

PFN_vkVoidFunction ttvk_bc_proc(const char *name)
{
    static const struct { const char *n; PFN_vkVoidFunction f; } t[] = {
#define P(n) { "vk" #n, (PFN_vkVoidFunction)ttvk_##n }
        P(CreateImage), P(DestroyImage), P(CreateImageView), P(BindBufferMemory), P(BindBufferMemory2),
        { "vkBindBufferMemory2KHR", (PFN_vkVoidFunction)ttvk_BindBufferMemory2 },
        P(DestroyBuffer), P(AllocateCommandBuffers), P(FreeCommandBuffers), P(DestroyCommandPool),
        P(ResetCommandPool), P(BeginCommandBuffer), P(ResetCommandBuffer),
        P(CmdCopyBufferToImage), P(CmdCopyBufferToImage2),
        { "vkCmdCopyBufferToImage2KHR", (PFN_vkVoidFunction)ttvk_CmdCopyBufferToImage2 },
        P(CmdCopyImageToBuffer), P(CmdCopyImageToBuffer2),
        { "vkCmdCopyImageToBuffer2KHR", (PFN_vkVoidFunction)ttvk_CmdCopyImageToBuffer2 },
        P(CmdCopyImage), P(CmdCopyImage2),
        { "vkCmdCopyImage2KHR", (PFN_vkVoidFunction)ttvk_CmdCopyImage2 },
        P(QueueSubmit), P(QueueSubmit2),
        { "vkQueueSubmit2KHR", (PFN_vkVoidFunction)ttvk_QueueSubmit2 },
#undef P
    };
    for (size_t i = 0; i < TTVK_ARRAY_SIZE(t); i++)
        if (!strcmp(t[i].n, name)) return t[i].f;
    return NULL;
}
