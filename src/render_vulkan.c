// stream — Vulkan backend.
//
// Window pixmaps reach the GPU through dma-bufs: DRI3 BuffersFromPixmap
// exports a pixmap with its DRM format modifier and we import it as a
// VkImage ("direct"), or — when that can't be imported — we allocate an
// image, export it to X (PixmapFromBuffers) and let X blit into it ("copy
// path"). Each frame draws one push-constant quad per window into the
// overlay's swapchain. FIFO presentation (tear-free); one frame in flight.
//
// Waiting for the GPU and for a free swapchain image can take several
// refreshes, so a helper thread (the "pacer") does it: the main thread never
// sleeps in the driver while painting and keeps following X events.
//
// Requires DRI3 >= 1.2 and the device extensions VK_EXT_external_memory_dma_buf
// and VK_EXT_image_drm_format_modifier. If anything is missing, init() fails
// and the compositor falls back to XRender.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compositor.h"
#include "log.h"
#include "shaders.h"

#include <xcb/dri3.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_xcb.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define VK_TRY(expr)                                                     \
    do {                                                                 \
        VkResult r_ = (expr);                                            \
        if (r_ != VK_SUCCESS) {                                          \
            log_error("vulkan: %s failed (%d)", #expr, (int)r_);         \
            return false;                                                \
        }                                                                \
    } while (0)

#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#define TEXTURE_FORMAT VK_FORMAT_B8G8R8A8_UNORM     // X's 24/32-bit layout
#define MAX_WINDOWS 2048
#define FENCE_TIMEOUT_NS 2000000000ull              // a faulted GPU never signals
#define ACQUIRE_SLICE_NS 20000000ull                // how fast the pacer notices a stop request

static void *xmalloc(size_t n)
{
    void *p = calloc(1, n ? n : 1);
    if (!p) {
        log_error("out of memory");
        abort();
    }
    return p;
}

// Each window has two images:
//  - `src`: the window's buffer shared with the X server — its pixmap
//    imported directly, or (if that can't be imported) a "shadow" we
//    allocate, export to X, and let X blit into;
//  - `image`: a private copy that we sample when composing.
// Changed windows are copied src → image at the start of a frame in a
// submission that waits for nothing, so the X server's driver never waits
// on our presentation (which is paced by vblank).
struct texture {
    VkImage src;
    VkDeviceMemory src_memory;
    int dmabuf;                         // src's dma-buf, for implicit-sync fences (-1: none)
    xcb_pixmap_t shadow;                // copy path: X blits damage into src
    uint8_t depth;
    uint32_t width, height;
    bool fresh;                         // needs a full copy before first use

    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkDescriptorSet set;

    struct texture *next;               // in vulkan.retired
};

struct frame {
    VkImageView view;
    VkFramebuffer framebuffer;
    VkSemaphore render_done;
};

// The pacer owns the swapchain, `image_ready` and the frame fences while it is
// PACER_WAITING; the main thread owns them in every other state.
enum pacer_state {
    PACER_IDLE,                         // no image acquired
    PACER_WAITING,                      // the thread waits for fences and an image
    PACER_DONE,                         // `result` is set; `image` too if it succeeded
};

struct pacer {
    pthread_t thread;
    bool started;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    enum pacer_state state;
    bool stop, quit;
    VkResult result;
    const char *what;                   // the step that `result` is about
    uint32_t image;
};

struct vulkan {
    struct backend base;                // first: the core casts between them
    struct compositor *comp;
    xcb_connection_t *c;
    bool warned_import;
    struct window wallpaper;            // pseudo-window for the root pixmap

    VkInstance instance;
    VkSurfaceKHR surface;
    VkPhysicalDevice phys;
    uint32_t queue_family;
    bool has_foreign;
    VkDevice dev;
    VkQueue queue;
    PFN_vkGetMemoryFdPropertiesKHR get_memory_fd_props;
    PFN_vkGetMemoryFdKHR get_memory_fd;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT get_image_modifier;
    xcb_gcontext_t copy_gcs[256];       // per depth, for the copy path

    VkSurfaceFormatKHR surface_format;
    VkRenderPass render_pass;
    VkSampler sampler;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool pool;
    VkPipelineLayout pipeline_layout;
    VkPipeline pipeline;
    VkCommandPool cmd_pool;
    VkCommandBuffer cmd;
    VkSemaphore image_ready;
    VkFence in_flight;

    // Copy stage (see copy_changed).
    VkCommandBuffer copy_cmd;
    VkFence copy_fence;
    VkSemaphore copy_done;              // render waits for it
    VkSemaphore copy_export;            // exported as a sync file
    bool copy_pending;
    bool failed;
    bool copy_path;                     // never read X's buffers directly
    struct texture *retired;            // released, but the GPU may still use them
    struct pacer pacer;
    VkSemaphore *import_sems;           // X write fences, reused every frame
    size_t n_import_sems;
    bool has_sync_fd;
    PFN_vkImportSemaphoreFdKHR import_semaphore_fd;
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd;

    VkSwapchainKHR swapchain;
    VkExtent2D extent;
    struct frame *frames;
    uint32_t n_frames;
};

static void vk_bind(struct backend *b, struct window *w);
static void vk_release(struct backend *b, struct window *w);

// A failed submission leaves fences unsignalled and the device likely
// lost: stop using Vulkan (the core falls back to XRender).
static void fail(struct vulkan *v, const char *what, VkResult r)
{
    log_error("vulkan: %s failed (%d)", what, (int)r);
    v->failed = true;
}

// Fences normally signal within a frame; a faulted GPU may never signal them.
static bool wait_fence(struct vulkan *v, VkFence fence)
{
    if (v->failed)
        return false;
    VkResult r = vkWaitForFences(v->dev, 1, &fence, VK_TRUE, FENCE_TIMEOUT_NS);
    if (r != VK_SUCCESS)
        fail(v, "fence wait", r);
    return r == VK_SUCCESS;
}

// ------------------------------------------------------------------- pacer

static bool acquired(VkResult r) { return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR; }

// Runs on the pacer thread.
static VkResult pacer_wait(struct vulkan *v, uint32_t *image, const char **what)
{
    struct pacer *p = &v->pacer;
    const VkFence fences[2] = {v->in_flight, v->copy_fence};
    *what = "fence wait";
    VkResult r = vkWaitForFences(v->dev, 2, fences, VK_TRUE, FENCE_TIMEOUT_NS);
    if (r != VK_SUCCESS)
        return r;

    // In slices: X may withhold images for long (screen off), and the main
    // thread must still be able to take the swapchain back.
    *what = "acquire";
    for (;;) {
        r = vkAcquireNextImageKHR(v->dev, v->swapchain, ACQUIRE_SLICE_NS, v->image_ready, VK_NULL_HANDLE, image);
        if (r != VK_TIMEOUT && r != VK_NOT_READY)
            return r;
        pthread_mutex_lock(&p->lock);
        bool stop = p->stop;
        pthread_mutex_unlock(&p->lock);
        if (stop)
            return r;
    }
}

static void *pacer_main(void *arg)
{
    struct vulkan *v = arg;
    struct pacer *p = &v->pacer;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (p->state != PACER_WAITING && !p->quit)
            pthread_cond_wait(&p->cond, &p->lock);
        if (p->quit)
            break;
        pthread_mutex_unlock(&p->lock);

        uint32_t image = 0;
        const char *what;
        VkResult r = pacer_wait(v, &image, &what);

        pthread_mutex_lock(&p->lock);
        p->result = r;
        p->what = what;
        p->image = image;
        p->state = PACER_DONE;
        pthread_cond_broadcast(&p->cond);
        // Also wakes the main loop for X events that the driver's own
        // requests on this connection moved into xcb's queue meanwhile.
        eventfd_write(v->base.wake_fd, 1);
    }
    pthread_mutex_unlock(&p->lock);
    return NULL;
}

