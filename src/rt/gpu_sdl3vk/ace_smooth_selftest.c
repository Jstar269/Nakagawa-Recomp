/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * ace_smooth_selftest.c - Ace Mode's in-between frames on a headless Vulkan device. Links the pass
 * and the C library alone (invariant S1). Pictures are source-owned shapes on a noise floor.
 *
 *   between-moves   a shape 16 px further on in the new frame lands 8 px on in the in-between
 *   hud-exact       a corner that does not change keeps every byte, while the scene moves
 *   cut-holds       two unrelated pictures: the in-between is the old one, byte for byte
 *   held-is-new     the frame ace_smooth_held returns is the new frame, byte for byte
 *   previous-is-old the frame ace_smooth_previous returns is the one kept before the newest, byte
 *                   for byte; none before a second frame
 *   source-unread   the pass never writes the source image, and its result is another image
 *   no-predecessor  the first frame gives no in-between
 *   scales          the same scene at 2x render scale
 *   hud-list        the HUD box rules: small 2D boxes are HUD; a quarter screen, a box that samples
 *                   a render target, or too many boxes are not; a present hands its boxes on once;
 *                   the mask filled a word at a time is the same as one bit per pixel; a freed
 *                   target's boxes never reach the next target in its slot nor the counts, a target
 *                   never presented counts none, and a depth image no draw wrote is not handed on
 *   hud-edge        the scene right beside a HUD box is right with the mask (it is wrong without:
 *                   one end of every vector there is under the HUD), and the HUD keeps every byte
 *   depth-band      a band that matches the scene behind it in the old frame: only depth tells the
 *                   band's vector from the scene's at its edge; the depth image is only read
 *   aux-neutral     an empty mask gives the same bytes as no mask
 *   figure-kept     a figure that stands still while its pose changes stays whole: a plain
 *                   floor's vector never wipes out what both frames show
 *   figure-posed    a figure whose two poses hardly overlap is whole in the in-between, as the
 *                   old frame or the new: where the search can only guess, the in-between repeats
 *                   the old frame. A limit: a small fast shape near a guess stays where it was
 *   figure-textured the same figure on a textured floor, where a floor's vector fits only nearly
 *   motion-*        the motion measure (ace_smooth_motion): a pan is about halfway, the posed figure
 *                   is the old frame, still frames move nothing, the counters equal the CPU's at 1x
 *                   and 2x, the ring keeps the last 8, and an in-between that never ran is refused
 *   discard         a pass recorded and never submitted is undone: the held and previous frames,
 *                   the serial and pair counts are the last ones that ran, and the next pair uses them
 *   failed-create   on a wrapped device, each create failing in turn with its output poisoned: the
 *                   pass never destroys a failed create's (undefined) output
 *   pool-sizes      the descriptor pool holds every type the set layout has, for every set
 *   size-fail       a size whose images cannot be made is tried once, not on every present; a size
 *                   past the device's limit makes no image; a size that fits still works after them
 *
 * Exit 77 (SKIP) without a Vulkan loader or device; exit 1 when a device is there and cannot be made.
 */
#include "ace_smooth.h"
#include "ace_hud.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static int s_fail;
#define CHECK(cond, ...) do { \
        if (!(cond)) { s_fail = 1; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                       printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

typedef struct {
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    uint32_t family;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    VkBuffer xfer;
    VkDeviceMemory xfer_memory;
    uint32_t *map;
} Gpu;
static Gpu g;

typedef struct { VkImage image; VkDeviceMemory memory; } Source;

#define GPU_FN(name) static PFN_vk##name name
GPU_FN(CreateInstance); GPU_FN(DestroyInstance); GPU_FN(EnumeratePhysicalDevices);
GPU_FN(GetPhysicalDeviceQueueFamilyProperties); GPU_FN(GetPhysicalDeviceMemoryProperties);
GPU_FN(CreateDevice); GPU_FN(DestroyDevice); GPU_FN(GetDeviceProcAddr); GPU_FN(GetDeviceQueue);
GPU_FN(CreateCommandPool); GPU_FN(DestroyCommandPool); GPU_FN(AllocateCommandBuffers);
GPU_FN(CreateFence); GPU_FN(DestroyFence); GPU_FN(WaitForFences); GPU_FN(ResetFences);
GPU_FN(CreateImage); GPU_FN(DestroyImage); GPU_FN(GetImageMemoryRequirements);
GPU_FN(CreateBuffer); GPU_FN(DestroyBuffer); GPU_FN(GetBufferMemoryRequirements);
GPU_FN(AllocateMemory); GPU_FN(FreeMemory); GPU_FN(BindImageMemory); GPU_FN(BindBufferMemory);
GPU_FN(MapMemory); GPU_FN(BeginCommandBuffer); GPU_FN(EndCommandBuffer); GPU_FN(ResetCommandBuffer);
GPU_FN(CmdPipelineBarrier); GPU_FN(CmdCopyImageToBuffer); GPU_FN(CmdCopyBufferToImage);
GPU_FN(QueueSubmit); GPU_FN(DeviceWaitIdle);
#undef GPU_FN

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    GetPhysicalDeviceMemoryProperties(g.physical, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

#define XFER_BYTES (1024u * 544u * 4u)

static int gpu_open(char *why, size_t cap) {
#if defined(_WIN32)
    HMODULE lib = LoadLibraryA("vulkan-1.dll");
    if (lib) g.gipa = (PFN_vkGetInstanceProcAddr)(void (*)(void))GetProcAddress(lib, "vkGetInstanceProcAddr");
#elif defined(__APPLE__)
    static const char *const candidates[] = {
        "libvulkan.1.dylib",
        "libvulkan.dylib",
        "/opt/homebrew/lib/libvulkan.1.dylib",
        "/usr/local/lib/libvulkan.1.dylib",
        "libMoltenVK.dylib",
        "/opt/homebrew/lib/libMoltenVK.dylib",
    };
    void *lib = NULL;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]) && !lib; i++)
        lib = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    if (lib) *(void **)&g.gipa = dlsym(lib, "vkGetInstanceProcAddr");
#else
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (lib) *(void **)&g.gipa = dlsym(lib, "vkGetInstanceProcAddr");
#endif
    if (!g.gipa) { snprintf(why, cap, "no Vulkan loader"); return 0; }
    CreateInstance = (PFN_vkCreateInstance)g.gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "ace_smooth_selftest", 1, NULL, 0,
                              VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
#if defined(__APPLE__)
    /* Only macOS asks for portability drivers (MoltenVK is one); elsewhere it could list a translation
     * driver next to the real one (#3390). */
    PFN_vkEnumerateInstanceExtensionProperties enum_inst_ext =
        (PFN_vkEnumerateInstanceExtensionProperties)g.gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    const char *inst_ext[1];
    if (enum_inst_ext) {
        uint32_t nx = 0;
        VkExtensionProperties *xs = NULL;
        if (enum_inst_ext(NULL, &nx, NULL) == VK_SUCCESS && nx > 0 &&
            (xs = (VkExtensionProperties *)calloc(nx, sizeof *xs)) != NULL) {
            if (enum_inst_ext(NULL, &nx, xs) == VK_SUCCESS) {
                for (uint32_t i = 0; i < nx; i++) {
                    if (strcmp(xs[i].extensionName, "VK_KHR_portability_enumeration") == 0) {
                        inst_ext[0] = "VK_KHR_portability_enumeration";
                        ici.enabledExtensionCount = 1;
                        ici.ppEnabledExtensionNames = inst_ext;
                        ici.flags |= (VkInstanceCreateFlags)0x00000001u;
                        break;
                    }
                }
            }
            free(xs);
        }
    }
#endif
    if (!CreateInstance || CreateInstance(&ici, NULL, &g.instance) != VK_SUCCESS) {
        snprintf(why, cap, "no usable Vulkan driver");
        return 0;
    }
#define INST(name) name = (PFN_vk##name)g.gipa(g.instance, "vk" #name)
    INST(DestroyInstance); INST(EnumeratePhysicalDevices); INST(GetPhysicalDeviceQueueFamilyProperties);
    INST(GetPhysicalDeviceMemoryProperties); INST(CreateDevice); INST(GetDeviceProcAddr);
