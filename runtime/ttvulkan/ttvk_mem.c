/*
 * TT Vulkan - VK_EXT_map_memory_placed for drivers without it.
 *
 * 32-bit Windows games can only use memory below 4 GB. Wine picks such an
 * address and asks Vulkan to put a memory map exactly there. The driver maps
 * the memory wherever it likes; TT Vulkan then makes the same memory appear at
 * Wine's address: either by mapping the driver's memory file a second time
 * there, or by moving the driver's map there (and back when unmapped).
 *
 * Copyright (c) 2026 Top Tutorials. MIT License.
 */
#define _GNU_SOURCE
#include "ttvk.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PLACE_NONE, PLACE_DUP, PLACE_MOVE };

typedef struct mem_rec {
    VkDeviceSize size;
    uint32_t type;
    void *app_ptr;        /* what the program got from vkMapMemory (for BC decoding) */
    VkDeviceSize app_offset;
    void *driver_ptr;     /* the driver's own map */
    void *placed;
    size_t placed_len;
    int method;
} mem_rec;

static ttvk_map g_mems = TTVK_MAP_INIT;
static int g_method_ok[3];

void *ttvk_mem_app_pointer(VkDeviceMemory mem, VkDeviceSize *map_offset, VkDeviceSize *size)
{
    mem_rec *m = ttvk_map_get(&g_mems, HKEY(mem));
    if (!m) return NULL;
    if (map_offset) *map_offset = m->app_offset;
    if (size) *size = m->size;
    return m->app_ptr;
}

bool ttvk_mem_host_visible(ttvk_device *dev, VkDeviceMemory mem)
{
    mem_rec *m = ttvk_map_get(&g_mems, HKEY(mem));
    if (!m || m->type >= dev->pd->mem.memoryTypeCount) return false;
    return (dev->pd->mem.memoryTypes[m->type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
}

static size_t page_size(void)
{
    static size_t ps;
    if (!ps) ps = (size_t)sysconf(_SC_PAGESIZE);
    return ps ? ps : 4096;
}

void ttvk_mem_fill_features(ttvk_pdev *pd, void *chain)
{
    (void)pd;
    for (VkBaseOutStructure *s = chain; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT) {
            VkPhysicalDeviceMapMemoryPlacedFeaturesEXT *f = (void *)s;
            f->memoryMapPlaced = VK_TRUE;
            f->memoryMapRangePlaced = VK_FALSE;
            f->memoryUnmapReserve = VK_TRUE;
        }
    }
}

void ttvk_mem_fill_properties(ttvk_pdev *pd, void *chain)
{
    (void)pd;
    for (VkBaseOutStructure *s = chain; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT)
            ((VkPhysicalDeviceMapMemoryPlacedPropertiesEXT *)s)->minPlacedMemoryMapAlignment = page_size();
    }
}

/* ---------------------------------------------------------------- finding the driver's map */

typedef struct map_info {
    uintptr_t start, end;
    uint64_t offset;
    unsigned long inode;
    bool shared;
    char path[256];
} map_info;

static bool find_map(void *addr, map_info *out)
{
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return false;
    char line[512];
    bool found = false;
    uintptr_t a = (uintptr_t)addr;
    while (fgets(line, sizeof(line), f)) {
        unsigned long s, e, ino;
        unsigned long long off;
        char perms[8] = "", dev[16] = "";
        int pos = 0;
        if (sscanf(line, "%lx-%lx %7s %llx %15s %lu %n", &s, &e, perms, &off, dev, &ino, &pos) < 6) continue;
        if (a < s || a >= e) continue;
        out->start = s;
        out->end = e;
        out->offset = off;
        out->inode = ino;
        out->shared = perms[3] == 's';
        char *p = line + pos;
        while (*p == ' ') p++;
        size_t n = strcspn(p, "\n");
        if (n >= sizeof(out->path)) n = sizeof(out->path) - 1;
        memcpy(out->path, p, n);
        out->path[n] = 0;
        /* an fd whose file was unlinked (common for anonymous shared memory,
         * e.g. memfd) still shows its original name, plus this kernel-added
         * suffix; strip it so the /proc/self/fd readlink comparison in
         * find_fd() still matches. */
        static const char deleted[] = " (deleted)";
        size_t dn = sizeof(deleted) - 1;
        if (n >= dn && !memcmp(out->path + n - dn, deleted, dn))
            out->path[n - dn] = 0;
        found = true;
        break;
    }
    fclose(f);
    return found;
}