static bool pacer_init(struct vulkan *v)
{
    struct pacer *p = &v->pacer;
    v->base.wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (v->base.wake_fd < 0) {
        log_error("vulkan: eventfd: %s", strerror(errno));
        return false;
    }
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->cond, NULL);
    // Signals must interrupt poll() in the main thread, not this one.
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int err = pthread_create(&p->thread, NULL, pacer_main, v);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (err) {
        log_error("vulkan: cannot start the pacer thread: %s", strerror(err));
        return false;
    }
    p->started = true;
    return true;
}

static enum pacer_state pacer_state(struct vulkan *v)
{
    pthread_mutex_lock(&v->pacer.lock);
    enum pacer_state s = v->pacer.state;
    pthread_mutex_unlock(&v->pacer.lock);
    return s;
}

// Start getting the next image (the main thread owns the swapchain).
static void pacer_start(struct vulkan *v)
{
    struct pacer *p = &v->pacer;
    pthread_mutex_lock(&p->lock);
    p->state = PACER_WAITING;
    pthread_cond_broadcast(&p->cond);
    pthread_mutex_unlock(&p->lock);
}

// Take the swapchain back from the thread; an image it got stays acquired.
static void pacer_stop(struct vulkan *v)
{
    struct pacer *p = &v->pacer;
    if (!p->started)
        return;
    pthread_mutex_lock(&p->lock);
    p->stop = true;
    while (p->state == PACER_WAITING)
        pthread_cond_wait(&p->cond, &p->lock);
    p->stop = false;
    pthread_mutex_unlock(&p->lock);
}

static void pacer_finish(struct vulkan *v)
{
    struct pacer *p = &v->pacer;
    if (p->started) {
        pacer_stop(v);
        pthread_mutex_lock(&p->lock);
        p->quit = true;
        pthread_cond_broadcast(&p->cond);
        pthread_mutex_unlock(&p->lock);
        pthread_join(p->thread, NULL);
        p->started = false;
    }
    if (v->base.wake_fd >= 0)
        close(v->base.wake_fd);
    v->base.wake_fd = -1;
}

// ------------------------------------------------------------------- setup

static bool check_dri3(struct vulkan *v)
{
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(v->c, &xcb_dri3_id);
    if (!ext || !ext->present) {
        log_warn("vulkan: X server has no DRI3");
        return false;
    }
    xcb_dri3_query_version_reply_t *r = xcb_dri3_query_version_reply(v->c, xcb_dri3_query_version(v->c, 1, 2), NULL);
    bool ok = r && (r->major_version > 1 || r->minor_version >= 2);
    free(r);
    if (!ok)
        log_warn("vulkan: DRI3 1.2 (BuffersFromPixmap) required");
    return ok;
}

static bool create_instance(struct vulkan *v)
{
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "stream",
        .apiVersion = VK_API_VERSION_1_2,
    };
    const char *exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME};
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    bool validate = getenv("STREAM_VK_VALIDATION") != NULL;

    VkInstanceCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = exts,
        .enabledLayerCount = validate ? 1 : 0,
        .ppEnabledLayerNames = layers,
    };
    VK_TRY(vkCreateInstance(&ci, NULL, &v->instance));
    return true;
}

static bool create_surface(struct vulkan *v)
{
    VkXcbSurfaceCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
        .connection = v->c,
        .window = v->comp->overlay,
    };
    VK_TRY(vkCreateXcbSurfaceKHR(v->instance, &ci, NULL, &v->surface));
    return true;
}

static bool has_ext(const VkExtensionProperties *avail, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; ++i)
        if (strcmp(avail[i].extensionName, name) == 0)
            return true;
    return false;
}

static bool sync_fd_supported(VkPhysicalDevice d)
{
    VkPhysicalDeviceExternalSemaphoreInfo si = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkExternalSemaphoreProperties sp = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(d, &si, &sp);
    const VkExternalSemaphoreFeatureFlags both =
        VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    return (sp.externalSemaphoreFeatures & both) == both;
}

// Windows are read directly from X's buffers where that is reliable. With
// NVIDIA's own driver it is the suspected cause of GPU faults (Xid 13), so X
// copies windows into our buffers there. STREAM_VK_FORCE_COPY=1 or =0 overrides.
static bool prefer_copy_path(VkPhysicalDevice d)
{
    const char *env = getenv("STREAM_VK_FORCE_COPY");
    if (env)
        return strcmp(env, "0") != 0;
    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
    vkGetPhysicalDeviceProperties2(d, &props);
    return driver.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY;
}