#undef INST
    VkPhysicalDevice devs[8];
    uint32_t nd = 8;
    if (EnumeratePhysicalDevices(g.instance, &nd, devs) < VK_SUCCESS || nd == 0) {
        snprintf(why, cap, "no Vulkan device");
        return 0;
    }
    for (uint32_t d = 0; d < nd && !g.physical; d++) {
        VkQueueFamilyProperties qf[16];
        uint32_t nq = 16;
        GetPhysicalDeviceQueueFamilyProperties(devs[d], &nq, qf);
        for (uint32_t q = 0; q < nq; q++)
            if ((qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
                g.physical = devs[d];
                g.family = q;
                break;
            }
    }
    if (!g.physical) { snprintf(why, cap, "no graphics and compute queue"); return 0; }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = g.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char *dev_ext[1];
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    {
        PFN_vkEnumerateDeviceExtensionProperties enum_dev_ext =
            (PFN_vkEnumerateDeviceExtensionProperties)g.gipa(g.instance, "vkEnumerateDeviceExtensionProperties");
        if (enum_dev_ext) {
            uint32_t nx = 0;
            VkExtensionProperties *xs = NULL;
            if (enum_dev_ext(g.physical, NULL, &nx, NULL) == VK_SUCCESS && nx > 0 &&
                (xs = (VkExtensionProperties *)calloc(nx, sizeof *xs)) != NULL) {
                if (enum_dev_ext(g.physical, NULL, &nx, xs) == VK_SUCCESS) {
                    for (uint32_t i = 0; i < nx; i++) {
                        if (strcmp(xs[i].extensionName, "VK_KHR_portability_subset") == 0) {
                            dev_ext[0] = "VK_KHR_portability_subset";
                            dci.enabledExtensionCount = 1;
                            dci.ppEnabledExtensionNames = dev_ext;
                            break;
                        }
                    }
                }
                free(xs);
            }
        }
    }
    if (CreateDevice(g.physical, &dci, NULL, &g.device) != VK_SUCCESS) {
        /* A device with the queue is there, and could not be made: a failure, not a skip. */
        snprintf(why, cap, "vkCreateDevice failed");
        return -1;
    }
#define DEV(name) name = (PFN_vk##name)GetDeviceProcAddr(g.device, "vk" #name)
    DEV(DestroyDevice); DEV(GetDeviceQueue); DEV(CreateCommandPool); DEV(DestroyCommandPool);
    DEV(AllocateCommandBuffers); DEV(CreateFence); DEV(DestroyFence); DEV(WaitForFences);
    DEV(ResetFences); DEV(CreateImage); DEV(DestroyImage); DEV(GetImageMemoryRequirements);
    DEV(CreateBuffer); DEV(DestroyBuffer); DEV(GetBufferMemoryRequirements); DEV(AllocateMemory);
    DEV(FreeMemory); DEV(BindImageMemory); DEV(BindBufferMemory); DEV(MapMemory);
    DEV(BeginCommandBuffer); DEV(EndCommandBuffer); DEV(ResetCommandBuffer); DEV(CmdPipelineBarrier);
    DEV(CmdCopyImageToBuffer); DEV(CmdCopyBufferToImage); DEV(QueueSubmit); DEV(DeviceWaitIdle);
#undef DEV
    GetDeviceQueue(g.device, g.family, 0, &g.queue);
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g.family };
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
                                        VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
    if (CreateCommandPool(g.device, &pci, NULL, &g.pool) != VK_SUCCESS) return -1;
    cai.commandPool = g.pool;
    if (AllocateCommandBuffers(g.device, &cai, &g.cb) != VK_SUCCESS ||
        CreateFence(g.device, &fci, NULL, &g.fence) != VK_SUCCESS) return -1;
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = XFER_BYTES;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (CreateBuffer(g.device, &bi, NULL, &g.xfer) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr;
    GetBufferMemoryRequirements(g.device, g.xfer, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                 memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    if (mai.memoryTypeIndex == UINT32_MAX || AllocateMemory(g.device, &mai, NULL, &g.xfer_memory) != VK_SUCCESS ||
        BindBufferMemory(g.device, g.xfer, g.xfer_memory, 0) != VK_SUCCESS ||
        MapMemory(g.device, g.xfer_memory, 0, VK_WHOLE_SIZE, 0, (void **)&g.map) != VK_SUCCESS) return -1;
    return 1;
}

static void gpu_close(void) {
    if (g.device) {
        DeviceWaitIdle(g.device);
        if (g.xfer) DestroyBuffer(g.device, g.xfer, NULL);
        if (g.xfer_memory) FreeMemory(g.device, g.xfer_memory, NULL);
        if (g.fence) DestroyFence(g.device, g.fence, NULL);
        if (g.pool) DestroyCommandPool(g.device, g.pool, NULL);
        DestroyDevice(g.device, NULL);
    }
    if (g.instance) DestroyInstance(g.instance, NULL);
}

static void cmd_begin(void) {
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    ResetCommandBuffer(g.cb, 0);
    BeginCommandBuffer(g.cb, &bi);
}

static void cmd_end(void) {
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g.cb;
    EndCommandBuffer(g.cb);
    ResetFences(g.device, 1, &g.fence);
    QueueSubmit(g.queue, 1, &si, g.fence);
    WaitForFences(g.device, 1, &g.fence, VK_TRUE, UINT64_MAX);
}

static void barrier(VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    CmdPipelineBarrier(g.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       0, 0, NULL, 0, NULL, 1, &b);
}

/* A source image holding g.map's picture, left in TRANSFER_SRC_OPTIMAL. */
static int source_make(Source *src, int w, int h) {
    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent.width = (uint32_t)w;
    ii.extent.height = (uint32_t)h;
    ii.extent.depth = 1;
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (CreateImage(g.device, &ii, NULL, &src->image) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    GetImageMemoryRequirements(g.device, src->image, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                 memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    if (mai.memoryTypeIndex == UINT32_MAX || AllocateMemory(g.device, &mai, NULL, &src->memory) != VK_SUCCESS ||
        BindImageMemory(g.device, src->image, src->memory, 0) != VK_SUCCESS) return 0;
    return 1;
}

static void source_fill(const Source *src, int w, int h, int fresh) {
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = (uint32_t)w;
    c.imageExtent.height = (uint32_t)h;
    c.imageExtent.depth = 1;
    cmd_begin();
    barrier(src->image, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CmdCopyBufferToImage(g.cb, g.xfer, src->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    barrier(src->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    cmd_end();
}

/* Reads an image in TRANSFER_SRC_OPTIMAL into g.map. */
static void image_read(VkImage image, int w, int h) {
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = (uint32_t)w;
    c.imageExtent.height = (uint32_t)h;
    c.imageExtent.depth = 1;
    cmd_begin();
    CmdCopyImageToBuffer(g.cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.xfer, 1, &c);
    cmd_end();
}

/* ---- pictures --------------------------------------------------------------------------------- */

static uint32_t noise(int x, int y) {
    uint32_t h = (uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

/* A floor of smooth bumps with a little grain, so a block always has something to match. */
static uint32_t floor_px(int x, int y, int seed) {
    uint32_t n = noise((x / 4 + seed) & 1023, y / 4);
    uint32_t v = 60u + (n & 63u) + (noise(x, y) & 3u);
    return 0xFF000000u | (v << 16) | (v << 8) | v;
}

#define SHAPE_W 48
#define SHAPE_H 40
#define SHAPE_Y 100
#define HUD_X 8
#define HUD_Y 8
#define HUD_W 64
#define HUD_H 16
#define HUD_PX 0xFF20E0F0u
#define SHAPE_PX 0xFF2060FFu

/* A scene that pans `pan` px and a shape at shape_x, under a HUD that never moves. */
static void paint(int w, int h, int scale, int pan, int shape_x, int hud) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int gx = x / scale, gy = y / scale;
            uint32_t v = floor_px(gx + pan, gy, 0);
            if (gx >= shape_x && gx < shape_x + SHAPE_W && gy >= SHAPE_Y && gy < SHAPE_Y + SHAPE_H) {
                v = SHAPE_PX;
                if (((gx - shape_x) / 8 + (gy - SHAPE_Y) / 8) & 1) v ^= 0x00404040u;
            }
            if (hud && gx >= HUD_X && gx < HUD_X + HUD_W && gy >= HUD_Y && gy < HUD_Y + HUD_H)
                v = HUD_PX;
            g.map[y * w + x] = v;
        }
    }
}

/* Another picture altogether, in blobs a search at any level sees. */
static void paint_other(int w, int h, int scale) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            g.map[y * w + x] = 0xFF000000u | noise(x / scale / 8 + 5000, y / scale / 8);
}

/* The mean x of the pixels close to the shape's colour, in guest pixels. */
static double shape_centre(int w, int h, int scale, int *count) {
    double sum = 0.0;
    int n = 0;
    for (int y = SHAPE_Y * scale; y < (SHAPE_Y + SHAPE_H) * scale && y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t v = g.map[y * w + x];
            int r = (int)(v & 255u), b = (int)((v >> 16) & 255u);
            if (r > 170 && b < 120) { sum += (double)x / scale; n++; }
        }
    }
    *count = n;
    return n ? sum / n : -1.0;
}

static AceBetween *smooth_new(void) {
    AceSmoothInit init;
    char error[160] = "";
    memset(&init, 0, sizeof(init));
    init.get_instance_proc_addr = g.gipa;
    init.instance = g.instance;
    init.physical_device = g.physical;
    init.device = g.device;
    init.queue = g.queue;
    init.queue_family = g.family;
    AceBetween *s = ace_smooth_create(&init, error, sizeof(error));
    CHECK(s != NULL, "create failed: %s", error);
    return s;
}

/* Feeds one frame; returns the in-between when asked and one exists. */
static VkImage feed(AceBetween *s, const Source *src, int w, int h, int between) {
    cmd_begin();
    VkImage out = ace_smooth_record(s, g.cb, src->image, w, h, between);
    cmd_end();
    return out;
}

static void cell_scene(int scale) {
    int w = 480 * scale, h = 272 * scale;
    uint32_t *a = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    uint32_t *b = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    Source src;
    memset(&src, 0, sizeof(src));
    AceBetween *s = smooth_new();
    if (!a || !b || !s || !source_make(&src, w, h)) {
        CHECK(0, "cell setup failed");
        free(a); free(b); ace_smooth_destroy(s);
        return;
    }
    const int shape_a = 200, step = 16;

    paint(w, h, scale, 0, shape_a, 1);
    memcpy(a, g.map, (size_t)w * (size_t)h * 4u);
    source_fill(&src, w, h, 1);
    CHECK(feed(s, &src, w, h, 1) == VK_NULL_HANDLE, "no-predecessor: an in-between from one frame");
    cmd_begin();
    CHECK(ace_smooth_previous(s, g.cb) == VK_NULL_HANDLE, "previous-is-old: a frame before the first");
    cmd_end();

    paint(w, h, scale, 0, shape_a + step, 1);
    memcpy(b, g.map, (size_t)w * (size_t)h * 4u);
    source_fill(&src, w, h, 0);
    VkImage mid = feed(s, &src, w, h, 1);
    CHECK(mid != VK_NULL_HANDLE, "no in-between");
    CHECK(mid != src.image, "source-unread: the in-between is the source");
    if (mid) {
        image_read(mid, w, h);
        int n = 0;
        double centre = shape_centre(w, h, scale, &n);
        double want = shape_a + step / 2 + SHAPE_W / 2.0;
        printf("  scale %d: shape centre %.2f, want %.2f, %d px\n", scale, centre, want, n);
        CHECK(centre > want - 1.0 && centre < want + 1.0, "between-moves: centre %.2f, want %.2f", centre, want);
        /* It is not a blend of the two: a blend leaves half-strength shapes at both places. */
        int ghost = 0;
        for (int y = (SHAPE_Y + 8) * scale; y < (SHAPE_Y + 32) * scale; y++) {
            for (int x = (shape_a + 2) * scale; x < (shape_a + 6) * scale; x++) {
                uint32_t v = g.map[y * w + x];
                int r = (int)(v & 255u);
                if (v != a[y * w + x] && r > 130) ghost++;
            }
        }
        CHECK(ghost * 10 < 4 * scale * 24 * scale, "between-moves: %d ghost px at the old place", ghost);
        int bad = 0;
        for (int y = HUD_Y * scale; y < (HUD_Y + HUD_H) * scale; y++)
            for (int x = HUD_X * scale; x < (HUD_X + HUD_W) * scale; x++)
                if (g.map[y * w + x] != HUD_PX) bad++;
        CHECK(bad == 0, "hud-exact: %d HUD px changed", bad);
    }
    cmd_begin();
    VkImage held = ace_smooth_held(s, g.cb);
    cmd_end();
    CHECK(held != VK_NULL_HANDLE, "held-is-new: no held frame");
    if (held) {
        image_read(held, w, h);
        CHECK(memcmp(g.map, b, (size_t)w * (size_t)h * 4u) == 0, "held-is-new: bytes differ");
    }
    cmd_begin();
    VkImage previous = ace_smooth_previous(s, g.cb);
    cmd_end();
    CHECK(previous != VK_NULL_HANDLE && previous != held, "previous-is-old: no frame before the newest");
    if (previous) {
        image_read(previous, w, h);
        CHECK(memcmp(g.map, a, (size_t)w * (size_t)h * 4u) == 0, "previous-is-old: bytes differ");
    }
    image_read(src.image, w, h);
    CHECK(memcmp(g.map, b, (size_t)w * (size_t)h * 4u) == 0, "source-unread: the source changed");

    /* A cut: the in-between is the old frame, the one before the cut. */
    paint_other(w, h, scale);
    source_fill(&src, w, h, 0);
    mid = feed(s, &src, w, h, 1);
    CHECK(mid != VK_NULL_HANDLE, "cut: no in-between");
    if (mid) {
        image_read(mid, w, h);
        size_t differ = 0;
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) differ += g.map[i] != b[i];
        CHECK(differ == 0, "cut-holds: %zu px differ from the old frame", differ);
    }
    /* A third frame is kept: the one before it is now the second. */
    cmd_begin();
    previous = ace_smooth_previous(s, g.cb);
    cmd_end();
    CHECK(previous != VK_NULL_HANDLE, "previous-is-old: no frame before the third");
    if (previous) {
        image_read(previous, w, h);
        CHECK(memcmp(g.map, b, (size_t)w * (size_t)h * 4u) == 0, "previous-is-old: the frame before the third differs");
    }
    DeviceWaitIdle(g.device);
    ace_smooth_destroy(s);
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
    free(a);
    free(b);
}

/* A whole-picture pan: every block moves together, a fast camera. */
static void cell_pan(void) {
    int w = 480, h = 272;
    Source src;
    memset(&src, 0, sizeof(src));
    AceBetween *s = smooth_new();
    if (!s || !source_make(&src, w, h)) { CHECK(0, "pan setup failed"); ace_smooth_destroy(s); return; }
    paint(w, h, 1, 0, 5000, 0);
    source_fill(&src, w, h, 1);
    (void)feed(s, &src, w, h, 0);
    paint(w, h, 1, 40, 5000, 0);
    source_fill(&src, w, h, 0);
    VkImage mid = feed(s, &src, w, h, 1);
    CHECK(mid != VK_NULL_HANDLE, "pan: no in-between");
    if (mid) {
        image_read(mid, w, h);
        /* The true in-between, away from the edges where one frame has no data. */
        int wrong = 0, total = 0;
        for (int y = 16; y < h - 16; y++) {
            for (int x = 48; x < w - 48; x++) {
                int want = (int)(floor_px(x + 20, y, 0) & 255u);
                int got = (int)(g.map[y * w + x] & 255u);
                if (abs(want - got) > 12) wrong++;
                total++;
            }
        }
        printf("  pan: %d of %d px wrong\n", wrong, total);
        CHECK(wrong * 20 < total, "pan: %d of %d px wrong", wrong, total);
        /* Synthetic 40 px pan, contract 10.5. Two more positions share the same search. */
        for (int step = 1; step <= 3; step += 2) {
            cmd_begin();
            VkImage pic = ace_smooth_compose(s, g.cb, step * 0.25f);
            cmd_end();
            CHECK(pic != VK_NULL_HANDLE, "pan: missing quarter %d", step);
            if (!pic) continue;
            image_read(pic, w, h);
            wrong = 0;
            for (int y = 16; y < h - 16; y++)
                for (int x = 48; x < w - 48; x++)
                    if (abs((int)(floor_px(x + step * 10, y, 0) & 255u) -
                            (int)(g.map[y * w + x] & 255u)) > 12) wrong++;
            CHECK(wrong * 20 < total, "pan quarter %d: %d of %d px wrong", step, wrong, total);
        }
        AceSmoothAuxStats st = {0};
        ace_smooth_aux_stats(s, &st);
        CHECK(st.pairs == 1 && ace_smooth_between_serial(s) == 3, "pan: three pictures from one search");
    }
    DeviceWaitIdle(g.device);
    ace_smooth_destroy(s);
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
}

/* ---- the HUD mask and depth (ace_hud.h, AceSmoothAux) ----------------------------------------- */

#define BAND_X 200
#define BAND_W 64
#define BAND_STEP 16
#define DEPTH_NEAR 16384u   /* 0.25 */
#define DEPTH_FAR 49152u    /* 0.75 */

typedef struct { VkImage image; VkDeviceMemory memory; int w, h; } Depth;

static void depth_barrier(VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    CmdPipelineBarrier(g.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       0, 0, NULL, 0, NULL, 1, &b);
}

/* A D16 image like the GE's: wider than the presented frame, with the frame at its top-left. */
static int depth_make(Depth *d, int w, int h) {
    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_D16_UNORM;
    ii.extent.width = (uint32_t)w;
    ii.extent.height = (uint32_t)h;
    ii.extent.depth = 1;
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (CreateImage(g.device, &ii, NULL, &d->image) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    GetImageMemoryRequirements(g.device, d->image, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                 memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    if (mai.memoryTypeIndex == UINT32_MAX || AllocateMemory(g.device, &mai, NULL, &d->memory) != VK_SUCCESS ||
        BindImageMemory(g.device, d->image, d->memory, 0) != VK_SUCCESS) return 0;
    d->w = w;
    d->h = h;
    return 1;
}

static void depth_free(Depth *d) {
    if (d->image) DestroyImage(g.device, d->image, NULL);
    if (d->memory) FreeMemory(g.device, d->memory, NULL);
    memset(d, 0, sizeof(*d));
}

/* g.map, read as d->w x d->h 16-bit values, into the image, which is left the way the GE leaves
 * a depth buffer: DEPTH_STENCIL_ATTACHMENT_OPTIMAL. */
static void depth_fill(const Depth *d, int fresh) {
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = (uint32_t)d->w;
    c.imageExtent.height = (uint32_t)d->h;
    c.imageExtent.depth = 1;
    cmd_begin();
    depth_barrier(d->image, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CmdCopyBufferToImage(g.cb, g.xfer, d->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    depth_barrier(d->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    cmd_end();
}

static void depth_read(const Depth *d) {
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = (uint32_t)d->w;
    c.imageExtent.height = (uint32_t)d->h;
    c.imageExtent.depth = 1;
    cmd_begin();
    depth_barrier(d->image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CmdCopyImageToBuffer(g.cb, d->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.xfer, 1, &c);
    depth_barrier(d->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    cmd_end();
}

static VkImage feed_aux(AceBetween *s, const Source *src, int w, int h, int between, const AceSmoothAux *aux) {
    cmd_begin();
    VkImage out = ace_smooth_record_aux(s, g.cb, src->image, w, h, between, aux);
    cmd_end();
    return out;
}

static int luma_off(uint32_t got, uint32_t want) {
    return abs((int)(got & 255u) - (int)(want & 255u)) > 12;
}

/* The list rules, on the CPU: what is HUD and what is not. */
static void cell_hud_list(void) {
    static AceHudList l;
    static uint32_t bits[ACE_SMOOTH_HUD_WORDS];
    ace_hud_list_reset(&l);
    CHECK(ace_hud_list_add(&l, 20.2f, 30.0f, 10.5f, 34.0f, 0) == 1, "hud-list: a small box is not kept");
    CHECK(ace_hud_list_add(&l, 10.5f, 30.0f, 20.2f, 34.0f, 0) == 1 && l.count == 1,
          "hud-list: the second triangle of a quad added a box (%u)", l.count);
    CHECK(ace_hud_list_add(&l, 0.0f, 0.0f, 240.0f, 136.0f, 0) == 0, "hud-list: a quarter-screen box is kept");
    CHECK(ace_hud_list_add(&l, 0.0f, 0.0f, 480.0f, 272.0f, 0) == 0, "hud-list: a full-screen box is kept");
    CHECK(ace_hud_list_add(&l, 50.0f, 50.0f, 60.0f, 60.0f, 1) == 0, "hud-list: a box sampling a target is kept");
    CHECK(ace_hud_list_add(&l, -40.0f, 260.0f, 4.0f, 300.0f, 0) == 1, "hud-list: a box off the edge is not clipped");
    CHECK(ace_hud_list_bits(&l, bits) == 1, "hud-list: no mask");
    int set = 0, wrong = 0;
    for (int y = 0; y < ACE_SMOOTH_HUD_H; y++) {
        for (int x = 0; x < ACE_SMOOTH_HUD_W; x++) {
            uint32_t k = (uint32_t)(y * ACE_SMOOTH_HUD_W + x);
            int bit = (int)((bits[k >> 5] >> (k & 31u)) & 1u);
            int want = (x >= 10 && x < 21 && y >= 30 && y < 34) || (x < 4 && y >= 260);
            set += bit;
            wrong += bit != want;
        }
    }
    CHECK(wrong == 0 && set == 11 * 4 + 4 * 12, "hud-list: %d bits wrong, %d set", wrong, set);
    ace_hud_list_reset(&l);
    for (uint32_t i = 0; i <= ACE_HUD_MAX_BOXES; i++)
        (void)ace_hud_list_add(&l, (float)(i % 400), (float)(i / 400), (float)(i % 400) + 1.0f,
                               (float)(i / 400) + 1.0f, 0);
    CHECK(l.overflow == 1, "hud-list: %u boxes did not overflow", ACE_HUD_MAX_BOXES + 1u);
    CHECK(ace_hud_list_bits(&l, bits) == 0 && bits[0] == 0u, "hud-list: an overflowed list gave a mask");

    /* The mask is filled a word at a time: the same bits as one per pixel, for boxes on and
     * across word edges, a pixel wide, fractional, at the screen's edges. */
    {
        static uint32_t want_bits[ACE_SMOOTH_HUD_WORDS];
        static const float boxes[][4] = {
            { 0.0f, 0.0f, 1.0f, 1.0f },       { 31.0f, 2.0f, 33.0f, 3.0f },   { 32.0f, 4.0f, 64.0f, 5.0f },
            { 5.5f, 7.2f, 200.3f, 9.9f },     { 479.0f, 271.0f, 480.0f, 272.0f },
            { 0.0f, 100.0f, 119.0f, 140.0f }, { 300.0f, 10.0f, 300.5f, 60.0f }, { 63.0f, 11.0f, 97.0f, 13.0f },
        };
        uint32_t nb = (uint32_t)(sizeof(boxes) / sizeof(boxes[0]));
        ace_hud_list_reset(&l);
        memset(want_bits, 0, sizeof(want_bits));
        for (uint32_t i = 0; i < nb; i++) {
            CHECK(ace_hud_list_add(&l, boxes[i][0], boxes[i][1], boxes[i][2], boxes[i][3], 0) == 1,
                  "hud-words: box %u not kept", i);
            int x0 = (int)floorf(boxes[i][0]), x1 = (int)ceilf(boxes[i][2]);
            int y0 = (int)floorf(boxes[i][1]), y1 = (int)ceilf(boxes[i][3]);
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) {
                    uint32_t k = (uint32_t)(y * ACE_SMOOTH_HUD_W + x);
                    want_bits[k >> 5] |= 1u << (k & 31u);
                }
        }
        CHECK(ace_hud_list_bits(&l, bits) == 1, "hud-words: no mask");
        uint32_t bad = 0;
        for (uint32_t i = 0; i < ACE_SMOOTH_HUD_WORDS; i++) bad += bits[i] != want_bits[i];
        CHECK(bad == 0u, "hud-words: %u mask words differ from one bit per pixel", bad);
    }

    /* Why each box was left out. */
    AceHudWhy why = ACE_HUD_KEPT;
    ace_hud_list_reset(&l);
    (void)ace_hud_list_add_why(&l, 0.0f, 0.0f, 240.0f, 136.0f, 0, &why);
    CHECK(why == ACE_HUD_LARGE, "hud-list: a quarter-screen box is not LARGE (%d)", (int)why);
    (void)ace_hud_list_add_why(&l, 50.0f, 50.0f, 60.0f, 60.0f, 1, &why);
    CHECK(why == ACE_HUD_TARGET, "hud-list: a box sampling a target is not TARGET (%d)", (int)why);
    (void)ace_hud_list_add_why(&l, 500.0f, 10.0f, 520.0f, 20.0f, 0, &why);
    CHECK(why == ACE_HUD_OUTSIDE, "hud-list: a box off the screen is not OUTSIDE (%d)", (int)why);
    (void)ace_hud_list_add_why(&l, 1.0f, 1.0f, 2.0f, 2.0f, 0, &why);
    CHECK(why == ACE_HUD_KEPT, "hud-list: a small box is not KEPT (%d)", (int)why);
    (void)ace_hud_list_add_why(&l, 2.0f, 2.0f, 1.0f, 1.0f, 0, &why);
    CHECK(why == ACE_HUD_MERGED, "hud-list: the same box again is not MERGED (%d)", (int)why);

    /* The runtime side: a present hands over its target's boxes once, to the image it presents,
     * and depth only when a draw wrote that depth image since it was last handed on. */
    ace_hud_enable(1);
    CHECK(g_ace_hud_on == 1, "hud-runtime: not on");
    ace_hud_note(3, 100.0f, 100.0f, 110.0f, 104.0f, 0);
    ace_hud_note(3, 0.0f, 0.0f, 480.0f, 272.0f, 0);          /* a backdrop: not HUD, counted */
    ace_hud_note(3, 20.0f, 20.0f, 30.0f, 30.0f, 1);          /* a post effect: not HUD, counted */
    ace_hud_note(2, 0.0f, 0.0f, 8.0f, 8.0f, 0);
    VkImage fake = (VkImage)(uintptr_t)0x1234u;
    VkImage img3 = (VkImage)(uintptr_t)0x3000u, img4 = (VkImage)(uintptr_t)0x4000u;
    VkImage cpu = (VkImage)(uintptr_t)0x5000u;
    ace_hud_present(3, img3, fake, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 512, 272, 7u);
    const AceSmoothAux *aux = ace_hud_take(img3);
    CHECK(aux && aux->hud_bits && aux->depth == fake, "hud-runtime: the first present gave no mask or depth");
    if (aux && aux->hud_bits) {
        uint32_t k = 102u * ACE_SMOOTH_HUD_W + 105u, k2 = 4u * ACE_SMOOTH_HUD_W + 4u;
        CHECK((aux->hud_bits[k >> 5] >> (k & 31u)) & 1u, "hud-runtime: slot 3's box is not in its mask");
        CHECK(!((aux->hud_bits[k2 >> 5] >> (k2 & 31u)) & 1u), "hud-runtime: slot 2's box is in slot 3's mask");
    }
    CHECK(ace_hud_take(img3) == NULL, "hud-runtime: a present was taken twice");
    ace_hud_present(3, img3, fake, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 512, 272, 7u);
    aux = ace_hud_take(img3);
    CHECK(aux && aux->depth == VK_NULL_HANDLE, "hud-runtime: depth no batch wrote was handed on");
    if (aux && aux->hud_bits) {
        uint32_t k = 102u * ACE_SMOOTH_HUD_W + 105u;
        CHECK(!((aux->hud_bits[k >> 5] >> (k & 31u)) & 1u), "hud-runtime: last frame's box is still in the mask");
    }
    /* Two display buffers that share one depth buffer: slot 4's frame wrote no depth, so the
     * depth image still holds slot 3's frame and is not handed on with slot 4. */
    ace_hud_present(3, img3, fake, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 512, 272, 9u);
    aux = ace_hud_take(img3);
    CHECK(aux && aux->depth == fake, "hud-runtime: depth written since the last hand-on was withheld");
    ace_hud_present(4, img4, fake, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 512, 272, 9u);
    aux = ace_hud_take(img4);
    CHECK(aux && aux->depth == VK_NULL_HANDLE,
          "hud-runtime: the other buffer's depth was handed on with a frame that wrote none");
    /* A published aux reaches only its own image: a present that never got to the show pass,
     * then a CPU frame, gives the CPU frame nothing, and the stale aux is gone. */
    ace_hud_note(3, 100.0f, 100.0f, 110.0f, 104.0f, 0);
    ace_hud_present(3, img3, fake, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 512, 272, 10u);
    CHECK(ace_hud_take(cpu) == NULL, "hud-runtime: a CPU frame took a GPU frame's mask and depth");
    CHECK(ace_hud_take(img3) == NULL, "hud-runtime: a stale aux survived another image's present");
    ace_hud_present(3, img3, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0, 0, 0u);
    ace_hud_present(3, img3, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0, 0, 0u);   /* first one unshown */
    (void)ace_hud_take(img3);
    /* An overflowed frame: no mask, counted, and the boxes past the limit counted too. */
    for (uint32_t i = 0; i <= ACE_HUD_MAX_BOXES; i++)
        ace_hud_note(3, (float)(i % 400), (float)(i / 400), (float)(i % 400) + 1.0f, (float)(i / 400) + 1.0f, 0);
    ace_hud_present(3, img3, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0, 0, 0u);
    aux = ace_hud_take(img3);
    CHECK(aux && !aux->hud_bits, "hud-runtime: an overflowed frame gave a mask");
    AceSmoothAuxStats st;
    memset(&st, 0, sizeof(st));
    ace_hud_stats(&st);
    /* Slot 2's box was never presented: it is not a shown frame's, so it is not counted. */
    CHECK(st.boxes_kept == 2u + ACE_HUD_MAX_BOXES && st.boxes_large == 1u && st.boxes_target == 1u &&
          st.boxes_full == 1u && st.boxes_merged == 0u && st.boxes_outside == 0u,
          "hud-runtime: box counts kept=%llu large=%llu target=%llu full=%llu merged=%llu outside=%llu",
          (unsigned long long)st.boxes_kept, (unsigned long long)st.boxes_large,
          (unsigned long long)st.boxes_target, (unsigned long long)st.boxes_full,
          (unsigned long long)st.boxes_merged, (unsigned long long)st.boxes_outside);
    CHECK(st.frames_mask == 7u && st.frames_overflow == 1u && st.frames_depth == 3u &&
          st.frames_depth_unwritten == 2u && st.frames_depth_none == 3u && st.published_unshown == 2u,
          "hud-runtime: frame counts mask=%llu overflow=%llu depth=%llu unwritten=%llu none=%llu unshown=%llu",
          (unsigned long long)st.frames_mask, (unsigned long long)st.frames_overflow,
          (unsigned long long)st.frames_depth, (unsigned long long)st.frames_depth_unwritten,
          (unsigned long long)st.frames_depth_none, (unsigned long long)st.published_unshown);
    /* A target freed (ace_hud_forget) and its slot made again: the new target starts with none
     * of the old one's boxes, and they are never counted. */
    AceSmoothAuxStats before = st;
    ace_hud_note(5, 100.0f, 100.0f, 110.0f, 104.0f, 0);
    for (uint32_t i = 0; i <= ACE_HUD_MAX_BOXES; i++)
        ace_hud_note(6, (float)(i % 400), (float)(i / 400), (float)(i % 400) + 1.0f, (float)(i / 400) + 1.0f, 0);
    ace_hud_forget(5);
    ace_hud_forget(6);
    ace_hud_present(5, img4, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0, 0, 0u);
    aux = ace_hud_take(img4);
    CHECK(aux && aux->hud_bits, "hud-forget: a reused slot gave no mask");
    if (aux && aux->hud_bits) {
        uint32_t k = 102u * ACE_SMOOTH_HUD_W + 105u;
        CHECK(!((aux->hud_bits[k >> 5] >> (k & 31u)) & 1u), "hud-forget: a freed target's box is in the new mask");
    }
    ace_hud_present(6, img4, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0, 0, 0u);
    aux = ace_hud_take(img4);
    CHECK(aux && aux->hud_bits, "hud-forget: a reused slot kept the freed target's overflow");
    memset(&st, 0, sizeof(st));
    ace_hud_stats(&st);
    CHECK(st.boxes_kept == before.boxes_kept && st.boxes_full == before.boxes_full &&
          st.frames_overflow == before.frames_overflow && st.frames_mask == before.frames_mask + 2u,
          "hud-forget: a freed target's boxes were counted (kept +%llu, full +%llu, overflow +%llu)",
          (unsigned long long)(st.boxes_kept - before.boxes_kept),
          (unsigned long long)(st.boxes_full - before.boxes_full),
          (unsigned long long)(st.frames_overflow - before.frames_overflow));
    /* A target drawn to but not presented (a texture): its boxes count only once it is. */
    before = st;
    ace_hud_note(7, 100.0f, 100.0f, 110.0f, 104.0f, 0);
    memset(&st, 0, sizeof(st));
    ace_hud_stats(&st);
    CHECK(st.boxes_kept == before.boxes_kept, "hud-unshown: a box on a target not presented was counted");
    ace_hud_present(7, img4, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, 0, 0, 0u);
    (void)ace_hud_take(img4);
    memset(&st, 0, sizeof(st));
    ace_hud_stats(&st);
    CHECK(st.boxes_kept == before.boxes_kept + 1u, "hud-unshown: a presented target's box was not counted");
    /* A depth image no draw ever wrote (its count is 0), seen for the first time: not handed on. */
    before = st;
    VkImage unwritten = (VkImage)(uintptr_t)0x6000u;
    ace_hud_present(5, img4, unwritten, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 512, 272, 0u);
    aux = ace_hud_take(img4);
    CHECK(aux && aux->depth == VK_NULL_HANDLE, "hud-depth: a depth image no draw wrote was handed on");
    memset(&st, 0, sizeof(st));
    ace_hud_stats(&st);
    CHECK(st.frames_depth == before.frames_depth && st.frames_depth_unwritten == before.frames_depth_unwritten + 1u,
          "hud-depth: an unwritten depth image counted depth +%llu unwritten +%llu",
          (unsigned long long)(st.frames_depth - before.frames_depth),
          (unsigned long long)(st.frames_depth_unwritten - before.frames_depth_unwritten));
    ace_hud_present(5, img4, unwritten, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 512, 272, 1u);
    aux = ace_hud_take(img4);
    CHECK(aux && aux->depth == unwritten, "hud-depth: depth a draw then wrote was withheld");
    ace_hud_enable(0);
    ace_hud_note(3, 100.0f, 100.0f, 110.0f, 104.0f, 0);
    ace_hud_present(3, img3, fake, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 512, 272, 8u);
    CHECK(ace_hud_take(img3) == NULL, "hud-runtime: off, but a present was published");
}

#define EDGE_HUD_X 200
#define EDGE_HUD_Y 112
#define EDGE_HUD_W 64
#define EDGE_HUD_H 40
#define EDGE_PAN 16

static void paint_edge(int w, int h, int scale, int pan) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int gx = x / scale, gy = y / scale;
            uint32_t v = floor_px(gx + pan, gy, 0);
            if (gx >= EDGE_HUD_X && gx < EDGE_HUD_X + EDGE_HUD_W && gy >= EDGE_HUD_Y && gy < EDGE_HUD_Y + EDGE_HUD_H)
                v = HUD_PX;
            g.map[y * w + x] = v;
        }
}

static void edge_bits(uint32_t *bits) {
    memset(bits, 0, ACE_SMOOTH_HUD_WORDS * 4u);
    for (int y = EDGE_HUD_Y; y < EDGE_HUD_Y + EDGE_HUD_H; y++)
        for (int x = EDGE_HUD_X; x < EDGE_HUD_X + EDGE_HUD_W; x++) {
            uint32_t k = (uint32_t)(y * ACE_SMOOTH_HUD_W + x);
            bits[k >> 5] |= 1u << (k & 31u);
        }
}

/* Wrong px beside the HUD (in its rows, within a pan of its sides), and changed HUD px; by_col
 * counts the wrong px in each of the 2 * EDGE_PAN columns, left strip first. control counts the
 * wrong px in as many columns of the same rows far from the HUD: what the search gets wrong in
 * this scene anyway. */
#define EDGE_CONTROL_A 40
#define EDGE_CONTROL_B 400
static void edge_score(int w, int scale, int *wrong, int *total, int *hud_bad, int *by_col, int *control) {
    *wrong = *total = *hud_bad = *control = 0;
    memset(by_col, 0, 2 * EDGE_PAN * sizeof(int));
    for (int gy = EDGE_HUD_Y; gy < EDGE_HUD_Y + EDGE_HUD_H; gy++) {
        for (int i = 0; i < 2 * EDGE_PAN; i++) {
            int gx = i < EDGE_PAN ? EDGE_CONTROL_A + i : EDGE_CONTROL_B + i - EDGE_PAN;
            *control += luma_off(g.map[(gy * scale) * w + gx * scale], floor_px(gx + EDGE_PAN / 2, gy, 0));
        }
        for (int gx = EDGE_HUD_X - EDGE_PAN; gx < EDGE_HUD_X + EDGE_HUD_W + EDGE_PAN; gx++) {
            uint32_t got = g.map[(gy * scale) * w + gx * scale];
            if (gx >= EDGE_HUD_X && gx < EDGE_HUD_X + EDGE_HUD_W) {
                *hud_bad += got != HUD_PX;
                continue;
            }
            int bad = luma_off(got, floor_px(gx + EDGE_PAN / 2, gy, 0));
            *wrong += bad;
            by_col[gx < EDGE_HUD_X ? gx - (EDGE_HUD_X - EDGE_PAN) : gx - (EDGE_HUD_X + EDGE_HUD_W) + EDGE_PAN] += bad;
            (*total)++;
        }
    }
}

/* A HUD box over a panning scene. The scene right beside the HUD is found in only one frame at
 * any vector (the other end is under the HUD), so without the mask it keeps the old frame's
 * pixels; with the mask it takes the frame whose end is clear: under 5% wrong, no worse than the
 * same rows far from the HUD (the search's own misses in this scene), and less than half as wrong
 * as without it. */
static void cell_hud_edge(int scale) {
    int w = 480 * scale, h = 272 * scale;
    static uint32_t bits[ACE_SMOOTH_HUD_WORDS];
    edge_bits(bits);
    AceSmoothAux aux;
    memset(&aux, 0, sizeof(aux));
    aux.hud_bits = bits;
    Source src;
    memset(&src, 0, sizeof(src));
    if (!source_make(&src, w, h)) { CHECK(0, "hud-edge setup failed"); return; }
    int wrong[2] = { 0, 0 }, total = 0, hud_bad[2] = { 0, 0 }, by_col[2][2 * EDGE_PAN] = { { 0 } };
    int control[2] = { 0, 0 };
    for (int use = 0; use < 2; use++) {
        AceBetween *s = smooth_new();
        if (!s) break;
        paint_edge(w, h, scale, 0);
        source_fill(&src, w, h, use == 0);
        (void)feed_aux(s, &src, w, h, 0, use ? &aux : NULL);
        paint_edge(w, h, scale, EDGE_PAN);
        source_fill(&src, w, h, 0);
        VkImage mid = feed_aux(s, &src, w, h, 1, use ? &aux : NULL);
        CHECK(mid != VK_NULL_HANDLE, "hud-edge: no in-between");
        if (mid) {
            image_read(mid, w, h);
            edge_score(w, scale, &wrong[use], &total, &hud_bad[use], by_col[use], &control[use]);
        }
        DeviceWaitIdle(g.device);
        ace_smooth_destroy(s);
    }
    printf("  hud-edge scale %d: beside the HUD %d of %d px wrong without the mask, %d with it;"
           " far from it %d and %d\n", scale, wrong[0], total, wrong[1], control[0], control[1]);
    if (wrong[1] * 20 >= total || wrong[1] > control[1] || wrong[1] * 2 >= wrong[0]) {
        /* Where it went wrong: wrong px per column, from EDGE_PAN left of the HUD to EDGE_PAN right. */
        for (int use = 0; use < 2; use++) {
            printf("    %s:", use ? "with" : "without");
            for (int i = 0; i < 2 * EDGE_PAN; i++) printf("%s %d", i == EDGE_PAN ? " |" : "", by_col[use][i]);
            printf("\n");
        }
    }
    CHECK(hud_bad[0] == 0 && hud_bad[1] == 0, "hud-edge: HUD px changed (%d without, %d with)", hud_bad[0],
          hud_bad[1]);
    CHECK(wrong[1] * 20 < total, "hud-edge: %d of %d px beside the HUD wrong with the mask", wrong[1], total);
    CHECK(wrong[1] <= control[1], "hud-edge: %d of %d px beside the HUD wrong with the mask, %d far from it",
          wrong[1], total, control[1]);
    CHECK(wrong[1] * 2 < wrong[0], "hud-edge: the mask did not help (%d -> %d)", wrong[0], wrong[1]);
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
}

/* A camouflaged band: in the old frame it shows exactly the scene behind it, so the old frame
 * alone cannot tell it from the scene. Then the band moves right while the scene pans left. For
 * band pixels near its left edge, the scene's vector fits the colours as well as the band's own,
 * and only depth says which one joins one surface: the band is near, the scene far. */
static void paint_band(int w, int h, int scale, int half_steps, uint16_t *depth, int dw) {
    /* half_steps: 0 the old frame, 2 the new one, 1 the true in-between */
    int bx = BAND_X + half_steps * BAND_STEP / 2;
    int pan = half_steps * BAND_STEP / 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int gx = x / scale, gy = y / scale;
            int in_band = gx >= bx && gx < bx + BAND_W;
            uint32_t v = in_band ? floor_px(gx - pan, gy, 0)   /* the band carries the old scene */
                                 : floor_px(gx + pan, gy, 0);
            g.map[y * w + x] = v;
            if (depth) depth[y * dw + x] = (uint16_t)(in_band ? DEPTH_NEAR : DEPTH_FAR);
        }
}

static void cell_depth_band(int scale) {
    int w = 480 * scale, h = 272 * scale;
    int dw = 512 * scale;
    Source src;
    Depth dep;
    memset(&src, 0, sizeof(src));
    memset(&dep, 0, sizeof(dep));
    uint32_t *truth = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    uint16_t *zbuf = (uint16_t *)malloc((size_t)dw * (size_t)h * 2u);
    if (!truth || !zbuf || !source_make(&src, w, h) || !depth_make(&dep, dw, h)) {
        CHECK(0, "depth-band setup failed");
        free(truth); free(zbuf);
        return;
    }
    paint_band(w, h, scale, 1, NULL, 0);
    memcpy(truth, g.map, (size_t)w * (size_t)h * 4u);
    int wrong[2] = { 0, 0 }, total = 0;
    for (int use = 0; use < 2; use++) {
        AceBetween *s = smooth_new();
        if (!s) break;
        AceSmoothAux aux;
        memset(&aux, 0, sizeof(aux));
        aux.depth = dep.image;
        aux.depth_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        aux.depth_w = dw;
        aux.depth_h = h;
        for (int f = 0; f < 2; f++) {
            paint_band(w, h, scale, 2 * f, zbuf, dw);
            source_fill(&src, w, h, use == 0 && f == 0);
            memcpy(g.map, zbuf, (size_t)dw * (size_t)h * 2u);
            depth_fill(&dep, use == 0 && f == 0);
            VkImage mid = feed_aux(s, &src, w, h, f, use ? &aux : NULL);
            if (f == 0) continue;
            CHECK(mid != VK_NULL_HANDLE, "depth-band: no in-between");
            if (!mid) break;
            image_read(mid, w, h);
            /* The band's pixels near its edges in the true in-between, where both frames see them. */
            int bx = BAND_X + BAND_STEP / 2, n = 0, bad = 0;
            for (int gy = 40; gy < 232; gy++)
                for (int gx = bx; gx < bx + BAND_W; gx++) {
                    if (gx >= bx + BAND_STEP && gx < bx + BAND_W - BAND_STEP) continue;
                    size_t i = (size_t)(gy * scale) * (size_t)w + (size_t)(gx * scale);
                    bad += luma_off(g.map[i], truth[i]);
                    n++;
                }
            wrong[use] = bad;
            total = n;
        }
        if (use) {
            /* The depth image is only read, and is left as it came. */
            depth_read(&dep);
            CHECK(memcmp(g.map, zbuf, (size_t)dw * (size_t)h * 2u) == 0, "depth-band: the depth image changed");
        }
        DeviceWaitIdle(g.device);
        ace_smooth_destroy(s);
    }
    printf("  depth-band scale %d: band edge %d of %d px wrong without depth, %d with it\n", scale, wrong[0],
           total, wrong[1]);
    CHECK(wrong[1] * 10 < total, "depth-band: %d of %d band px wrong with depth", wrong[1], total);
    CHECK(wrong[1] * 2 < wrong[0], "depth-band: depth did not help (%d -> %d)", wrong[0], wrong[1]);
    depth_free(&dep);
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
    free(truth);
    free(zbuf);
}

/* An empty mask and no depth change nothing: the in-between is byte for byte the one without. */
static void cell_aux_neutral(void) {
    int w = 480, h = 272;
    static uint32_t zero[ACE_SMOOTH_HUD_WORDS];
    AceSmoothAux aux;
    memset(&aux, 0, sizeof(aux));
    aux.hud_bits = zero;
    Source src;
    memset(&src, 0, sizeof(src));
    uint32_t *first = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!first || !source_make(&src, w, h)) { CHECK(0, "aux-neutral setup failed"); free(first); return; }
    for (int use = 0; use < 2; use++) {
        AceBetween *s = smooth_new();
        if (!s) break;
        paint(w, h, 1, 0, 200, 1);
        source_fill(&src, w, h, use == 0);
        (void)feed_aux(s, &src, w, h, 0, use ? &aux : NULL);
        paint(w, h, 1, 12, 216, 1);
        source_fill(&src, w, h, 0);
        VkImage mid = feed_aux(s, &src, w, h, 1, use ? &aux : NULL);
        CHECK(mid != VK_NULL_HANDLE, "aux-neutral: no in-between");
        if (mid) {
            image_read(mid, w, h);
            if (!use) memcpy(first, g.map, (size_t)w * (size_t)h * 4u);
            else CHECK(memcmp(first, g.map, (size_t)w * (size_t)h * 4u) == 0,
                       "aux-neutral: an empty mask changed the in-between");
        }
        /* The pair is counted, with a mask only when both frames had one, and no depth. */
        AceSmoothAuxStats st;
        memset(&st, 0, sizeof(st));
        ace_smooth_aux_stats(s, &st);
        CHECK(st.pairs == 1u && st.pairs_mask == (uint64_t)use && st.pairs_depth == 0u && st.depth_refused == 0u,
              "aux-neutral: pair counts pairs=%llu mask=%llu depth=%llu refused=%llu (mask %s)",
              (unsigned long long)st.pairs, (unsigned long long)st.pairs_mask,
              (unsigned long long)st.pairs_depth, (unsigned long long)st.depth_refused, use ? "on" : "off");
        DeviceWaitIdle(g.device);
        ace_smooth_destroy(s);
    }
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
    free(first);
}

/* A figure that stands still on a plain floor while its pose changes (a player serving): no
 * vector carries it, and on a plain floor a vector that carries the floor fits as well as any.
 * Both frames show the figure here, so the in-between must too: before the search marked such a
 * vector as a guess, the floor's vector wiped most of it out for one picture. A shape moving beside
 * it keeps the search busy, as a ball does. */
#define FIG_X 300
#define FIG_Y 120
#define FIG_W 24
#define FIG_H 48
#define FLOOR_PX 0xFF6A4A30u

static void paint_figure(int w, int h, int pose, int shape_x) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t v = FLOOR_PX;
            if (x >= shape_x && x < shape_x + 16 && y >= 40 && y < 56) v = 0xFF20C0F0u;
            if (x >= FIG_X && x < FIG_X + FIG_W && y >= FIG_Y && y < FIG_Y + FIG_H) {
                /* Bands that shift with the pose, so no single vector carries the figure. */
                int band = ((y - FIG_Y) + pose * 5 + ((x - FIG_X) * pose) / 7) / 6;
                v = (band & 1) ? 0xFFE0E0E0u : 0xFF2030C0u;
            }
            g.map[y * w + x] = v;
        }
    }
}

static void cell_figure_kept(void) {
    int w = 480, h = 272;
    Source src;
    memset(&src, 0, sizeof(src));
    AceBetween *s = smooth_new();
    if (!s || !source_make(&src, w, h)) { CHECK(0, "figure setup failed"); ace_smooth_destroy(s); return; }
    paint_figure(w, h, 0, 100);
    source_fill(&src, w, h, 1);
    (void)feed(s, &src, w, h, 0);
    paint_figure(w, h, 3, 124);
    source_fill(&src, w, h, 0);
    VkImage mid = feed(s, &src, w, h, 1);
    CHECK(mid != VK_NULL_HANDLE, "figure: no in-between");
    if (mid) {
        image_read(mid, w, h);
        int on_floor = 0, total = 0;
        for (int y = FIG_Y; y < FIG_Y + FIG_H; y++) {
            for (int x = FIG_X; x < FIG_X + FIG_W; x++) {
                uint32_t v = g.map[y * w + x];
                int dr = abs((int)(v & 255u) - (int)(FLOOR_PX & 255u));
                int dg = abs((int)((v >> 8) & 255u) - (int)((FLOOR_PX >> 8) & 255u));
                int db = abs((int)((v >> 16) & 255u) - (int)((FLOOR_PX >> 16) & 255u));
                if (dr < 24 && dg < 24 && db < 24) on_floor++;
                total++;
            }
        }
        printf("  figure-kept: %d of %d figure px show the floor\n", on_floor, total);
        CHECK(on_floor == 0, "figure-kept: %d of %d figure px show the floor", on_floor, total);
    }
    DeviceWaitIdle(g.device);
    ace_smooth_destroy(s);
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
}

/* A figure whose pose changes so much that its two pictures hardly overlap (a player swinging
 * into a serve): standing in the old frame, crouched with an arm up in the new one, on a plain
 * floor, while a small shape crosses the floor further than its own width. Each pixel of the
 * figure is floor in one of the two frames, so a vector that carries the floor fits everywhere on
 * it, and taking whichever frame shows floor wiped the figure out as a whole. The in-between must
 * show the figure whole, as one frame or the other. The shape shows a limit of that fallback: its
 * blocks guess too, so it stays whole where it was in the old frame instead of moving halfway.
 * On the textured floor of the other cells a vector that carries the floor fits only nearly, and
 * the search must tell it from one that carries the figure (no shape there). Run at four
 * positions against the search's blocks. */
#define POSE_Y 120
#define POSE_SHAPE 0xFF20C0F0u

static uint32_t posed_px(int x, int y, int pose, int pose_x) {
    int fx = x - pose_x, fy = y - POSE_Y;
    if (pose == 0) {
        if (fx >= 0 && fx < 10 && fy >= 0 && fy < 48)
            return (fy / 6) & 1 ? 0xFFE0E0E0u : 0xFF2030C0u;
    } else {
        if (fx >= 8 && fx < 30 && fy >= 26 && fy < 48)
            return (fx / 5) & 1 ? 0xFFE0E0E0u : 0xFFC03020u;
        if (fx >= 24 && fx < 28 && fy >= 2 && fy < 26) return 0xFF80B0F0u;
    }
    return 0;
}

/* The floor under the posed figure: plain, or the textured floor of the other cells. */
static uint32_t posed_floor(int x, int y, int textured) {
    if (!textured) return FLOOR_PX;
    return floor_px(x, y, 0);
}

/* shape_x < 0: no shape. */
static void paint_posed(int w, int h, int pose, int pose_x, int shape_x, int textured) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t v = posed_floor(x, y, textured);
            if (shape_x >= 0 && x >= shape_x && x < shape_x + 16 && y >= 40 && y < 56) v = POSE_SHAPE;
            uint32_t f = posed_px(x, y, pose, pose_x);
            g.map[y * w + x] = f ? f : v;
        }
    }
}