/* names /proc/self/maps uses for mappings that are never backed by a
 * reopenable file descriptor; anything else (including an anonymous shared
 * mapping named by prctl(PR_SET_VMA), like "[anon:mali_gpu_mem]" from a GPU
 * driver) is still worth asking find_fd() about. */
static bool is_unbackable(const char *path)
{
    static const char *const names[] = {
        "[stack]", "[heap]", "[vdso]", "[vvar]", "[vsyscall]", "[vectors]",
    };
    if (!strncmp(path, "[stack:", 7)) return true;
    for (size_t i = 0; i < TTVK_ARRAY_SIZE(names); i++)
        if (!strcmp(path, names[i])) return true;
    return false;
}

static int find_fd(const map_info *mi)
{
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    struct dirent *de;
    int found = -1;
    while ((de = readdir(d))) {
        int fd = atoi(de->d_name);
        if (de->d_name[0] < '0' || de->d_name[0] > '9' || fd == dirfd(d)) continue;
        struct stat st;
        if (fstat(fd, &st) == 0 && (unsigned long)st.st_ino == mi->inode) {
            char link[64], target[256];
            snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
            ssize_t n = readlink(link, target, sizeof(target) - 1);
            if (n > 0) {
                target[n] = 0;
                if (!strcmp(target, mi->path)) { found = fd; break; }
            }
        }
    }
    closedir(d);
    return found;
}

/* both addresses show the same memory? (writes one byte through one, reads the other) */
static bool same_memory(volatile uint8_t *a, volatile uint8_t *b)
{
    uint8_t old = a[0];
    a[0] = (uint8_t)(old ^ 0x5a);
    __sync_synchronize();
    bool ok = b[0] == (uint8_t)(old ^ 0x5a);
    a[0] = old;
    __sync_synchronize();
    return ok;
}

/* why the two placement methods below did not work, for the one-time
 * diagnostic in map_common() if neither succeeds. errno is unreliable once
 * several syscalls ran after the one that actually failed, so each method
 * records its own at the point of failure. */
typedef struct place_diag {
    bool map_found, shared, unbackable;
    char path[256];
    bool fd_found;
    int mmap_errno;      /* place_dup's mmap, 0 if never reached */
    int mremap_errno;    /* place_move's mremap, 0 if never reached */
} place_diag;