static bool pick_device(struct vulkan *v)
{
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(v->instance, &n, NULL);
    VkPhysicalDevice *devs = xmalloc(n * sizeof *devs);
    vkEnumeratePhysicalDevices(v->instance, &n, devs);

    bool found = false;
    for (uint32_t d = 0; d < n && !found; ++d) {
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(devs[d], NULL, &en, NULL);
        VkExtensionProperties *avail = xmalloc(en * sizeof *avail);
        vkEnumerateDeviceExtensionProperties(devs[d], NULL, &en, avail);
        if (has_ext(avail, en, VK_KHR_SWAPCHAIN_EXTENSION_NAME) &&
            has_ext(avail, en, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
            has_ext(avail, en, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
            has_ext(avail, en, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
            uint32_t qn = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, NULL);
            VkQueueFamilyProperties *qs = xmalloc(qn * sizeof *qs);
            vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, qs);
            for (uint32_t i = 0; i < qn && !found; ++i) {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(devs[d], i, v->surface, &present);
                if (!(qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !present)
                    continue;
                v->phys = devs[d];
                v->queue_family = i;
                v->has_foreign = has_ext(avail, en, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
                v->has_sync_fd = has_ext(avail, en, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) &&
                                 sync_fd_supported(devs[d]);
                VkPhysicalDeviceProperties props;
                vkGetPhysicalDeviceProperties(devs[d], &props);
                v->copy_path = prefer_copy_path(devs[d]);
                log_info("vulkan: using %s, %s", props.deviceName,
                         v->copy_path ? "copy path" : "direct import where possible");
                found = true;
            }
            free(qs);
        }
        free(avail);
    }
    free(devs);
    if (!found)
        log_warn("vulkan: no GPU can present to the overlay and import dma-bufs");
    return found;
}

static bool create_device(struct vulkan *v)
{
    const char *exts[6] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    };
    uint32_t n_exts = 4;
    if (v->has_foreign)
        exts[n_exts++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
    if (v->has_sync_fd)
        exts[n_exts++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = v->queue_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = n_exts,
        .ppEnabledExtensionNames = exts,
    };
    VK_TRY(vkCreateDevice(v->phys, &ci, NULL, &v->dev));
    vkGetDeviceQueue(v->dev, v->queue_family, 0, &v->queue);

    v->get_memory_fd_props =
        (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(v->dev, "vkGetMemoryFdPropertiesKHR");
    if (!v->get_memory_fd_props) {
        log_warn("vulkan: vkGetMemoryFdPropertiesKHR missing");
        return false;
    }
    v->get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(v->dev, "vkGetMemoryFdKHR");
    v->get_image_modifier = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(
        v->dev, "vkGetImageDrmFormatModifierPropertiesEXT");
    if (v->has_sync_fd) {
        v->import_semaphore_fd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(v->dev, "vkImportSemaphoreFdKHR");
        v->get_semaphore_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(v->dev, "vkGetSemaphoreFdKHR");
        v->has_sync_fd = v->import_semaphore_fd && v->get_semaphore_fd;
    }
    log_info("vulkan: implicit sync bridge (dma-buf sync files): %s", v->has_sync_fd ? "yes" : "no");
    return true;
}

static bool choose_surface_format(struct vulkan *v)
{
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(v->phys, v->surface, &n, NULL);
    if (n == 0)
        return false;
    VkSurfaceFormatKHR *fmts = xmalloc(n * sizeof *fmts);
    vkGetPhysicalDeviceSurfaceFormatsKHR(v->phys, v->surface, &n, fmts);
    v->surface_format = fmts[0];
    for (uint32_t i = 0; i < n; ++i)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM)
            v->surface_format = fmts[i];
    free(fmts);
    return true;
}

static bool shader_module(struct vulkan *v, const uint32_t *code, size_t size, VkShaderModule *out)
{
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = size,
        .pCode = code,
    };
    return vkCreateShaderModule(v->dev, &ci, NULL, out) == VK_SUCCESS;
}

static bool create_pipeline(struct vulkan *v)
{
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    if (!shader_module(v, kQuadVert, sizeof kQuadVert, &vs) || !shader_module(v, kQuadFrag, sizeof kQuadFrag, &fs)) {
        vkDestroyShaderModule(v->dev, vs, NULL);
        log_error("vulkan: shader module creation failed");
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = fs, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    // Premultiplied alpha (X's ARGB visuals are premultiplied).
    VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = 0xf,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend,
    };
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dyn,
    };
    VkGraphicsPipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pColorBlendState = &cb,
        .pDynamicState = &ds,
        .layout = v->pipeline_layout,
        .renderPass = v->render_pass,
    };
    VkResult r = vkCreateGraphicsPipelines(v->dev, VK_NULL_HANDLE, 1, &ci, NULL, &v->pipeline);
    vkDestroyShaderModule(v->dev, vs, NULL);
    vkDestroyShaderModule(v->dev, fs, NULL);
    if (r != VK_SUCCESS) {
        log_error("vulkan: pipeline creation failed (%d)", (int)r);
        return false;
    }
    return true;
}

static bool create_static_objects(struct vulkan *v)
{
    // Render pass: clear, draw, present. The format is fixed once the
    // first swapchain is known, so pick it now from the surface.
    if (!choose_surface_format(v))
        return false;

    VkAttachmentDescription att = {
        .format = v->surface_format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    };
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &ref,
    };
    VkSubpassDependency dep = {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    };
    VkRenderPassCreateInfo rp = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &att,
        .subpassCount = 1,
        .pSubpasses = &sub,
        .dependencyCount = 1,
        .pDependencies = &dep,
    };
    VK_TRY(vkCreateRenderPass(v->dev, &rp, NULL, &v->render_pass));

    // 1:1 pixel mapping → nearest sampling is exact and cheapest.
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    VK_TRY(vkCreateSampler(v->dev, &sci, NULL, &v->sampler));

    VkDescriptorSetLayoutBinding b = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        .pImmutableSamplers = &v->sampler,
    };
    VkDescriptorSetLayoutCreateInfo dl = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &b,
    };
    VK_TRY(vkCreateDescriptorSetLayout(v->dev, &dl, NULL, &v->set_layout));

    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_WINDOWS};
    VkDescriptorPoolCreateInfo dp = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = MAX_WINDOWS,
        .poolSizeCount = 1,
        .pPoolSizes = &ps,
    };
    VK_TRY(vkCreateDescriptorPool(v->dev, &dp, NULL, &v->pool));

    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float) * 4};
    VkPipelineLayoutCreateInfo pl = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &v->set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    VK_TRY(vkCreatePipelineLayout(v->dev, &pl, NULL, &v->pipeline_layout));

    if (!create_pipeline(v))
        return false;

    VkCommandPoolCreateInfo cp = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = v->queue_family,
    };
    VK_TRY(vkCreateCommandPool(v->dev, &cp, NULL, &v->cmd_pool));
    VkCommandBufferAllocateInfo ca = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 2,
    };
    VkCommandBuffer bufs[2];
    VK_TRY(vkAllocateCommandBuffers(v->dev, &ca, bufs));
    v->cmd = bufs[0];
    v->copy_cmd = bufs[1];

    VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VK_TRY(vkCreateSemaphore(v->dev, &sem, NULL, &v->image_ready));
    VK_TRY(vkCreateSemaphore(v->dev, &sem, NULL, &v->copy_done));
    if (v->has_sync_fd) {
        VkExportSemaphoreCreateInfo ex = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        VkSemaphoreCreateInfo esem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ex};
        VK_TRY(vkCreateSemaphore(v->dev, &esem, NULL, &v->copy_export));
    }
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    VK_TRY(vkCreateFence(v->dev, &fi, NULL, &v->in_flight));
    VK_TRY(vkCreateFence(v->dev, &fi, NULL, &v->copy_fence));
    return true;
}