/* Any channel 24 or more away. */
static int px_off(uint32_t got, uint32_t want) {
    for (int c = 0; c < 24; c += 8)
        if (abs((int)((got >> c) & 255u) - (int)((want >> c) & 255u)) >= 24) return 1;
    return 0;
}

static void posed_run(int textured) {
    const char *name = textured ? "figure-textured" : "figure-posed";
    int w = 480, h = 272;
    for (int at = 0; at < 4; at++) {
        int pose_x = 300 + at;
        Source src;
        memset(&src, 0, sizeof(src));
        AceBetween *s = smooth_new();
        if (!s || !source_make(&src, w, h)) { CHECK(0, "%s setup failed", name); ace_smooth_destroy(s); return; }
        paint_posed(w, h, 0, pose_x, textured ? -1 : 100, textured);
        source_fill(&src, w, h, 1);
        (void)feed(s, &src, w, h, 0);
        paint_posed(w, h, 1, pose_x, textured ? -1 : 124, textured);
        source_fill(&src, w, h, 0);
        VkImage mid = feed(s, &src, w, h, 1);
        CHECK(mid != VK_NULL_HANDLE, "%s: no in-between", name);
        if (mid) {
            image_read(mid, w, h);
            /* Over both pictures of the figure: the pixels unlike the old frame, and unlike the new. */
            int off_a = 0, off_b = 0, total = 0;
            for (int y = POSE_Y; y < POSE_Y + 48; y++) {
                for (int x = pose_x; x < pose_x + 30; x++) {
                    uint32_t a = posed_px(x, y, 0, pose_x), b = posed_px(x, y, 1, pose_x);
                    if (!a && !b) continue;
                    uint32_t got = g.map[y * w + x], fl = posed_floor(x, y, textured);
                    off_a += px_off(got, a ? a : fl);
                    off_b += px_off(got, b ? b : fl);
                    total++;
                }
            }
            printf("  %s at %d: %d of %d figure px unlike the old frame, %d unlike the new\n", name, pose_x,
                   off_a, total, off_b);
            CHECK(off_a == 0 || off_b == 0, "%s at %d: %d of %d px unlike the old frame, %d unlike the new", name,
                  pose_x, off_a, total, off_b);
            if (!textured) {
                /* The shape crossed more than its width, so its midpoint is partly floor in both
                 * frames, which the in-between copies: it cannot be drawn there. Beside a guess it
                 * keeps the old frame instead, whole where it was: 256 px there, none elsewhere. */
                int there = 0, elsewhere = 0;
                for (int y = 32; y < 64; y++) {
                    for (int x = 80; x < 160; x++) {
                        if (px_off(g.map[y * w + x], POSE_SHAPE)) continue;
                        if (x >= 100 && x < 116 && y >= 40 && y < 56) there++;
                        else elsewhere++;
                    }
                }
                printf("  %s at %d: shape %d of 256 px where it was in the old frame, %d px elsewhere\n", name,
                       pose_x, there, elsewhere);
                CHECK(there == 256 && elsewhere == 0, "%s at %d: shape %d of 256 px at its old place, %d elsewhere",
                      name, pose_x, there, elsewhere);
            }
        }
        DeviceWaitIdle(g.device);
        ace_smooth_destroy(s);
        DestroyImage(g.device, src.image, NULL);
        FreeMemory(g.device, src.memory, NULL);
    }
}