static bool place_dup(void *driver, void *placed, size_t len, place_diag *d)
{
    map_info mi;
    if (!find_map(driver, &mi)) return false;
    d->map_found = true;
    d->shared = mi.shared;
    memcpy(d->path, mi.path, sizeof(d->path));
    if (!mi.shared) return false;
    d->unbackable = !mi.path[0] || is_unbackable(mi.path);
    if (d->unbackable) return false;
    if ((uintptr_t)driver + len > mi.end) return false;
    int fd = find_fd(&mi);
    if (fd < 0) return false;
    d->fd_found = true;
    off_t off = (off_t)(mi.offset + ((uintptr_t)driver - mi.start));
    void *p = mmap(placed, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, off);
    if (p != placed) { d->mmap_errno = errno; return false; }
    if (!same_memory(placed, driver)) {
        mmap(placed, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
        d->mmap_errno = -1;   /* mapped, but the two addresses see different memory */
        return false;
    }
    return true;
}

static bool place_move(void *driver, void *placed, size_t len, place_diag *d)
{
    void *p = mremap(driver, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, placed);
    if (p != placed) { d->mremap_errno = errno; return false; }
    /* keep the old address range reserved so it can come back on unmap */
    mmap(driver, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    return true;
}

static void reserve(void *addr, size_t len)
{
    mmap(addr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
}

/* undoes a placed map; afterwards the placed range is reserved (VK_MEMORY_UNMAP_RESERVE_BIT_EXT) */
static void unplace(mem_rec *m)
{
    if (m->method == PLACE_MOVE)
        mremap(m->placed, m->placed_len, m->placed_len, MREMAP_MAYMOVE | MREMAP_FIXED, m->driver_ptr);
    if (m->method != PLACE_NONE) reserve(m->placed, m->placed_len);
    m->method = PLACE_NONE;
    m->placed = NULL;
}

/* place_dup()/place_move() scan and change the process's own address space
 * (/proc/self/maps, /proc/self/fd, mmap, mremap) to find and alias the
 * driver's GPU memory; DXVK allocates and maps memory from several threads
 * at once (its submit and queue worker threads among them), and two such
 * scans running at the same time could see each other's half-finished
 * mmap/munmap calls, so every placement and un-placement is serialized
 * through this lock. */
static pthread_mutex_t g_place_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---------------------------------------------------------------- intercepted calls */

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *ai,
    const VkAllocationCallbacks *alloc, VkDeviceMemory *out)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = dev->AllocateMemory(device, ai, alloc, out);
    if (r == VK_SUCCESS) {
        mem_rec *m = calloc(1, sizeof(*m));
        if (m) {
            m->size = ai->allocationSize;
            m->type = ai->memoryTypeIndex;
            ttvk_map_put(&g_mems, HKEY(*out), m);
        }
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_FreeMemory(VkDevice device, VkDeviceMemory mem, const VkAllocationCallbacks *alloc)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return;
    mem_rec *m = ttvk_map_take(&g_mems, HKEY(mem));
    if (m && m->method != PLACE_NONE) {
        pthread_mutex_lock(&g_place_lock);
        unplace(m);
        pthread_mutex_unlock(&g_place_lock);
    }
    free(m);
    dev->FreeMemory(device, mem, alloc);
}

static VkResult map_common(ttvk_device *dev, const VkMemoryMapInfoKHR *info, void **data)
{
    mem_rec *m = ttvk_map_get(&g_mems, HKEY(info->memory));
    const VkMemoryMapPlacedInfoEXT *pi = ttvk_find_struct(info->pNext, VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT);
    bool placed = dev->emu_placed && (info->flags & VK_MEMORY_MAP_PLACED_BIT_EXT) && pi && pi->pPlacedAddress;
    VkResult r;

    if (!placed) {
        if (dev->MapMemory2KHR && !dev->emu_map2) {
            VkMemoryMapInfoKHR copy = *info;
            if (dev->emu_placed) copy.flags &= ~VK_MEMORY_MAP_PLACED_BIT_EXT;
            r = dev->MapMemory2KHR(dev->handle, &copy, data);
        } else {
            r = dev->MapMemory(dev->handle, info->memory, info->offset, info->size,
                               info->flags & ~VK_MEMORY_MAP_PLACED_BIT_EXT, data);
        }
        if (r == VK_SUCCESS && m) { m->app_ptr = *data; m->app_offset = info->offset; }
        return r;
    }

    void *driver = NULL;
    r = dev->MapMemory(dev->handle, info->memory, 0, VK_WHOLE_SIZE, 0, &driver);
    if (r != VK_SUCCESS) return r;
    if (!m) {
        dev->UnmapMemory(dev->handle, info->memory);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    size_t ps = page_size();
    size_t len = (size_t)((m->size + ps - 1) & ~(VkDeviceSize)(ps - 1));
    void *target = pi->pPlacedAddress;
    if (((uintptr_t)driver & (ps - 1)) || ((uintptr_t)target & (ps - 1))) {
        TTVK_ONCE("a memory map is not page aligned; 32-bit games cannot use it");
        dev->UnmapMemory(dev->handle, info->memory);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    int method = PLACE_NONE;
    place_diag diag = { 0 };
    int force = ttvk_env_int("TTVK_PLACE_METHOD", 0);
    pthread_mutex_lock(&g_place_lock);
    if (force != PLACE_MOVE && place_dup(driver, target, len, &diag)) method = PLACE_DUP;
    else if (force != PLACE_DUP && place_move(driver, target, len, &diag)) method = PLACE_MOVE;
    /* place_dup() leaves the driver's own mapping untouched (duplicating a
     * shared mapping doesn't disturb the original), but once "target" is a
     * working alias for the same physical memory there is no reason to also
     * keep "driver" mapped: it is never read through again (unplace() only
     * uses it to move the mapping back for PLACE_MOVE), and leaving it
     * resident doubles this allocation's RSS/PSS for as long as it stays
     * mapped. place_move() already replaces "driver" with a PROT_NONE
     * reservation itself, so this only applies to PLACE_DUP. */
    if (method == PLACE_DUP) munmap(driver, len);
    pthread_mutex_unlock(&g_place_lock);
    if (method == PLACE_NONE) {
        TTVK_ONCE("could not place GPU memory below 4 GB; 32-bit games may fail "
                  "(driver map: %s, region '%s', fd %s; dup mmap errno=%d %s; move mremap errno=%d %s)",
                  !diag.map_found ? "not found" : diag.shared ? "shared" : "private",
                  diag.path[0] ? diag.path : "<none>",
                  diag.unbackable ? "skipped" : diag.fd_found ? "found" : "not found",
                  diag.mmap_errno, diag.mmap_errno > 0 ? strerror(diag.mmap_errno) : "-",
                  diag.mremap_errno, diag.mremap_errno > 0 ? strerror(diag.mremap_errno) : "-");
        dev->UnmapMemory(dev->handle, info->memory);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    if (!__atomic_exchange_n(&g_method_ok[method], 1, __ATOMIC_RELAXED))
        TTVK_INFO("32-bit memory maps work (%s)", method == PLACE_DUP ? "second map" : "moved map");
    m->driver_ptr = method == PLACE_DUP ? NULL : driver;
    m->placed = target;
    m->placed_len = len;
    m->method = method;
    m->app_ptr = target;
    m->app_offset = 0;
    *data = target;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_MapMemory2KHR(VkDevice device, const VkMemoryMapInfoKHR *info, void **data)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    return map_common(dev, info, data);
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_MapMemory(VkDevice device, VkDeviceMemory mem, VkDeviceSize offset,
    VkDeviceSize size, VkMemoryMapFlags flags, void **data)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = dev->MapMemory(device, mem, offset, size, flags, data);
    mem_rec *m = ttvk_map_get(&g_mems, HKEY(mem));
    if (r == VK_SUCCESS && m) { m->app_ptr = *data; m->app_offset = offset; }
    return r;
}

static void unmap_common(ttvk_device *dev, VkDeviceMemory mem, VkMemoryUnmapFlagsKHR flags, const void *pnext)
{
    mem_rec *m = ttvk_map_get(&g_mems, HKEY(mem));
    if (m) {
        if (m->method != PLACE_NONE) {
            void *placed = m->placed;
            size_t len = m->placed_len;
            pthread_mutex_lock(&g_place_lock);
            unplace(m);
            if (!(flags & VK_MEMORY_UNMAP_RESERVE_BIT_EXT)) munmap(placed, len);
            pthread_mutex_unlock(&g_place_lock);
            flags &= ~VK_MEMORY_UNMAP_RESERVE_BIT_EXT;
        }
        m->app_ptr = NULL;
    }
    if (dev->UnmapMemory2KHR && !dev->emu_map2) {
        VkMemoryUnmapInfoKHR ui = { VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, pnext };
        ui.memory = mem;
        ui.flags = dev->emu_placed ? (flags & ~VK_MEMORY_UNMAP_RESERVE_BIT_EXT) : flags;
        dev->UnmapMemory2KHR(dev->handle, &ui);
    } else {
        dev->UnmapMemory(dev->handle, mem);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL ttvk_UnmapMemory2KHR(VkDevice device, const VkMemoryUnmapInfoKHR *info)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return VK_ERROR_INITIALIZATION_FAILED;
    unmap_common(dev, info->memory, info->flags, info->pNext);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL ttvk_UnmapMemory(VkDevice device, VkDeviceMemory mem)
{
    ttvk_device *dev = ttvk_device_get(device);
    if (!dev) return;
    mem_rec *m = ttvk_map_get(&g_mems, HKEY(mem));
    if (m && m->method != PLACE_NONE) { unmap_common(dev, mem, 0, NULL); return; }
    if (m) m->app_ptr = NULL;
    dev->UnmapMemory(device, mem);
}

PFN_vkVoidFunction ttvk_mem_proc(const char *name)
{
    static const struct { const char *n; PFN_vkVoidFunction f; } t[] = {
        { "vkAllocateMemory", (PFN_vkVoidFunction)ttvk_AllocateMemory },
        { "vkFreeMemory", (PFN_vkVoidFunction)ttvk_FreeMemory },
        { "vkMapMemory", (PFN_vkVoidFunction)ttvk_MapMemory },
        { "vkMapMemory2KHR", (PFN_vkVoidFunction)ttvk_MapMemory2KHR },
        { "vkMapMemory2", (PFN_vkVoidFunction)ttvk_MapMemory2KHR },
        { "vkUnmapMemory", (PFN_vkVoidFunction)ttvk_UnmapMemory },
        { "vkUnmapMemory2KHR", (PFN_vkVoidFunction)ttvk_UnmapMemory2KHR },
        { "vkUnmapMemory2", (PFN_vkVoidFunction)ttvk_UnmapMemory2KHR },
    };
    for (size_t i = 0; i < TTVK_ARRAY_SIZE(t); i++)
        if (!strcmp(t[i].n, name)) return t[i].f;
    return NULL;
}