static bool create_swapchain(struct vulkan *v)
{
    VkSurfaceCapabilitiesKHR caps;
    VK_TRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(v->phys, v->surface, &caps));
    v->extent = caps.currentExtent;
    if (v->extent.width == UINT32_MAX)
        v->extent = (VkExtent2D){(uint32_t)v->comp->width, (uint32_t)v->comp->height};

    uint32_t pn = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(v->phys, v->surface, &pn, NULL);
    VkPresentModeKHR *modes = xmalloc(pn * sizeof *modes);
    vkGetPhysicalDeviceSurfacePresentModesKHR(v->phys, v->surface, &pn, modes);
    bool has_immediate = false, has_mailbox = false;
    for (uint32_t i = 0; i < pn; ++i) {
        has_immediate |= modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR;
        has_mailbox |= modes[i] == VK_PRESENT_MODE_MAILBOX_KHR;
    }
    free(modes);
    // vsync: FIFO (tear-free, one frame per refresh, always available).
    // --no-vsync: immediate, else mailbox — lowest latency.
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!v->comp->opts.vsync)
        mode = has_immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR
             : has_mailbox   ? VK_PRESENT_MODE_MAILBOX_KHR
                             : VK_PRESENT_MODE_FIFO_KHR;

    uint32_t count = mode == VK_PRESENT_MODE_MAILBOX_KHR ? 3u : 2u;
    if (count < caps.minImageCount)
        count = caps.minImageCount;
    if (caps.maxImageCount && count > caps.maxImageCount)
        count = caps.maxImageCount;

    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha))
        alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;

    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = v->surface,
        .minImageCount = count,
        .imageFormat = v->surface_format.format,
        .imageColorSpace = v->surface_format.colorSpace,
        .imageExtent = v->extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform,
        .compositeAlpha = alpha,
        .presentMode = mode,
        .clipped = VK_TRUE,
    };
    VK_TRY(vkCreateSwapchainKHR(v->dev, &ci, NULL, &v->swapchain));

    uint32_t n = 0;
    vkGetSwapchainImagesKHR(v->dev, v->swapchain, &n, NULL);
    VkImage *images = xmalloc(n * sizeof *images);
    vkGetSwapchainImagesKHR(v->dev, v->swapchain, &n, images);

    v->frames = xmalloc(n * sizeof *v->frames);
    v->n_frames = n;
    bool ok = true;
    for (uint32_t i = 0; i < n && ok; ++i) {
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = v->surface_format.format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        VkFramebufferCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = v->render_pass,
            .attachmentCount = 1,
            .pAttachments = &v->frames[i].view,
            .width = v->extent.width,
            .height = v->extent.height,
            .layers = 1,
        };
        // One "render finished" semaphore per image: presentation may
        // still hold it after our fence signals.
        VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        ok = vkCreateImageView(v->dev, &vci, NULL, &v->frames[i].view) == VK_SUCCESS &&
             vkCreateFramebuffer(v->dev, &fci, NULL, &v->frames[i].framebuffer) == VK_SUCCESS &&
             vkCreateSemaphore(v->dev, &sem, NULL, &v->frames[i].render_done) == VK_SUCCESS;
    }
    free(images);
    if (!ok) {
        log_error("vulkan: swapchain image setup failed");
        return false;
    }
    log_info("vulkan: swapchain %ux%u, %u images, %s", v->extent.width, v->extent.height, n,
             mode == VK_PRESENT_MODE_MAILBOX_KHR     ? "mailbox"
             : mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate"
                                                     : "fifo");
    return true;
}

// The device must be idle.
static void destroy_swapchain(struct vulkan *v)
{
    pacer_stop(v);
    if (v->pacer.state == PACER_DONE && acquired(v->pacer.result)) {
        // The image is never drawn, so nothing waits for its semaphore, and
        // a pending semaphore can't be used to acquire again: replace it.
        VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkDestroySemaphore(v->dev, v->image_ready, NULL);
        v->image_ready = VK_NULL_HANDLE;
        VkResult r = vkCreateSemaphore(v->dev, &sem, NULL, &v->image_ready);
        if (r != VK_SUCCESS)
            fail(v, "semaphore creation", r);
    }
    v->pacer.state = PACER_IDLE;
    for (uint32_t i = 0; i < v->n_frames; ++i) {
        vkDestroyFramebuffer(v->dev, v->frames[i].framebuffer, NULL);
        vkDestroyImageView(v->dev, v->frames[i].view, NULL);
        vkDestroySemaphore(v->dev, v->frames[i].render_done, NULL);
    }
    free(v->frames);
    v->frames = NULL;
    v->n_frames = 0;
    if (v->swapchain)
        vkDestroySwapchainKHR(v->dev, v->swapchain, NULL);
    v->swapchain = VK_NULL_HANDLE;
}

static void recreate_swapchain(struct vulkan *v)
{
    pacer_stop(v);
    vkDeviceWaitIdle(v->dev);
    destroy_swapchain(v);
    create_swapchain(v);
}

// ------------------------------------------------------------------ import

static bool modifier_plane_count(struct vulkan *v, uint64_t modifier, uint32_t *planes)
{
    VkDrmFormatModifierPropertiesListEXT list = {.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &list};
    vkGetPhysicalDeviceFormatProperties2(v->phys, TEXTURE_FORMAT, &props);
    VkDrmFormatModifierPropertiesEXT *mods = xmalloc(list.drmFormatModifierCount * sizeof *mods);
    list.pDrmFormatModifierProperties = mods;
    vkGetPhysicalDeviceFormatProperties2(v->phys, TEXTURE_FORMAT, &props);
    bool found = false;
    for (uint32_t i = 0; i < list.drmFormatModifierCount && !found; ++i)
        if (mods[i].drmFormatModifier == modifier &&
            (mods[i].drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) {
            *planes = mods[i].drmFormatModifierPlaneCount;
            found = true;
        }
    free(mods);
    return found;
}

static uint32_t find_memory(struct vulkan *v, uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(v->phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static bool import_buffers(struct vulkan *v, const struct window *w, struct texture *t, uint16_t width,
                           uint16_t height, uint8_t bpp, uint64_t modifier, int nfd, const int *fds,
                           const uint32_t *strides, const uint32_t *offsets)
{
    uint32_t planes = 0;
    bool known = modifier_plane_count(v, modifier, &planes);
    log_debug("vulkan: import 0x%x: %ux%u bpp %u, %d fd(s), modifier 0x%016llx (%s, %u plane(s))", w->id, width,
              height, bpp, nfd, (unsigned long long)modifier, known ? "supported" : "unsupported", planes);
    if (bpp != 32 || nfd < 1 || modifier == DRM_FORMAT_MOD_INVALID || !known || planes > 4 || (int)planes > nfd)
        return false;

    VkSubresourceLayout layouts[4] = {0};
    for (uint32_t i = 0; i < planes; ++i) {
        layouts[i].offset = offsets[i];
        layouts[i].rowPitch = strides[i];
    }
    VkImageDrmFormatModifierExplicitCreateInfoEXT mod = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .drmFormatModifier = modifier,
        .drmFormatModifierPlaneCount = planes,
        .pPlaneLayouts = layouts,
    };
    VkExternalMemoryImageCreateInfo ext = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &mod,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &ext,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = TEXTURE_FORMAT,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_TRY(vkCreateImage(v->dev, &ici, NULL, &t->src));
    t->width = width;
    t->height = height;

    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(v->dev, t->src, &req);
    VkMemoryFdPropertiesKHR fdp = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    VK_TRY(v->get_memory_fd_props(v->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fds[0], &fdp));
    uint32_t bits = req.memoryTypeBits & fdp.memoryTypeBits;
    if (!bits) {
        log_debug("vulkan: import 0x%x: no compatible memory type", w->id);
        return false;
    }
    // A buffer smaller than Vulkan's layout would be read past its end
    // (GPU fault, device lost): use the copy path for it instead.
    off_t size = lseek(fds[0], 0, SEEK_END);
    if (size >= 0 && (VkDeviceSize)size < req.size) {
        log_debug("vulkan: import 0x%x: buffer is %lld bytes, image needs %llu", w->id, (long long)size,
                  (unsigned long long)req.size);
        return false;
    }

    int fd = dup(fds[0]);                   // Vulkan owns it on success
    VkImportMemoryFdInfoKHR imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = fd,
    };
    VkMemoryDedicatedAllocateInfo ded = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &imp,
        .image = t->src,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &ded,
        .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)__builtin_ctz(bits),
    };
    VkResult r = vkAllocateMemory(v->dev, &mai, NULL, &t->src_memory);
    if (r != VK_SUCCESS) {
        log_debug("vulkan: import 0x%x: vkAllocateMemory failed (%d)", w->id, (int)r);
        close(fd);
        return false;
    }
    VK_TRY(vkBindImageMemory(v->dev, t->src, t->src_memory, 0));
    return true;
}