static void cell_figure_posed(void) { posed_run(0); }
static void cell_figure_textured(void) { posed_run(1); }

/* ---- the motion measure (ace_smooth_motion) ----------------------------------------------------- */

/* The largest channel difference of two pixels, r, g and b, in 1/255. */
static uint32_t px_diff(uint32_t x, uint32_t y) {
    uint32_t d = 0;
    for (int c = 0; c < 24; c += 8) {
        int e = abs((int)((x >> c) & 255u) - (int)((y >> c) & 255u));
        if ((uint32_t)e > d) d = (uint32_t)e;
    }
    return d;
}

/* The measure on the CPU, by ace_measure.comp's rule, from the old frame, the new one and the
 * in-between. */
static void motion_cpu(const uint32_t *a, const uint32_t *b, const uint32_t *m, int w, int h,
                       AceSmoothMotion *o) {
    memset(o, 0, sizeof(*o));
    for (int gy = 0; gy < 272; gy++) {
        for (int gx = 0; gx < 480; gx++) {
            int x = ((2 * gx + 1) * w) / (2 * 480), y = ((2 * gy + 1) * h) / (2 * 272);
            size_t i = (size_t)y * (size_t)w + (size_t)x;
            uint32_t d_ab = px_diff(a[i], b[i]), d_ma = px_diff(m[i], a[i]), d_mb = px_diff(m[i], b[i]);
            if (d_ab > 40u) {
                o->moving++;
                o->sum_old += d_ma;
                o->sum_new += d_mb;
                if (d_ma <= 6u) o->eq_old++;
                else if (d_mb <= 6u) o->eq_new++;
            } else if (d_ma > 64u && d_mb > 64u) {
                o->novel++;
            }
            o->sampled++;
        }
    }
}

static int motion_same(const AceSmoothMotion *x, const AceSmoothMotion *y) {
    return x->moving == y->moving && x->eq_old == y->eq_old && x->eq_new == y->eq_new &&
           x->sum_old == y->sum_old && x->sum_new == y->sum_new && x->novel == y->novel &&
           x->sampled == y->sampled;
}

static void motion_print(const char *name, const char *what, const AceSmoothMotion *m) {
    printf("  %s %s: moving %u eq_old %u eq_new %u sum_old %u sum_new %u novel %u sampled %u\n", name, what,
           m->moving, m->eq_old, m->eq_new, m->sum_old, m->sum_new, m->novel, m->sampled);
}

enum { MOTION_PAN, MOTION_SHAPE2X, MOTION_POSED, MOTION_STILL };

/* Frame 0 or 1 of a scene into g.map. */
static void motion_paint(int scene, int frame, int w, int h) {
    switch (scene) {
    case MOTION_PAN: paint(w, h, 1, frame ? 40 : 0, 5000, 0); break;
    case MOTION_SHAPE2X: paint(w, h, 2, 0, frame ? 216 : 200, 1); break;
    case MOTION_POSED: paint_posed(w, h, frame, 300, frame ? 124 : 100, 0); break;
    default: paint(w, h, 1, 0, 200, 1); break;
    }
}