static bool import(struct vulkan *v, const struct window *w, struct texture *t)
{
    xcb_generic_error_t *err = NULL;
    xcb_dri3_buffers_from_pixmap_reply_t *r =
        xcb_dri3_buffers_from_pixmap_reply(v->c, xcb_dri3_buffers_from_pixmap(v->c, w->pixmap), &err);
    if (!r) {
        log_debug("vulkan: BuffersFromPixmap failed (error %d)", err ? err->error_code : -1);
        free(err);
        return false;
    }
    int *fds = xcb_dri3_buffers_from_pixmap_reply_fds(v->c, r);
    const uint32_t *strides = xcb_dri3_buffers_from_pixmap_strides(r);
    const uint32_t *offsets = xcb_dri3_buffers_from_pixmap_offsets(r);
    const int nfd = r->nfd;

    bool ok = import_buffers(v, w, t, r->width, r->height, r->bpp, r->modifier, nfd, fds, strides, offsets);
    if (ok)
        t->dmabuf = fcntl(fds[0], F_DUPFD_CLOEXEC, 0);  // for sync files
    for (int i = 0; i < nfd; ++i)
        close(fds[i]);
    free(r);
    return ok;
}

// Private, optimally tiled copy (the only image we ever sample), its view
// and descriptor set. Shared by both paths.
static bool finish_texture(struct vulkan *v, const struct window *w, struct texture *t)
{
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = TEXTURE_FORMAT,
        .extent = {t->width, t->height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_TRY(vkCreateImage(v->dev, &ici, NULL, &t->image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(v->dev, t->image, &req);
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = find_memory(v, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    if (mai.memoryTypeIndex == UINT32_MAX)
        return false;
    VK_TRY(vkAllocateMemory(v->dev, &mai, NULL, &t->memory));
    VK_TRY(vkBindImageMemory(v->dev, t->image, t->memory, 0));

    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = t->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = TEXTURE_FORMAT,
        // Depth-24 windows have undefined alpha bits: force opaque.
        .components.a = window_has_alpha(w) ? VK_COMPONENT_SWIZZLE_IDENTITY : VK_COMPONENT_SWIZZLE_ONE,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VK_TRY(vkCreateImageView(v->dev, &vci, NULL, &t->view));

    VkDescriptorSetAllocateInfo dai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = v->pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &v->set_layout,
    };
    VK_TRY(vkAllocateDescriptorSets(v->dev, &dai, &t->set));
    VkDescriptorImageInfo dii = {VK_NULL_HANDLE, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = t->set,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &dii,
    };
    vkUpdateDescriptorSets(v->dev, 1, &wr, 0, NULL);
    return true;
}

// Allocate an image Vulkan can copy from, export it to X as a pixmap
// (DRI3 PixmapFromBuffers), and let X copy window contents into it.
// One GPU blit per damaged area; still zero CPU copies.
static bool create_shadow(struct vulkan *v, const struct window *w, struct texture *t)
{
    if (!v->get_memory_fd || !v->get_image_modifier)
        return false;
    const uint16_t width = (uint16_t)window_outer_width(w), height = (uint16_t)window_outer_height(w);

    // Single-plane modifiers both Vulkan and X accept.
    uint64_t *mods = NULL;
    uint32_t n_mods = 0;
    xcb_dri3_get_supported_modifiers_reply_t *sm = xcb_dri3_get_supported_modifiers_reply(
        v->c, xcb_dri3_get_supported_modifiers(v->c, compositor_root(v->comp), w->depth, 32), NULL);
    if (sm) {
        const uint64_t *lists[2] = {xcb_dri3_get_supported_modifiers_window_modifiers(sm),
                                    xcb_dri3_get_supported_modifiers_screen_modifiers(sm)};
        int lens[2] = {xcb_dri3_get_supported_modifiers_window_modifiers_length(sm),
                       xcb_dri3_get_supported_modifiers_screen_modifiers_length(sm)};
        mods = xmalloc((size_t)(lens[0] + lens[1]) * sizeof *mods);
        for (int l = 0; l < 2; ++l)
            for (int i = 0; i < lens[l]; ++i) {
                uint32_t planes = 0;
                bool dup_mod = false;
                for (uint32_t j = 0; j < n_mods; ++j)
                    dup_mod |= mods[j] == lists[l][i];
                if (!dup_mod && modifier_plane_count(v, lists[l][i], &planes) && planes == 1)
                    mods[n_mods++] = lists[l][i];
            }
        free(sm);
    }
    uint64_t linear = 0;                    // DRM_FORMAT_MOD_LINEAR
    VkImageDrmFormatModifierListCreateInfoEXT list = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .drmFormatModifierCount = n_mods ? n_mods : 1,
        .pDrmFormatModifiers = n_mods ? mods : &linear,
    };
    VkExternalMemoryImageCreateInfo ext = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &list,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &ext,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = TEXTURE_FORMAT,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkResult cr = vkCreateImage(v->dev, &ici, NULL, &t->src);
    free(mods);
    if (cr != VK_SUCCESS) {
        log_error("vulkan: shadow image creation failed (%d)", (int)cr);
        return false;
    }
    t->width = width;
    t->height = height;

    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(v->dev, t->src, &req);
    uint32_t type = find_memory(v, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX)
        return false;
    VkExportMemoryAllocateInfo exp = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkMemoryDedicatedAllocateInfo ded = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &exp,
        .image = t->src,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &ded,
        .allocationSize = req.size,
        .memoryTypeIndex = type,
    };
    VK_TRY(vkAllocateMemory(v->dev, &mai, NULL, &t->src_memory));
    VK_TRY(vkBindImageMemory(v->dev, t->src, t->src_memory, 0));

    VkImageDrmFormatModifierPropertiesEXT mod = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
    VK_TRY(v->get_image_modifier(v->dev, t->src, &mod));
    VkImageSubresource sub = {VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    VkSubresourceLayout layout;
    vkGetImageSubresourceLayout(v->dev, t->src, &sub, &layout);
    VkMemoryGetFdInfoKHR gi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = t->src_memory,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    int fd = -1;
    VK_TRY(v->get_memory_fd(v->dev, &gi, &fd));

    t->shadow = xcb_generate_id(v->c);
    t->depth = w->depth;
    t->dmabuf = fcntl(fd, F_DUPFD_CLOEXEC, 0);   // ours, for sync files
    int32_t fds[1] = {fd};                      // xcb sends and closes it
    xcb_generic_error_t *err = xcb_request_check(
        v->c, xcb_dri3_pixmap_from_buffers_checked(v->c, t->shadow, compositor_root(v->comp), 1, width, height,
                                                   (uint32_t)layout.rowPitch, (uint32_t)layout.offset, 0, 0, 0, 0,
                                                   0, 0, w->depth, 32, mod.drmFormatModifier, fds));
    if (err) {
        log_debug("vulkan: PixmapFromBuffers failed (error %d)", err->error_code);
        free(err);
        t->shadow = XCB_NONE;
        return false;
    }
    log_debug("vulkan: window 0x%x uses the copy path (modifier 0x%016llx)", w->id,
              (unsigned long long)mod.drmFormatModifier);
    return true;
}

static void destroy_texture(struct vulkan *v, struct texture *t)
{
    if (t->shadow)
        xcb_free_pixmap(v->c, t->shadow);
    if (t->dmabuf >= 0)
        close(t->dmabuf);
    if (t->set)
        vkFreeDescriptorSets(v->dev, v->pool, 1, &t->set);
    vkDestroyImageView(v->dev, t->view, NULL);
    vkDestroyImage(v->dev, t->image, NULL);
    vkFreeMemory(v->dev, t->memory, NULL);
    vkDestroyImage(v->dev, t->src, NULL);
    vkFreeMemory(v->dev, t->src_memory, NULL);
    *t = (struct texture){.dmabuf = -1, .fresh = true};
}

// Free textures of released windows. Every submission must have completed.
static void free_retired(struct vulkan *v)
{
    while (v->retired) {
        struct texture *t = v->retired;
        v->retired = t->next;
        destroy_texture(v, t);
        free(t);
    }
}

// Copy path: blit the damaged parts of each window into its shadow, then
// wait until X has executed the copies before the GPU reads them.
static void update_shadows(struct vulkan *v, struct window **all, size_t n, xcb_xfixes_region_t damage)
{
    bool any = false;
    for (size_t i = 0; i < n; ++i) {
        const struct window *w = all[i];
        struct texture *t = w->backend_data;
        if (!t || !t->shadow || !(t->fresh || w->content_changed))
            continue;
        xcb_gcontext_t *gc = &v->copy_gcs[t->depth];
        if (!*gc) {
            *gc = xcb_generate_id(v->c);
            uint32_t no_exposures = 0;
            xcb_create_gc(v->c, *gc, t->shadow, XCB_GC_GRAPHICS_EXPOSURES, &no_exposures);
        }
        // New shadow: copy everything once; afterwards only damage.
        xcb_xfixes_set_gc_clip_region(v->c, *gc, t->fresh ? XCB_NONE : damage, (int16_t)-w->x, (int16_t)-w->y);
        xcb_copy_area(v->c, w->pixmap, t->shadow, *gc, 0, 0, 0, 0, (uint16_t)window_outer_width(w),
                      (uint16_t)window_outer_height(w));
        any = true;
    }
    if (any)
        free(xcb_get_input_focus_reply(v->c, xcb_get_input_focus(v->c), NULL));
}

// ------------------------------------------------------------------- copy

static VkImageMemoryBarrier image_barrier(VkImage img, VkImageLayout from, VkImageLayout to, uint32_t src_q,
                                          uint32_t dst_q, VkAccessFlags src_a, VkAccessFlags dst_a)
{
    return (VkImageMemoryBarrier){
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = src_q,
        .dstQueueFamilyIndex = dst_q,
        .srcAccessMask = src_a,
        .dstAccessMask = dst_a,
    };
}

// Import the X side's pending writes to `t` as a semaphore to wait on.
static bool import_write_fence(struct vulkan *v, struct texture *t, size_t slot, VkSemaphore *out)
{
    struct dma_buf_export_sync_file ex = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    if (ioctl(t->dmabuf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) != 0 || ex.fd < 0)
        return false;
    if (slot == v->n_import_sems) {
        VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore sem;
        if (vkCreateSemaphore(v->dev, &sci, NULL, &sem) != VK_SUCCESS) {
            close(ex.fd);
            return false;
        }
        VkSemaphore *grown = realloc(v->import_sems, (v->n_import_sems + 1) * sizeof *grown);
        if (!grown) {
            vkDestroySemaphore(v->dev, sem, NULL);
            close(ex.fd);
            return false;
        }
        v->import_sems = grown;
        v->import_sems[v->n_import_sems++] = sem;
    }
    VkImportSemaphoreFdInfoKHR imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = v->import_sems[slot],
        .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        .fd = ex.fd,                            // Vulkan owns it on success
    };
    if (v->import_semaphore_fd(v->dev, &imp) != VK_SUCCESS) {
        close(ex.fd);
        return false;
    }
    *out = imp.semaphore;
    return true;
}

// Copy every changed window from its shared buffer into its private
// image. Waits only for the X side's pending writes (implicit sync via
// sync files) — never for presentation — and publishes our reads back
// to the buffers so X's next writes wait just for this short copy.
static void copy_changed(struct vulkan *v, struct window **all, size_t n)
{
    struct texture **todo = xmalloc(n * sizeof *todo);
    size_t n_todo = 0;
    for (size_t i = 0; i < n; ++i) {
        struct texture *t = all[i]->backend_data;
        if (t && (t->fresh || all[i]->content_changed))
            todo[n_todo++] = t;
    }
    if (n_todo == 0) {
        free(todo);
        return;
    }

    if (!wait_fence(v, v->copy_fence)) {
        free(todo);
        return;
    }
    vkResetFences(v->dev, 1, &v->copy_fence);

    // Wait for X's writes: dma-buf write fences → temporary semaphores.
    VkSemaphore *waits = xmalloc(n_todo * sizeof *waits);
    VkPipelineStageFlags *stages = xmalloc(n_todo * sizeof *stages);
    uint32_t n_waits = 0;
    if (v->has_sync_fd)
        for (size_t i = 0; i < n_todo; ++i)
            if (todo[i]->dmabuf >= 0 && import_write_fence(v, todo[i], n_waits, &waits[n_waits]))
                stages[n_waits++] = VK_PIPELINE_STAGE_TRANSFER_BIT;

    const uint32_t foreign = v->has_foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    vkResetCommandBuffer(v->copy_cmd, 0);
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(v->copy_cmd, &bi);

    VkImageMemoryBarrier *pre = xmalloc(2 * n_todo * sizeof *pre);
    VkImageMemoryBarrier *post = xmalloc(2 * n_todo * sizeof *post);
    for (size_t i = 0; i < n_todo; ++i) {
        struct texture *t = todo[i];
        // Shared buffer: take it from the X side; private: discard & write.
        pre[2 * i] = image_barrier(t->src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, foreign,
                                   v->queue_family, 0, VK_ACCESS_TRANSFER_READ_BIT);
        pre[2 * i + 1] = image_barrier(t->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, 0,
                                       VK_ACCESS_TRANSFER_WRITE_BIT);
        post[2 * i] = image_barrier(t->src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                    v->queue_family, foreign, VK_ACCESS_TRANSFER_READ_BIT, 0);
        post[2 * i + 1] = image_barrier(t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                                        VK_QUEUE_FAMILY_IGNORED, VK_ACCESS_TRANSFER_WRITE_BIT,
                                        VK_ACCESS_SHADER_READ_BIT);
    }
    vkCmdPipelineBarrier(v->copy_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL,
                         0, NULL, (uint32_t)(2 * n_todo), pre);
    for (size_t i = 0; i < n_todo; ++i) {
        struct texture *t = todo[i];
        VkImageCopy region = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .extent = {t->width, t->height, 1},
        };
        vkCmdCopyImage(v->copy_cmd, t->src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        t->fresh = false;
    }
    vkCmdPipelineBarrier(v->copy_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0,
                         NULL, (uint32_t)(2 * n_todo), post);
    vkEndCommandBuffer(v->copy_cmd);
    free(pre);
    free(post);

    VkSemaphore signals[2] = {v->copy_done, v->copy_export};
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = n_waits,
        .pWaitSemaphores = waits,
        .pWaitDstStageMask = stages,
        .commandBufferCount = 1,
        .pCommandBuffers = &v->copy_cmd,
        .signalSemaphoreCount = v->has_sync_fd ? 2 : 1,
        .pSignalSemaphores = signals,
    };
    VkResult r = vkQueueSubmit(v->queue, 1, &si, v->copy_fence);
    free(waits);
    free(stages);
    if (r != VK_SUCCESS) {
        fail(v, "copy submission", r);
        free(todo);
        return;
    }
    v->copy_pending = true;

    // Publish our reads: X's next writes to these buffers wait for the
    // copy (microseconds), not for our vblank-paced presentation.
    if (v->has_sync_fd) {
        VkSemaphoreGetFdInfoKHR gi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
            .semaphore = v->copy_export,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        int fd = -1;
        if (v->get_semaphore_fd(v->dev, &gi, &fd) == VK_SUCCESS && fd >= 0) {
            for (size_t i = 0; i < n_todo; ++i)
                if (todo[i]->dmabuf >= 0) {
                    struct dma_buf_import_sync_file im = {.flags = DMA_BUF_SYNC_READ, .fd = fd};
                    ioctl(todo[i]->dmabuf, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &im);
                }
            close(fd);
        }
    }
    free(todo);
}