/* One pair of a scene: the GPU's measure of its in-between and the CPU's from the read-back
 * pictures. 0 when something could not be made or read. */
static int motion_pair(int scene, int w, int h, AceSmoothMotion *gpu, AceSmoothMotion *cpu) {
    size_t n = (size_t)w * (size_t)h;
    uint32_t *a = (uint32_t *)malloc(n * 4u), *b = (uint32_t *)malloc(n * 4u);
    Source src;
    memset(&src, 0, sizeof(src));
    AceBetween *s = smooth_new();
    int ok = 0;
    if (a && b && s && source_make(&src, w, h)) {
        motion_paint(scene, 0, w, h);
        memcpy(a, g.map, n * 4u);
        source_fill(&src, w, h, 1);
        (void)feed(s, &src, w, h, 0);
        motion_paint(scene, 1, w, h);
        memcpy(b, g.map, n * 4u);
        source_fill(&src, w, h, 0);
        VkImage mid = feed(s, &src, w, h, 1);
        uint64_t serial = ace_smooth_between_serial(s);
        CHECK(serial == 1u, "motion scene %d: serial %llu after one in-between", scene, (unsigned long long)serial);
        if (mid && ace_smooth_motion(s, serial, gpu)) {
            image_read(mid, w, h);
            motion_cpu(a, b, g.map, w, h, cpu);
            ok = 1;
        }
    }
    CHECK(ok, "motion scene %d: no in-between or no measure", scene);
    DeviceWaitIdle(g.device);
    ace_smooth_destroy(s);
    if (src.image) DestroyImage(g.device, src.image, NULL);
    if (src.memory) FreeMemory(g.device, src.memory, NULL);
    free(a);
    free(b);
    return ok;
}

/*   motion-pan      a pan the search carries: the in-between is about as far from either frame
 *   motion-posed    the posed figure, where the in-between repeats the old frame: like the old
 *   motion-still    two identical frames: nothing moves and nothing is new
 *   motion-cpu      the counters equal the CPU's from the read-back pictures, at 1x and 2x */
static void cell_motion(void) {
    AceSmoothMotion gm, cm;
    memset(&gm, 0, sizeof(gm));
    memset(&cm, 0, sizeof(cm));
    if (motion_pair(MOTION_PAN, 480, 272, &gm, &cm)) {
        motion_print("motion-pan", "gpu", &gm);
        uint32_t hi = gm.sum_old > gm.sum_new ? gm.sum_old : gm.sum_new;
        uint32_t lo = gm.sum_old > gm.sum_new ? gm.sum_new : gm.sum_old;
        CHECK(gm.moving > 0u && (uint64_t)(hi - lo) * 5u <= hi,
              "motion-pan: moving %u, sum_old %u and sum_new %u not within 20%%", gm.moving, gm.sum_old,
              gm.sum_new);
        if (!motion_same(&gm, &cm)) motion_print("motion-pan", "cpu", &cm);
        CHECK(motion_same(&gm, &cm), "motion-cpu: the pan at 480x272 differs from the CPU's");
    }
    if (motion_pair(MOTION_SHAPE2X, 960, 544, &gm, &cm)) {
        motion_print("motion-shape-2x", "gpu", &gm);
        if (!motion_same(&gm, &cm)) motion_print("motion-shape-2x", "cpu", &cm);
        CHECK(gm.moving > 0u, "motion-shape-2x: nothing moving");
        CHECK(motion_same(&gm, &cm), "motion-cpu: the shape at 960x544 differs from the CPU's");
    }
    if (motion_pair(MOTION_POSED, 480, 272, &gm, &cm)) {
        motion_print("motion-posed", "gpu", &gm);
        CHECK(gm.moving > 0u && (uint64_t)gm.eq_old * 10u >= (uint64_t)gm.moving * 9u &&
              (uint64_t)gm.sum_old * 10u < gm.sum_new,
              "motion-posed: moving %u eq_old %u sum_old %u sum_new %u: not the old frame", gm.moving,
              gm.eq_old, gm.sum_old, gm.sum_new);
        if (!motion_same(&gm, &cm)) motion_print("motion-posed", "cpu", &cm);
        CHECK(motion_same(&gm, &cm), "motion-cpu: the posed figure differs from the CPU's");
    }
    if (motion_pair(MOTION_STILL, 480, 272, &gm, &cm)) {
        motion_print("motion-still", "gpu", &gm);
        CHECK(gm.moving == 0u && gm.novel == 0u && gm.sampled == 480u * 272u,
              "motion-still: moving %u novel %u sampled %u", gm.moving, gm.novel, gm.sampled);
    }
}

/*   motion-ring     after 9 in-betweens, serial 1 is gone and 2..9 read back; 0 and 10 are refused
 *   motion-unrun    an in-between recorded into a command buffer that never runs is refused (its
 *                   slot still holds serial 2's record), while serial 9 still reads back */
static void cell_motion_ring(void) {
    int w = 480, h = 272;
    Source src;
    memset(&src, 0, sizeof(src));
    AceBetween *s = smooth_new();
    if (!s || !source_make(&src, w, h)) { CHECK(0, "motion-ring setup failed"); ace_smooth_destroy(s); return; }
    paint(w, h, 1, 0, 200, 1);
    source_fill(&src, w, h, 1);
    (void)feed(s, &src, w, h, 1);
    CHECK(ace_smooth_between_serial(s) == 0u, "motion-ring: a serial before the first in-between");
    for (int i = 0; i < 9; i++) {
        paint(w, h, 1, (i & 1) ? 0 : 12, (i & 1) ? 200 : 216, 1);
        source_fill(&src, w, h, 0);
        CHECK(feed(s, &src, w, h, 1) != VK_NULL_HANDLE, "motion-ring: no in-between %d", i + 1);
    }
    uint64_t newest = ace_smooth_between_serial(s);
    CHECK(newest == 9u, "motion-ring: serial %llu after 9 in-betweens", (unsigned long long)newest);
    AceSmoothMotion m;
    CHECK(!ace_smooth_motion(s, 0, &m), "motion-ring: serial 0 was read");
    CHECK(!ace_smooth_motion(s, 1, &m), "motion-ring: serial 1 outlived the ring");
    CHECK(!ace_smooth_motion(s, newest + 1u, &m), "motion-ring: a serial not made yet was read");
    for (uint64_t k = 2; k <= 9u; k++) {
        memset(&m, 0, sizeof(m));
        int got = ace_smooth_motion(s, k, &m);
        CHECK(got && m.sampled == 480u * 272u && m.moving > 0u,
              "motion-ring: serial %llu: read %d, moving %u sampled %u", (unsigned long long)k, got, m.moving,
              m.sampled);
    }
    /* Serial 10, recorded and thrown away unsubmitted, as a present that fails after recording. */
    paint(w, h, 1, 12, 216, 1);
    source_fill(&src, w, h, 0);
    cmd_begin();
    VkImage lost = ace_smooth_record(s, g.cb, src.image, w, h, 1);
    EndCommandBuffer(g.cb);
    ResetCommandBuffer(g.cb, 0);
    CHECK(lost != VK_NULL_HANDLE && ace_smooth_between_serial(s) == 10u, "motion-unrun: serial %llu",
          (unsigned long long)ace_smooth_between_serial(s));
    CHECK(!ace_smooth_motion(s, 10, &m), "motion-unrun: an in-between that never ran was read (sampled %u)",
          m.sampled);
    CHECK(ace_smooth_motion(s, 9, &m) && m.sampled == 480u * 272u,
          "motion-unrun: serial 9 no longer reads back");
    DeviceWaitIdle(g.device);
    ace_smooth_destroy(s);
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
}

/* A show pass recorded and thrown away unsubmitted (a present that fails before its submission):
 * ace_smooth_discard puts the pass back as it was. The held and previous frames are the last two
 * that ran, the serial and the pair counts are back, and the next frame is paired with the newest
 * frame that ran, not with a private copy whose commands never did. */
static void cell_discard(void) {
    int w = 480, h = 272;
    size_t bytes = (size_t)w * (size_t)h * 4u;
    uint32_t *x = (uint32_t *)malloc(bytes), *a = (uint32_t *)malloc(bytes);
    Source src;
    memset(&src, 0, sizeof(src));
    AceBetween *s = smooth_new();
    if (!x || !a || !s || !source_make(&src, w, h)) {
        CHECK(0, "discard: setup failed");
        free(x); free(a); ace_smooth_destroy(s);
        return;
    }
    paint(w, h, 1, 0, 200, 1);
    memcpy(x, g.map, bytes);
    source_fill(&src, w, h, 1);
    (void)feed(s, &src, w, h, 1);
    paint(w, h, 1, 0, 216, 1);
    memcpy(a, g.map, bytes);
    source_fill(&src, w, h, 0);
    CHECK(feed(s, &src, w, h, 1) != VK_NULL_HANDLE, "discard: no in-between before the lost pass");
    AceSmoothAuxStats before, after;
    memset(&before, 0, sizeof(before));
    memset(&after, 0, sizeof(after));
    ace_smooth_aux_stats(s, &before);
    uint64_t serial = ace_smooth_between_serial(s);

    /* The lost pass: a new frame, its in-between and the held frame's transition, recorded and
     * never submitted. */
    paint_other(w, h, 1);
    source_fill(&src, w, h, 0);
    ace_smooth_begin(s);
    cmd_begin();
    VkImage lost = ace_smooth_record(s, g.cb, src.image, w, h, 1);
    (void)ace_smooth_held(s, g.cb);
    EndCommandBuffer(g.cb);
    ResetCommandBuffer(g.cb, 0);
    ace_smooth_discard(s);
    CHECK(lost != VK_NULL_HANDLE, "discard: the lost pass made no in-between");
    ace_smooth_aux_stats(s, &after);
    CHECK(ace_smooth_between_serial(s) == serial && after.pairs == before.pairs,
          "discard: serial %llu pairs %llu after the lost pass, want %llu and %llu",
          (unsigned long long)ace_smooth_between_serial(s), (unsigned long long)after.pairs,
          (unsigned long long)serial, (unsigned long long)before.pairs);
    cmd_begin();
    VkImage held = ace_smooth_held(s, g.cb);
    VkImage previous = ace_smooth_previous(s, g.cb);
    cmd_end();
    CHECK(held != VK_NULL_HANDLE && previous != VK_NULL_HANDLE, "discard: no held or previous frame");
    if (held) {
        image_read(held, w, h);
        CHECK(memcmp(g.map, a, bytes) == 0, "discard: the held frame is not the newest frame that ran");
    }
    if (previous) {
        image_read(previous, w, h);
        CHECK(memcmp(g.map, x, bytes) == 0, "discard: the previous frame is not the one before it");
    }
    /* A cut after the newest frame that ran: its in-between is that frame, byte for byte. */
    paint_other(w, h, 1);
    source_fill(&src, w, h, 0);
    VkImage mid = feed(s, &src, w, h, 1);
    CHECK(mid != VK_NULL_HANDLE, "discard: no in-between after the lost pass");
    if (mid) {
        image_read(mid, w, h);
        size_t differ = 0;
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) differ += g.map[i] != a[i];
        CHECK(differ == 0, "discard: %zu px of the in-between differ from the newest frame that ran", differ);
    }
    /* Nothing to undo without a begin, and once only. */
    ace_smooth_discard(s);
    CHECK(ace_smooth_between_serial(s) == serial + 1u, "discard: a second discard undid a submitted pass");
    DeviceWaitIdle(g.device);
    ace_smooth_destroy(s);
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
    free(x);
    free(a);
}

/* ---- the pass on a wrapped device: failed creates, pool sizes, a size that cannot be made ----
 * The pass gets its device calls through the get_instance_proc_addr it is given, so these cells
 * hand it one whose vkGetDeviceProcAddr wraps the creates and destroys. A failing create writes a
 * poison value into its output, as Vulkan allows (a failed command's output is undefined); a
 * destroy of that value is counted and never reaches the driver. */
static struct {
    PFN_vkGetDeviceProcAddr gdpa;
    int fault_at;           /* the creates counted so far fail at this one (0: none) */
    int creates;            /* creates counted so far */
    int images_fail;        /* every vkCreateImage fails */
    int image_tries;        /* vkCreateImage calls */
    int poison_destroyed;   /* destroys given a failed create's output */
    int waits;              /* vkDeviceWaitIdle calls */
    uint32_t layout_count[3], pool_count[3], pool_sets;   /* sampler, storage image, storage buffer */
} w_;

static int w_type(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? 0 : t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? 1
         : t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ? 2 : -1;
}

static int w_poison(const void *h, size_t n) {
    const unsigned char *p = (const unsigned char *)h;
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0xA5u) return 0;
    return n != 0;
}

/* 1 when this create fails, its output then poisoned. */
static int w_fail(void *out, size_t n) {
    if (++w_.creates != w_.fault_at) return 0;
    memset(out, 0xA5, n);
    return 1;
}