// ------------------------------------------------------------------- frame

// Draw into the image the pacer acquired. Returns false if the frame did not
// reach the screen because the swapchain had to be recreated.
static bool draw_frame(struct vulkan *v, struct window **all, size_t n)
{
    const uint32_t idx = v->pacer.image;
    VkResult r;
    vkResetFences(v->dev, 1, &v->in_flight);

    vkResetCommandBuffer(v->cmd, 0);
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(v->cmd, &bi);

    uint32_t bg = v->comp->opts.background;
    VkClearValue clear = {.color = {{((bg >> 16) & 0xff) / 255.0f, ((bg >> 8) & 0xff) / 255.0f,
                                     (bg & 0xff) / 255.0f, 1.0f}}};
    VkRenderPassBeginInfo rb = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = v->render_pass,
        .framebuffer = v->frames[idx].framebuffer,
        .renderArea.extent = v->extent,
        .clearValueCount = 1,
        .pClearValues = &clear,
    };
    vkCmdBeginRenderPass(v->cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->pipeline);
    VkViewport vp = {0, 0, (float)v->extent.width, (float)v->extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, v->extent};
    vkCmdSetViewport(v->cmd, 0, 1, &vp);
    vkCmdSetScissor(v->cmd, 0, 1, &sc);

    const float sx = 2.0f / (float)v->extent.width, sy = 2.0f / (float)v->extent.height;
    for (size_t i = 0; i < n; ++i) {
        const struct window *w = all[i];
        const struct texture *t = w->backend_data;
        if (!t)
            continue;
        vkCmdBindDescriptorSets(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->pipeline_layout, 0, 1, &t->set, 0,
                                NULL);
        // The wallpaper is tiled like X does; windows are drawn once.
        const int ow = window_outer_width(w), oh = window_outer_height(w);
        const bool tile = w == &v->wallpaper && ow > 0 && oh > 0;
        for (int y = w->y; y < (tile ? (int)v->extent.height : w->y + 1); y += oh)
            for (int x = w->x; x < (tile ? (int)v->extent.width : w->x + 1); x += ow) {
                float rect[4] = {x * sx - 1.0f, y * sy - 1.0f, (x + ow) * sx - 1.0f, (y + oh) * sy - 1.0f};
                vkCmdPushConstants(v->cmd, v->pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof rect, rect);
                vkCmdDraw(v->cmd, 4, 1, 0, 0);
            }
    }
    vkCmdEndRenderPass(v->cmd);
    vkEndCommandBuffer(v->cmd);

    VkSemaphore waits[2] = {v->image_ready, v->copy_done};
    VkPipelineStageFlags stages[2] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT};
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = v->copy_pending ? 2 : 1,
        .pWaitSemaphores = waits,
        .pWaitDstStageMask = stages,
        .commandBufferCount = 1,
        .pCommandBuffers = &v->cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &v->frames[idx].render_done,
    };
    r = vkQueueSubmit(v->queue, 1, &si, v->in_flight);
    if (r != VK_SUCCESS) {
        fail(v, "frame submission", r);
        return true;
    }
    v->copy_pending = false;

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &v->frames[idx].render_done,
        .swapchainCount = 1,
        .pSwapchains = &v->swapchain,
        .pImageIndices = &idx,
    };
    r = vkQueuePresentKHR(v->queue, &pi);
    v->pacer.state = PACER_IDLE;
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
        recreate_swapchain(v);
        return r == VK_SUBOPTIMAL_KHR;      // suboptimal frames are still shown
    }
    if (r != VK_SUCCESS)
        fail(v, "present", r);
    else
        pacer_start(v);                     // the next image, ahead of time
    return true;
}

// The root background pixmap (_XROOTPMAP_ID) is shared like a window.
static void bind_wallpaper(struct vulkan *v)
{
    vk_release(&v->base, &v->wallpaper);
    v->wallpaper = (struct window){0};
    if (!v->comp->wallpaper)
        return;
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(v->c, xcb_get_geometry(v->c, v->comp->wallpaper), NULL);
    if (!g)
        return;
    v->wallpaper.pixmap = v->comp->wallpaper;
    v->wallpaper.width = g->width;
    v->wallpaper.height = g->height;
    v->wallpaper.depth = g->depth;
    v->wallpaper.visual = v->comp->screen->root_visual;
    v->wallpaper.mapped = true;
    free(g);
    vk_bind(&v->base, &v->wallpaper);
}

// ------------------------------------------------------- backend interface

static bool vk_init(struct backend *b, struct compositor *comp)
{
    struct vulkan *v = (struct vulkan *)b;
    v->comp = comp;
    v->c = comp->conn;
    if (!(check_dri3(v) && create_instance(v) && create_surface(v) && pick_device(v) && create_device(v) &&
          create_static_objects(v) && create_swapchain(v) && pacer_init(v)))
        return false;
    bind_wallpaper(v);
    return true;
}

static void vk_bind(struct backend *b, struct window *w)
{
    struct vulkan *v = (struct vulkan *)b;
    struct texture *t = xmalloc(sizeof *t);
    *t = (struct texture){.dmabuf = -1, .fresh = true};
    bool ok = !v->copy_path && import(v, w, t);
    if (!ok) {
        destroy_texture(v, t);
        ok = create_shadow(v, w, t);
    }
    if (!ok || !finish_texture(v, w, t)) {
        destroy_texture(v, t);
        free(t);
        if (!v->warned_import) {
            log_warn("vulkan: could not share a window pixmap with the GPU; such windows are not drawn");
            v->warned_import = true;
        }
        return;
    }
    w->backend_data = t;
}