#define W_CREATE(Name, Info, Handle)                                                              \
    static VKAPI_ATTR VkResult VKAPI_CALL w_##Name(VkDevice d, const Info *ci,                   \
                                                   const VkAllocationCallbacks *a, Handle *out) {  \
        if (w_fail(out, sizeof(*out))) return VK_ERROR_OUT_OF_DEVICE_MEMORY;                    \
        return ((PFN_vk##Name)w_.gdpa(d, "vk" #Name))(d, ci, a, out);                             \
    }
#define W_DESTROY(Name, Handle)                                                                  \
    static VKAPI_ATTR void VKAPI_CALL w_##Name(VkDevice d, Handle h, const VkAllocationCallbacks *a) { \
        if (w_poison(&h, sizeof(h))) { w_.poison_destroyed++; return; }                           \
        ((PFN_vk##Name)w_.gdpa(d, "vk" #Name))(d, h, a);                                         \
    }
W_CREATE(AllocateMemory, VkMemoryAllocateInfo, VkDeviceMemory)
W_CREATE(CreateImageView, VkImageViewCreateInfo, VkImageView)
W_CREATE(CreateBuffer, VkBufferCreateInfo, VkBuffer)
W_CREATE(CreateSampler, VkSamplerCreateInfo, VkSampler)
W_CREATE(CreatePipelineLayout, VkPipelineLayoutCreateInfo, VkPipelineLayout)
W_DESTROY(DestroyImage, VkImage)
W_DESTROY(FreeMemory, VkDeviceMemory)
W_DESTROY(DestroyImageView, VkImageView)
W_DESTROY(DestroyBuffer, VkBuffer)
W_DESTROY(DestroySampler, VkSampler)
W_DESTROY(DestroyDescriptorSetLayout, VkDescriptorSetLayout)
W_DESTROY(DestroyDescriptorPool, VkDescriptorPool)
W_CREATE(CreateQueryPool, VkQueryPoolCreateInfo, VkQueryPool)
W_DESTROY(DestroyPipelineLayout, VkPipelineLayout)
W_DESTROY(DestroyQueryPool, VkQueryPool)
#undef W_CREATE
#undef W_DESTROY

static VKAPI_ATTR VkResult VKAPI_CALL w_CreateImage(VkDevice d, const VkImageCreateInfo *ci,
                                                    const VkAllocationCallbacks *a, VkImage *out) {
    w_.image_tries++;
    if (w_.images_fail) {
        memset(out, 0xA5, sizeof(*out));
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (w_fail(out, sizeof(*out))) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return ((PFN_vkCreateImage)w_.gdpa(d, "vkCreateImage"))(d, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL w_CreateDescriptorSetLayout(VkDevice d, const VkDescriptorSetLayoutCreateInfo *ci,
                                                                  const VkAllocationCallbacks *a,
                                                                  VkDescriptorSetLayout *out) {
    memset(w_.layout_count, 0, sizeof(w_.layout_count));
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        int t = w_type(ci->pBindings[i].descriptorType);
        if (t >= 0) w_.layout_count[t] += ci->pBindings[i].descriptorCount;
    }
    if (w_fail(out, sizeof(*out))) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return ((PFN_vkCreateDescriptorSetLayout)w_.gdpa(d, "vkCreateDescriptorSetLayout"))(d, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL w_CreateDescriptorPool(VkDevice d, const VkDescriptorPoolCreateInfo *ci,
                                                             const VkAllocationCallbacks *a, VkDescriptorPool *out) {
    memset(w_.pool_count, 0, sizeof(w_.pool_count));
    w_.pool_sets = ci->maxSets;
    for (uint32_t i = 0; i < ci->poolSizeCount; i++) {
        int t = w_type(ci->pPoolSizes[i].type);
        if (t >= 0) w_.pool_count[t] += ci->pPoolSizes[i].descriptorCount;
    }
    if (w_fail(out, sizeof(*out))) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return ((PFN_vkCreateDescriptorPool)w_.gdpa(d, "vkCreateDescriptorPool"))(d, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL w_DeviceWaitIdle(VkDevice d) {
    w_.waits++;
    return ((PFN_vkDeviceWaitIdle)w_.gdpa(d, "vkDeviceWaitIdle"))(d);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL w_GetDeviceProcAddr(VkDevice d, const char *name) {
    static const struct { const char *name; PFN_vkVoidFunction fn; } k_wrapped[] = {
#define W_ENTRY(Name) { "vk" #Name, (PFN_vkVoidFunction)w_##Name }
        W_ENTRY(CreateImage), W_ENTRY(AllocateMemory), W_ENTRY(CreateImageView), W_ENTRY(CreateBuffer),
        W_ENTRY(CreateSampler), W_ENTRY(CreateDescriptorSetLayout), W_ENTRY(CreateDescriptorPool),
        W_ENTRY(CreatePipelineLayout), W_ENTRY(DestroyImage), W_ENTRY(FreeMemory),
        W_ENTRY(DestroyImageView), W_ENTRY(DestroyBuffer), W_ENTRY(DestroySampler),
        W_ENTRY(DestroyDescriptorSetLayout), W_ENTRY(DestroyDescriptorPool),
        W_ENTRY(DestroyPipelineLayout), W_ENTRY(DeviceWaitIdle), W_ENTRY(CreateQueryPool),
        W_ENTRY(DestroyQueryPool),
#undef W_ENTRY
    };
    for (size_t i = 0; i < sizeof(k_wrapped) / sizeof(k_wrapped[0]); i++)
        if (strcmp(name, k_wrapped[i].name) == 0) return k_wrapped[i].fn;
    return w_.gdpa(d, name);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL w_GetInstanceProcAddr(VkInstance inst, const char *name) {
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)w_GetDeviceProcAddr;
    return g.gipa(inst, name);
}

static AceBetween *smooth_wrapped(char *error, size_t cap) {
    AceSmoothInit init;
    memset(&init, 0, sizeof(init));
    init.get_instance_proc_addr = w_GetInstanceProcAddr;
    init.instance = g.instance;
    init.physical_device = g.physical;
    init.device = g.device;
    init.queue = g.queue;
    init.queue_family = g.family;
    return ace_smooth_create(&init, error, cap);
}

static void w_reset(void) {
    PFN_vkGetDeviceProcAddr gdpa = w_.gdpa;
    memset(&w_, 0, sizeof(w_));
    w_.gdpa = gdpa;
}

/* failed-create: every create the pass makes, in turn, fails with its output poisoned; the pass
 * then never destroys that output (a destroy of an undefined handle is undefined in the driver),
 * whether the create was the fixed objects' (ace_smooth_create) or a size's (the first frame). */
static void cell_failed_create(void) {
    const int w = 480, h = 272;
    Source src;
    memset(&src, 0, sizeof(src));
    if (!source_make(&src, w, h)) { CHECK(0, "failed-create setup failed"); return; }
    paint(w, h, 1, 0, 200, 0);
    source_fill(&src, w, h, 1);
    int tried = 0;
    for (int at = 1; at < 256; at++) {
        w_reset();
        w_.fault_at = at;
        char error[160] = "";
        AceBetween *s = smooth_wrapped(error, sizeof(error));
        if (s) (void)feed(s, &src, w, h, 1);
        ace_smooth_destroy(s);
        CHECK(w_.poison_destroyed == 0, "failed-create: create %d failed and its undefined output was "
              "destroyed %d time(s)", at, w_.poison_destroyed);
        if (w_.creates < at) break;   /* every create has failed once */
        tried++;
    }
    CHECK(tried >= 20, "failed-create: only %d creates were failed in turn", tried);
    w_reset();
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
}

/* times: every in-between of the ring has its graphics time on a queue with timestamps. A pass whose
 * query pool cannot be made (the last thing ace_smooth_create makes) still makes in-betweens, the
 * same bytes, and their measure says 0: not timed. */
static void cell_times(void) {
    const int w = 480, h = 272;
    VkQueueFamilyProperties qf[16];
    uint32_t nq = 16;
    ((PFN_vkGetPhysicalDeviceQueueFamilyProperties)g.gipa(g.instance, "vkGetPhysicalDeviceQueueFamilyProperties"))(
        g.physical, &nq, qf);
    const int has_times = g.family < nq && qf[g.family].timestampValidBits != 0u;
    static uint32_t timed[480 * 272];
    w_reset();
    for (int fail = 0; fail < 2; fail++) {
        Source src;
        memset(&src, 0, sizeof(src));
        const int last = w_.creates;
        w_reset();
        w_.fault_at = fail ? last : 0;
        char error[160] = "";
        AceBetween *s = smooth_wrapped(error, sizeof(error));
        CHECK(s != NULL, "times: create failed: %s", error);
        if (!s || !source_make(&src, w, h)) { CHECK(0, "times setup failed"); ace_smooth_destroy(s); return; }
        const int made = w_.creates;
        paint(w, h, 1, 0, 200, 1);
        source_fill(&src, w, h, 1);
        (void)feed(s, &src, w, h, 1);
        VkImage mid = VK_NULL_HANDLE;
        for (int i = 0; i < ACE_SMOOTH_MOTION_RING + 2; i++) {
            paint(w, h, 1, 0, i & 1 ? 200 : 216, 1);
            source_fill(&src, w, h, 0);
            mid = feed(s, &src, w, h, 1);
            AceSmoothMotion m;
            memset(&m, 0xFF, sizeof(m));
            const int read = mid && ace_smooth_motion(s, (uint64_t)i + 1u, &m);
            CHECK(read && (fail || !has_times ? m.gpu_ns == 0u : m.gpu_ns > 0u && m.gpu_ns < 10000000000ull),
                  "times%s: in-between %d: read %d, %llu ns", fail ? " (no query pool)" : "", i + 1, read,
                  (unsigned long long)m.gpu_ns);
        }
        image_read(mid, w, h);
        if (!fail) memcpy(timed, g.map, sizeof(timed));
        else CHECK(memcmp(timed, g.map, sizeof(timed)) == 0, "times: the timestamps changed the in-between");
        DeviceWaitIdle(g.device);
        ace_smooth_destroy(s);
        DestroyImage(g.device, src.image, NULL);
        FreeMemory(g.device, src.memory, NULL);
        CHECK(w_.poison_destroyed == 0, "times: an undefined query pool was destroyed");
        w_.creates = made;
    }
    w_reset();
}

/* pool-sizes: a set takes a descriptor for every binding of its layout, written or not, so the pool
 * holds every type at least as many times as the layout has it, for each set it allows. A driver
 * that does not hold the pool to its sizes would not show a shortfall, so the sizes are compared. */
static void cell_pool_sizes(void) {
    w_reset();
    char error[160] = "";
    AceBetween *s = smooth_wrapped(error, sizeof(error));
    CHECK(s != NULL, "pool-sizes: create failed: %s", error);
    static const char *k_name[3] = { "combined image sampler", "storage image", "storage buffer" };
    for (int t = 0; t < 3; t++)
        CHECK(w_.pool_count[t] >= w_.layout_count[t] * w_.pool_sets,
              "pool-sizes: the pool has %u %s descriptors, %u sets of the layout need %u", w_.pool_count[t],
              k_name[t], w_.pool_sets, w_.layout_count[t] * w_.pool_sets);
    ace_smooth_destroy(s);
    w_reset();
}

/* size-fail: a size whose images cannot be made gives no in-between, is said once, and is not tried
 * again (no device wait on every later present); a size past the device's limit is refused before
 * any image is made; a size that can be made still works after them. */
static void cell_size_fail(void) {
    const int w = 480, h = 272;
    Source src;
    memset(&src, 0, sizeof(src));
    if (!source_make(&src, 2 * w, 2 * h)) { CHECK(0, "size-fail setup failed"); return; }
    paint(2 * w, 2 * h, 2, 0, 200, 0);
    source_fill(&src, 2 * w, 2 * h, 1);
    w_reset();
    char error[160] = "";
    AceBetween *s = smooth_wrapped(error, sizeof(error));
    CHECK(s != NULL, "size-fail: create failed: %s", error);
    if (!s) { DestroyImage(g.device, src.image, NULL); FreeMemory(g.device, src.memory, NULL); return; }
    VkPhysicalDeviceProperties props;
    ((PFN_vkGetPhysicalDeviceProperties)g.gipa(g.instance, "vkGetPhysicalDeviceProperties"))(g.physical, &props);
    const int big = (int)props.limits.maxImageDimension2D + 1;
    w_.images_fail = 1;   /* nothing is ever made at the big size, whatever the pass does */
    w_.image_tries = 0;
    CHECK(feed(s, &src, big, h, 1) == VK_NULL_HANDLE, "size-fail: a size past the device limit gave an image");
    CHECK(w_.image_tries == 0, "size-fail: %d image(s) were tried at a size past the device limit (%d)",
          w_.image_tries, big);
    w_.waits = 0;
    CHECK(feed(s, &src, w, h, 1) == VK_NULL_HANDLE, "size-fail: a size whose images fail gave an image");
    CHECK(feed(s, &src, w, h, 1) == VK_NULL_HANDLE, "size-fail: the failed size gave an image the second time");
    CHECK(feed(s, &src, w, h, 1) == VK_NULL_HANDLE, "size-fail: the failed size gave an image the third time");
    CHECK(w_.waits == 1, "size-fail: the failed size was tried %d times, not once (a device wait per present)",
          w_.waits);
    int sw = -1, sh = -1;
    ace_smooth_size(s, &sw, &sh);
    CHECK(sw == 0 && sh == 0, "size-fail: a failed size is held as %dx%d", sw, sh);
    w_.images_fail = 0;
    (void)feed(s, &src, 2 * w, 2 * h, 1);
    ace_smooth_size(s, &sw, &sh);
    CHECK(sw == 2 * w && sh == 2 * h, "size-fail: a size that fits was not made after one that failed (%dx%d)",
          sw, sh);
    paint(2 * w, 2 * h, 2, 0, 216, 0);
    source_fill(&src, 2 * w, 2 * h, 0);
    CHECK(feed(s, &src, 2 * w, 2 * h, 1) != VK_NULL_HANDLE, "size-fail: no in-between at the size that fits");
    DeviceWaitIdle(g.device);
    ace_smooth_destroy(s);
    w_reset();
    DestroyImage(g.device, src.image, NULL);
    FreeMemory(g.device, src.memory, NULL);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    char why[128] = "";
    int up = gpu_open(why, sizeof(why));
    if (up <= 0) {
        printf("%s ace-smooth-selftest: %s\n", up == 0 ? "SKIP" : "FAIL",
               why[0] ? why : "the device could not be set up");
        gpu_close();
        return up == 0 ? 77 : 1;
    }
    cell_scene(1);
    cell_scene(2);
    cell_pan();
    cell_hud_list();
    cell_hud_edge(1);
    cell_hud_edge(2);
    cell_depth_band(1);
    cell_depth_band(2);
    cell_aux_neutral();
    cell_figure_kept();
    cell_figure_posed();
    cell_figure_textured();
    cell_motion();
    cell_motion_ring();
    cell_discard();
    w_.gdpa = (PFN_vkGetDeviceProcAddr)g.gipa(g.instance, "vkGetDeviceProcAddr");
    if (!w_.gdpa) CHECK(0, "no vkGetDeviceProcAddr for the wrapped device");
    else {
        cell_failed_create();
        cell_times();
        cell_pool_sizes();
        cell_size_fail();
    }
    gpu_close();
    printf(s_fail ? "ace-smooth-selftest: FAIL\n" : "ace-smooth-selftest: PASS\n");
    return s_fail ? 1 : 0;
}