static void vk_release(struct backend *b, struct window *w)
{
    struct vulkan *v = (struct vulkan *)b;
    struct texture *t = w->backend_data;
    if (!t)
        return;
    w->backend_data = NULL;
    t->next = v->retired;                   // the last frame may still be using it
    v->retired = t;
}

static bool vk_busy(struct backend *b)
{
    struct vulkan *v = (struct vulkan *)b;
    if (v->failed || !v->swapchain)
        return false;                       // paint() has nothing to wait for
    switch (pacer_state(v)) {
    case PACER_IDLE:
        pacer_start(v);
        return true;
    case PACER_WAITING:
        return true;
    case PACER_DONE:
        break;
    }
    if (acquired(v->pacer.result))
        return false;
    if (v->pacer.result == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain(v);
        if (v->swapchain)
            pacer_start(v);
        return v->swapchain != VK_NULL_HANDLE;
    }
    fail(v, v->pacer.what, v->pacer.result);
    return false;
}

static bool vk_paint(struct backend *b, struct window **stack, size_t n, xcb_xfixes_region_t damage)
{
    struct vulkan *v = (struct vulkan *)b;
    if (v->failed || !v->swapchain)
        return true;
    // busy() said no, so the pacer is done: it has waited for the fences of
    // the previous frame and holds an image for this one.
    free_retired(v);
    struct window **all = xmalloc((n + 1) * sizeof *all);  // wallpaper first, then windows
    size_t n_all = 0;
    if (v->wallpaper.backend_data)
        all[n_all++] = &v->wallpaper;
    memcpy(all + n_all, stack, n * sizeof *all);
    n_all += n;

    update_shadows(v, all, n_all, damage);
    copy_changed(v, all, n_all);
    bool shown = v->failed || draw_frame(v, all, n_all);
    free(all);
    if (v->copy_pending && !v->failed) {
        // The frame wasn't submitted: consume the copy's signal anyway
        // so the binary semaphore can be signalled again next frame.
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &v->copy_done,
            .pWaitDstStageMask = &stage,
        };
        vkQueueSubmit(v->queue, 1, &si, VK_NULL_HANDLE);
        v->copy_pending = false;
    }
    return shown;
}

static void vk_output_released(struct backend *b)
{
    struct vulkan *v = (struct vulkan *)b;
    pacer_stop(v);
    vkDeviceWaitIdle(v->dev);
    vk_release(b, &v->wallpaper);
    free_retired(v);
    destroy_swapchain(v);
    vkDestroySurfaceKHR(v->instance, v->surface, NULL);
    v->surface = VK_NULL_HANDLE;
}

static void vk_output_changed(struct backend *b)
{
    struct vulkan *v = (struct vulkan *)b;
    // Overlay window may be new (after unredirect) or resized.
    vk_output_released(b);
    VkBool32 ok = VK_FALSE;
    if (!create_surface(v) ||
        vkGetPhysicalDeviceSurfaceSupportKHR(v->phys, v->queue_family, v->surface, &ok) != VK_SUCCESS || !ok ||
        !create_swapchain(v))
        log_error("vulkan: cannot recreate the swapchain; output will freeze");
    bind_wallpaper(v);
}

static bool vk_failed(struct backend *b) { return ((struct vulkan *)b)->failed; }

static void vk_destroy(struct backend *b)
{
    struct vulkan *v = (struct vulkan *)b;
    pacer_finish(v);
    if (v->dev) {
        vkDeviceWaitIdle(v->dev);
        vk_release(b, &v->wallpaper);
        free_retired(v);
    }
    for (int d = 0; d < 256; ++d)
        if (v->copy_gcs[d])
            xcb_free_gc(v->c, v->copy_gcs[d]);
    if (v->dev) {
        destroy_swapchain(v);
        vkDestroyFence(v->dev, v->in_flight, NULL);
        vkDestroyFence(v->dev, v->copy_fence, NULL);
        vkDestroySemaphore(v->dev, v->image_ready, NULL);
        vkDestroySemaphore(v->dev, v->copy_done, NULL);
        vkDestroySemaphore(v->dev, v->copy_export, NULL);
        for (size_t i = 0; i < v->n_import_sems; ++i)
            vkDestroySemaphore(v->dev, v->import_sems[i], NULL);
        vkDestroyCommandPool(v->dev, v->cmd_pool, NULL);
        vkDestroyPipeline(v->dev, v->pipeline, NULL);
        vkDestroyPipelineLayout(v->dev, v->pipeline_layout, NULL);
        vkDestroyDescriptorPool(v->dev, v->pool, NULL);
        vkDestroyDescriptorSetLayout(v->dev, v->set_layout, NULL);
        vkDestroySampler(v->dev, v->sampler, NULL);
        vkDestroyRenderPass(v->dev, v->render_pass, NULL);
        vkDestroyDevice(v->dev, NULL);
    }
    if (v->instance) {
        if (v->surface)
            vkDestroySurfaceKHR(v->instance, v->surface, NULL);
        vkDestroyInstance(v->instance, NULL);
    }
    free(v->import_sems);
    free(v);
}

struct backend *vulkan_backend_create(void)
{
    struct vulkan *v = xmalloc(sizeof *v);
    v->base = (struct backend){
        .name = "vulkan",
        .wake_fd = -1,
        .init = vk_init,
        .destroy = vk_destroy,
        .bind = vk_bind,
        .release = vk_release,
        .paint = vk_paint,
        .busy = vk_busy,
        .output_changed = vk_output_changed,
        .output_released = vk_output_released,
        .failed = vk_failed,
    };
    return &v->base;
}
