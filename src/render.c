/* Vulkan renderer: one pipeline, instanced quads, batched uploads. */
#include "asterm.h"
#define VK_USE_PLATFORM_WAYLAND_KHR
#include <wayland-client.h>
#include <vulkan/vulkan.h>

static const uint32_t vert_spv[] =
#include "quad.vert.inc"
    ;
static const uint32_t frag_spv[] =
#include "quad.frag.inc"
    ;

#define VKC(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) die("%s failed: %d", #x, _r); } while (0)
#define NFRAMES 2
#define ATLAS 2048

typedef struct { VkBuffer b; VkDeviceMemory m; void *map; size_t size; } Buffer;

struct Tex {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkDescriptorSet ds;
    int w, h;
    bool ready;      /* layout is SHADER_READ_ONLY */
    uint64_t stamp;
    /* GL interop (video): memory exported to mpv's GL renderer */
    bool shared;
    VkSemaphore gl_done, vk_done;
};

typedef struct { float x, y, w, h, u0, v0, u1, v1; uint32_t color, mode; } Inst;
typedef struct { Inst *v; int n, cap; } InstList;
typedef struct { Tex *t; Inst in; bool above; } ImgDraw;

typedef struct {
    Tex *t;
    int x, y, w, h;
    uint8_t *data;
    bool clear;
} Upload;

typedef struct { int kind; void *p; uint64_t after; } Deferred; /* kind 0 tex, 1 buffer(Buffer*) */
typedef struct { Tex *t; uint64_t after; void (*done)(void *); void *ud; } SharedRel;

typedef struct {
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    VkSemaphore acq;
    Buffer inst, stage;
    uint64_t number;
} Frame;

static struct {
    VkInstance inst;
    VkSurfaceKHR surf;
    VkPhysicalDevice pd;
    VkPhysicalDeviceMemoryProperties mp;
    VkDevice dev;
    VkQueue q;
    uint32_t qf;
    VkSwapchainKHR sc;
    VkFormat fmt;
    VkExtent2D ext;
    uint32_t nimg, cur_img;
    VkImage imgs[8];
    VkImageView views[8];
    VkFramebuffer fbs[8];
    VkSemaphore done[8];
    VkRenderPass rp;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dpool;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkSampler nearest, linear;
    Tex *atlas;
    Frame fr[NFRAMES];
    int fi;
    uint64_t submitted, completed;
    int w, h;
    bool dirty_sc, premul;
    VkClearColorValue clear;
    InstList layer[L_COUNT];
    ImgDraw *imgs_d;
    int nimgs_d, capimgs_d;
    Upload *ups;
    int nups, capups;
    Deferred *defs;
    int ndefs, capdefs;
    /* interop */
    bool interop;
    uint8_t uuid[16];
    char render_node[64];
    PFN_vkGetMemoryFdKHR getMemoryFd;
    PFN_vkGetSemaphoreFdKHR getSemaphoreFd;
    Tex *acq[16];
    int nacq;
    SharedRel rel[32];
    int nrel;
} R;

/* ------------------------------------------------------------ memory helpers */
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < R.mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (R.mp.memoryTypes[i].propertyFlags & want) == want) return i;
    die("no suitable vulkan memory type");
    return 0;
}

static void buf_create(Buffer *b, size_t size, VkBufferUsageFlags usage) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
    VKC(vkCreateBuffer(R.dev, &bi, NULL, &b->b));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(R.dev, b->b, &req);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VKC(vkAllocateMemory(R.dev, &ai, NULL, &b->m));
    vkBindBufferMemory(R.dev, b->b, b->m, 0);
    VKC(vkMapMemory(R.dev, b->m, 0, VK_WHOLE_SIZE, 0, &b->map));
    b->size = size;
}

static void buf_destroy(Buffer *b) {
    if (!b->b) return;
    vkDestroyBuffer(R.dev, b->b, NULL);
    vkFreeMemory(R.dev, b->m, NULL);
    memset(b, 0, sizeof *b);
}

static void defer(int kind, void *p) {
    if (R.ndefs == R.capdefs) { R.capdefs = MAX(16, R.capdefs * 2); R.defs = xrealloc(R.defs, R.capdefs * sizeof(Deferred)); }
    R.defs[R.ndefs++] = (Deferred){kind, p, R.submitted};
}

static void tex_free_now(Tex *t) {
    if (t->gl_done) vkDestroySemaphore(R.dev, t->gl_done, NULL);
    if (t->vk_done) vkDestroySemaphore(R.dev, t->vk_done, NULL);
    vkFreeDescriptorSets(R.dev, R.dpool, 1, &t->ds);
    vkDestroyImageView(R.dev, t->view, NULL);
    vkDestroyImage(R.dev, t->img, NULL);
    vkFreeMemory(R.dev, t->mem, NULL);
    free(t);
}

static void run_deferred(bool all) {
    int j = 0;
    for (int i = 0; i < R.ndefs; i++) {
        Deferred *d = &R.defs[i];
        if (all || d->after <= R.completed) {
            if (d->kind == 0) tex_free_now(d->p);
            else { buf_destroy(d->p); free(d->p); }
        } else R.defs[j++] = *d;
    }
    R.ndefs = j;
}

/* ------------------------------------------------------------ textures */
static void push_up(Upload u) {
    if (R.nups == R.capups) { R.capups = MAX(64, R.capups * 2); R.ups = xrealloc(R.ups, R.capups * sizeof(Upload)); }
    R.ups[R.nups++] = u;
}

static Tex *tex_new(int w, int h, VkFormat fmt, VkSampler samp) {
    Tex *t = xcalloc(1, sizeof *t);
    t->w = w;
    t->h = h;
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
        .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VKC(vkCreateImage(R.dev, &ii, NULL, &t->img));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(R.dev, t->img, &req);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VKC(vkAllocateMemory(R.dev, &ai, NULL, &t->mem));
    vkBindImageMemory(R.dev, t->img, t->mem, 0);
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VKC(vkCreateImageView(R.dev, &vi, NULL, &t->view));
    VkDescriptorSetAllocateInfo da = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = R.dpool,
        .descriptorSetCount = 1, .pSetLayouts = &R.dsl};
    VKC(vkAllocateDescriptorSets(R.dev, &da, &t->ds));
    VkDescriptorImageInfo dii = {samp, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = t->ds, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii};
    vkUpdateDescriptorSets(R.dev, 1, &wr, 0, NULL);
    return t;
}

Tex *tex_create(int w, int h, const uint8_t *rgba, bool bgra) {
    Tex *t = tex_new(w, h, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, R.linear);
    if (rgba) {
        size_t n = (size_t)w * h * 4;
        uint8_t *copy = xmalloc(n);
        memcpy(copy, rgba, n);
        push_up((Upload){t, 0, 0, w, h, copy, false});
    } else push_up((Upload){.t = t, .clear = true});
    return t;
}

void tex_upload(Tex *t, const uint8_t *rgba) {
    size_t n = (size_t)t->w * t->h * 4;
    uint8_t *copy = xmalloc(n);
    memcpy(copy, rgba, n);
    push_up((Upload){t, 0, 0, t->w, t->h, copy, false});
}

void tex_destroy(Tex *t) {
    if (!t) return;
    for (int i = 0; i < R.nups; i++)
        if (R.ups[i].t == t) { free(R.ups[i].data); R.ups[i] = R.ups[--R.nups]; i--; }
    for (int i = 0; i < R.nacq; i++)
        if (R.acq[i] == t) R.acq[i--] = R.acq[--R.nacq];
    for (int i = 0; i < R.nrel; i++)
        if (R.rel[i].t == t) R.rel[i--] = R.rel[--R.nrel];
    defer(0, t);
}

/* ------------------------------------------------------------ GL interop (hardware video) */
bool r_gpu_info(uint8_t uuid[16], char *node, size_t n) {
    if (!R.interop) return false;
    memcpy(uuid, R.uuid, 16);
    snprintf(node, n, "%s", R.render_node);
    return true;
}

Tex *tex_create_shared(int w, int h, int *memfd, uint64_t *memsize, int *gl_done_fd, int *vk_done_fd) {
    if (!R.interop) return NULL;
    Tex *t = xcalloc(1, sizeof *t);
    t->w = w;
    t->h = h;
    t->shared = true;
    VkExternalMemoryImageCreateInfo emi = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &emi, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    if (vkCreateImage(R.dev, &ii, NULL, &t->img) != VK_SUCCESS) { free(t); return NULL; }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(R.dev, t->img, &req);
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = t->img};
    VkExportMemoryAllocateInfo exp = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &exp, .allocationSize = req.size,
        .memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VKC(vkAllocateMemory(R.dev, &ai, NULL, &t->mem));
    vkBindImageMemory(R.dev, t->img, t->mem, 0);
    VkMemoryGetFdInfoKHR mfi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = t->mem,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VKC(R.getMemoryFd(R.dev, &mfi, memfd));
    *memsize = req.size;
    VkExportSemaphoreCreateInfo esi = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &esi};
    VKC(vkCreateSemaphore(R.dev, &sci, NULL, &t->gl_done));
    VKC(vkCreateSemaphore(R.dev, &sci, NULL, &t->vk_done));
    VkSemaphoreGetFdInfoKHR sfi = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = t->gl_done,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT};
    VKC(R.getSemaphoreFd(R.dev, &sfi, gl_done_fd));
    sfi.semaphore = t->vk_done;
    VKC(R.getSemaphoreFd(R.dev, &sfi, vk_done_fd));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VKC(vkCreateImageView(R.dev, &vi, NULL, &t->view));
    VkDescriptorSetAllocateInfo da = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = R.dpool,
        .descriptorSetCount = 1, .pSetLayouts = &R.dsl};
    VKC(vkAllocateDescriptorSets(R.dev, &da, &t->ds));
    VkDescriptorImageInfo dii = {R.linear, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = t->ds, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii};
    vkUpdateDescriptorSets(R.dev, 1, &wr, 0, NULL);
    return t;
}

/* GL finished a frame in t: the next submitted frame waits on gl_done and acquires the image */
void tex_shared_acquire(Tex *t) {
    if (R.nacq < (int)ARRLEN(R.acq)) R.acq[R.nacq++] = t;
    t->ready = true;
}

/* t is no longer drawn: once every frame that sampled it has completed, hand it back to GL */
void tex_shared_release(Tex *t, void (*done)(void *), void *ud) {
    if (R.nrel < (int)ARRLEN(R.rel)) R.rel[R.nrel++] = (SharedRel){t, R.submitted, done, ud};
}

void r_atlas_upload(int x, int y, int w, int h, const uint8_t *rgba) {
    if (!R.atlas) return;
    uint8_t *copy = xmalloc((size_t)w * h * 4);
    memcpy(copy, rgba, (size_t)w * h * 4);
    push_up((Upload){R.atlas, x, y, w, h, copy, false});
}

void r_atlas_clear(void) {
    if (!R.atlas) return; /* renderer not up yet: atlas starts cleared */
    for (int i = 0; i < R.nups; i++)
        if (R.ups[i].t == R.atlas) { free(R.ups[i].data); R.ups[i] = R.ups[--R.nups]; i--; }
    push_up((Upload){.t = R.atlas, .clear = true});
}

int r_atlas_size(void) { return ATLAS; }

/* ------------------------------------------------------------ swapchain */
static void sc_destroy(void) {
    for (uint32_t i = 0; i < R.nimg; i++) {
        vkDestroyFramebuffer(R.dev, R.fbs[i], NULL);
        vkDestroyImageView(R.dev, R.views[i], NULL);
        vkDestroySemaphore(R.dev, R.done[i], NULL);
    }
    R.nimg = 0;
}

static bool sc_create(void) {
    vkDeviceWaitIdle(R.dev);
    VkSurfaceCapabilitiesKHR caps;
    VKC(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(R.pd, R.surf, &caps));
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFF) ext = (VkExtent2D){R.w, R.h};
    ext.width = CLAMP(ext.width, caps.minImageExtent.width, caps.maxImageExtent.width);
    ext.height = CLAMP(ext.height, caps.minImageExtent.height, caps.maxImageExtent.height);
    if (!ext.width || !ext.height) return false;

    uint32_t n = 0;
    VkPresentModeKHR modes[16];
    n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(R.pd, R.surf, &n, modes);
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < n; i++) {
        /* frames are paced by wl_surface.frame, so mailbox never blocks the event loop */
        if (cfg.vsync && modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) pm = modes[i];
        if (!cfg.vsync && modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) pm = modes[i];
    }
    VkCompositeAlphaFlagBitsKHR ca = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    R.premul = false;
    /* always premultiplied when offered: opacity can then change at runtime without a
       swapchain rebuild; at opacity 1 the opaque region lets the compositor skip blending */
    if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) {
        ca = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        R.premul = true;
    } else if (!(caps.supportedCompositeAlpha & ca)) ca = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    static bool warned;
    if (!R.premul && cfg.opacity < 1 && !warned) {
        warned = true;
        fprintf(stderr, "asterm: surface has no premultiplied alpha; opacity ignored\n");
    }

    VkSwapchainKHR old = R.sc;
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = R.surf,
        .minImageCount = MAX(caps.minImageCount, 3), .imageFormat = R.fmt,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .compositeAlpha = ca, .presentMode = pm, .clipped = VK_TRUE, .oldSwapchain = old};
    if (caps.maxImageCount) ci.minImageCount = MIN(ci.minImageCount, caps.maxImageCount);
    VKC(vkCreateSwapchainKHR(R.dev, &ci, NULL, &R.sc));
    sc_destroy();
    if (old) vkDestroySwapchainKHR(R.dev, old, NULL);
    R.ext = ext;
    R.nimg = 8;
    vkGetSwapchainImagesKHR(R.dev, R.sc, &R.nimg, R.imgs);
    for (uint32_t i = 0; i < R.nimg; i++) {
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = R.imgs[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = R.fmt, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VKC(vkCreateImageView(R.dev, &vi, NULL, &R.views[i]));
        VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = R.rp, .attachmentCount = 1,
            .pAttachments = &R.views[i], .width = ext.width, .height = ext.height, .layers = 1};
        VKC(vkCreateFramebuffer(R.dev, &fi, NULL, &R.fbs[i]));
        VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VKC(vkCreateSemaphore(R.dev, &si, NULL, &R.done[i]));
    }
    R.dirty_sc = false;
    return true;
}

/* ------------------------------------------------------------ init */
static VkShaderModule shader(const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m;
    VKC(vkCreateShaderModule(R.dev, &ci, NULL, &m));
    return m;
}

static void make_pipeline(void) {
    VkShaderModule vs = shader(vert_spv, sizeof vert_spv), fs = shader(frag_spv, sizeof frag_spv);
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkVertexInputBindingDescription bind = {0, sizeof(Inst), VK_VERTEX_INPUT_RATE_INSTANCE};
    VkVertexInputAttributeDescription attr[4] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Inst, x)},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Inst, u0)},
        {2, 0, VK_FORMAT_R32_UINT, offsetof(Inst, color)},
        {3, 0, VK_FORMAT_R32_UINT, offsetof(Inst, mode)}};
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &bind,
        .vertexAttributeDescriptionCount = 4, .pVertexAttributeDescriptions = attr};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {VK_TRUE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
        .pVertexInputState = &vin, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = R.pl, .renderPass = R.rp};
    VKC(vkCreateGraphicsPipelines(R.dev, VK_NULL_HANDLE, 1, &pi, NULL, &R.pipe));
    vkDestroyShaderModule(R.dev, vs, NULL);
    vkDestroyShaderModule(R.dev, fs, NULL);
}

bool r_init(struct wl_display *dpy, struct wl_surface *surf, int w, int h) {
    R.w = w;
    R.h = h;
    const char *iext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "asterm", .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = 2, .ppEnabledExtensionNames = iext};
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    if (getenv("ASTERM_VK_DEBUG")) { ici.enabledLayerCount = 1; ici.ppEnabledLayerNames = layers; }
    VKC(vkCreateInstance(&ici, NULL, &R.inst));
    VkWaylandSurfaceCreateInfoKHR sci = {VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR, .display = dpy, .surface = surf};
    VKC(vkCreateWaylandSurfaceKHR(R.inst, &sci, NULL, &R.surf));

    uint32_t npd = 8;
    VkPhysicalDevice pds[8];
    vkEnumeratePhysicalDevices(R.inst, &npd, pds);
    int best = -1, bscore = -1;
    for (uint32_t i = 0; i < npd; i++) {
        uint32_t nq = 16;
        VkQueueFamilyProperties qp[16];
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, qp);
        for (uint32_t j = 0; j < nq; j++) {
            VkBool32 pres = 0;
            vkGetPhysicalDeviceSurfaceSupportKHR(pds[i], j, R.surf, &pres);
            if (!(qp[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !pres) continue;
            VkPhysicalDeviceProperties pp;
            vkGetPhysicalDeviceProperties(pds[i], &pp);
            int score = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
            if (score > bscore) { bscore = score; best = i; R.qf = j; }
            break;
        }
    }
    if (best < 0) die("no vulkan device can present to this surface");
    R.pd = pds[best];
    vkGetPhysicalDeviceMemoryProperties(R.pd, &R.mp);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = R.qf, .queueCount = 1, .pQueuePriorities = &prio};
    const char *dext[4] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    uint32_t ndext = 1, nav = 0;
    vkEnumerateDeviceExtensionProperties(R.pd, NULL, &nav, NULL);
    VkExtensionProperties *av = xcalloc(nav, sizeof *av);
    vkEnumerateDeviceExtensionProperties(R.pd, NULL, &nav, av);
    bool has_mem = false, has_sem = false, has_drm = false;
    for (uint32_t i = 0; i < nav; i++) {
        if (!strcmp(av[i].extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) has_mem = true;
        if (!strcmp(av[i].extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) has_sem = true;
        if (!strcmp(av[i].extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) has_drm = true;
    }
    free(av);
    if (has_mem && has_sem) {
        dext[ndext++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        dext[ndext++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
        R.interop = true;
    }
    VkPhysicalDeviceDrmPropertiesEXT drm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceIDProperties idp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, .pNext = has_drm ? &drm : NULL};
    VkPhysicalDeviceProperties2 pp2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &idp};
    vkGetPhysicalDeviceProperties2(R.pd, &pp2);
    memcpy(R.uuid, idp.deviceUUID, 16);
    if (has_drm && drm.hasRender) snprintf(R.render_node, sizeof R.render_node, "/dev/dri/renderD%lld", (long long)drm.renderMinor);
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
        .enabledExtensionCount = ndext, .ppEnabledExtensionNames = dext};
    VKC(vkCreateDevice(R.pd, &dci, NULL, &R.dev));
    vkGetDeviceQueue(R.dev, R.qf, 0, &R.q);
    if (R.interop) {
        R.getMemoryFd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(R.dev, "vkGetMemoryFdKHR");
        R.getSemaphoreFd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(R.dev, "vkGetSemaphoreFdKHR");
        R.interop = R.getMemoryFd && R.getSemaphoreFd;
    }

    uint32_t nf = 32;
    VkSurfaceFormatKHR fmts[32];
    vkGetPhysicalDeviceSurfaceFormatsKHR(R.pd, R.surf, &nf, fmts);
    R.fmt = fmts[0].format;
    for (uint32_t i = 0; i < nf; i++)
        if ((fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) &&
            fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { R.fmt = fmts[i].format; break; }

    VkAttachmentDescription att = {0, R.fmt, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ref};
    VkSubpassDependency dep = {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0};
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att,
        .subpassCount = 1, .pSubpasses = &sub, .dependencyCount = 1, .pDependencies = &dep};
    VKC(vkCreateRenderPass(R.dev, &rpi, NULL, &R.rp));

    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
    VKC(vkCreateDescriptorSetLayout(R.dev, &dli, NULL, &R.dsl));
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = 4096, .poolSizeCount = 1, .pPoolSizes = &ps};
    VKC(vkCreateDescriptorPool(R.dev, &dpi, NULL, &R.dpool));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 8};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &R.dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
    VKC(vkCreatePipelineLayout(R.dev, &pli, NULL, &R.pl));
    make_pipeline();

    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VKC(vkCreateSampler(R.dev, &si, NULL, &R.nearest));
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    VKC(vkCreateSampler(R.dev, &si, NULL, &R.linear));

    for (int i = 0; i < NFRAMES; i++) {
        Frame *f = &R.fr[i];
        f->number = UINT64_MAX;
        VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = R.qf};
        VKC(vkCreateCommandPool(R.dev, &cpi, NULL, &f->pool));
        VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = f->pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VKC(vkAllocateCommandBuffers(R.dev, &cai, &f->cb));
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        VKC(vkCreateFence(R.dev, &fci, NULL, &f->fence));
        VkSemaphoreCreateInfo sci2 = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VKC(vkCreateSemaphore(R.dev, &sci2, NULL, &f->acq));
        buf_create(&f->inst, 1 << 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        buf_create(&f->stage, 4 << 20, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }
    R.atlas = tex_new(ATLAS, ATLAS, VK_FORMAT_R8G8B8A8_UNORM, R.nearest);
    push_up((Upload){.t = R.atlas, .clear = true});
    return sc_create();
}

void r_resize(int w, int h) {
    if (w == R.w && h == R.h) return;
    R.w = w;
    R.h = h;
    R.dirty_sc = true;
}

void r_shutdown(void) {
    if (!R.dev) return;
    vkDeviceWaitIdle(R.dev);
    run_deferred(true);
}

/* ------------------------------------------------------------ frame building */
static Inst *push_inst(InstList *l) {
    if (l->n == l->cap) { l->cap = MAX(1024, l->cap * 2); l->v = xrealloc(l->v, l->cap * sizeof(Inst)); }
    return &l->v[l->n++];
}

void r_quad(int layer, float x, float y, float w, float h, float u0, float v0, float u1, float v1, uint32_t rgba, int mode) {
    *push_inst(&R.layer[layer]) = (Inst){x, y, w, h, u0, v0, u1, v1, rgba, mode};
}

void r_rect(int layer, float x, float y, float w, float h, uint32_t rgba) {
    if (w <= 0 || h <= 0) return;
    *push_inst(&R.layer[layer]) = (Inst){x, y, w, h, 0, 0, 0, 0, rgba, M_SOLID};
}

void r_image(Tex *t, bool above, float x, float y, float w, float h, float u0, float v0, float u1, float v1, bool opaque,
             float cx0, float cy0, float cx1, float cy1) {
    if (!t || !t->ready) {
        /* not uploaded yet: only allow if an upload is pending this frame */
        bool pending = false;
        for (int i = 0; i < R.nups && !pending; i++) pending = R.ups[i].t == t;
        if (!t || !pending) return;
    }
    /* clip on CPU, adjusting uvs */
    float nx0 = MAX(x, cx0), ny0 = MAX(y, cy0), nx1 = MIN(x + w, cx1), ny1 = MIN(y + h, cy1);
    if (nx1 <= nx0 || ny1 <= ny0) return;
    float du = (u1 - u0) / w, dv = (v1 - v0) / h;
    Inst in = {nx0, ny0, nx1 - nx0, ny1 - ny0, u0 + (nx0 - x) * du, v0 + (ny0 - y) * dv, u0 + (nx1 - x) * du,
               v0 + (ny1 - y) * dv, 0xFFFFFFFF, opaque ? M_OPAQUE : M_IMAGE};
    if (R.nimgs_d == R.capimgs_d) { R.capimgs_d = MAX(16, R.capimgs_d * 2); R.imgs_d = xrealloc(R.imgs_d, R.capimgs_d * sizeof(ImgDraw)); }
    R.imgs_d[R.nimgs_d++] = (ImgDraw){t, in, above};
}

uint32_t rgba_of(uint32_t c) { return c | 0xFF000000u; }
uint32_t translucent(uint32_t c) {
    if (!R.premul || cfg.opacity >= 1) return c;
    return (c & 0xFFFFFFu) | (uint32_t)((c >> 24) * cfg.opacity + 0.5f) << 24;
}

bool r_begin(uint32_t clear) {
    if (R.dirty_sc && !sc_create()) return false;
    Frame *f = &R.fr[R.fi];
    vkWaitForFences(R.dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
    if (f->number != UINT64_MAX && f->number + 1 > R.completed) R.completed = f->number + 1;
    run_deferred(false);
    for (;;) {
        VkResult r = vkAcquireNextImageKHR(R.dev, R.sc, UINT64_MAX, f->acq, VK_NULL_HANDLE, &R.cur_img);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) break;
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { if (!sc_create()) return false; continue; }
        die("vkAcquireNextImageKHR: %d", r);
    }
    float a = R.premul ? cfg.opacity : 1.0f;
    R.clear = (VkClearColorValue){{(clear >> 16 & 255) / 255.0f * a, (clear >> 8 & 255) / 255.0f * a, (clear & 255) / 255.0f * a, a}};
    for (int i = 0; i < L_COUNT; i++) R.layer[i].n = 0;
    R.nimgs_d = 0;
    return true;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da,
                    VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}

static void record_uploads(Frame *f) {
    if (!R.nups) return;
    static uint64_t stamp;
    stamp++;
    size_t need = 0;
    for (int i = 0; i < R.nups; i++)
        if (R.ups[i].data) need += ((size_t)R.ups[i].w * R.ups[i].h * 4 + 15) & ~(size_t)15;
    if (need > f->stage.size) {
        Buffer *old = xmalloc(sizeof *old);
        *old = f->stage;
        defer(1, old);
        buf_create(&f->stage, MAX(need, f->stage.size * 2), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }
    /* transition every touched texture to TRANSFER_DST */
    for (int i = 0; i < R.nups; i++) {
        Tex *t = R.ups[i].t;
        if (t->stamp == stamp) continue;
        t->stamp = stamp;
        barrier(f->cb, t->img, t->ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, t->ready ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    /* clears first */
    bool cleared = false;
    for (int i = 0; i < R.nups; i++)
        if (R.ups[i].clear) {
            VkClearColorValue cv = {{0, 0, 0, 0}};
            VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(f->cb, R.ups[i].t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rr);
            cleared = true;
        }
    if (cleared) {
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
        vkCmdPipelineBarrier(f->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    size_t off = 0;
    for (int i = 0; i < R.nups; i++) {
        Upload *u = &R.ups[i];
        if (u->clear) continue;
        VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {u->x, u->y, 0}, .imageExtent = {u->w, u->h, 1}};
        if (u->data) {
            size_t n = (size_t)u->w * u->h * 4;
            memcpy((uint8_t *)f->stage.map + off, u->data, n);
            c.bufferOffset = off;
            vkCmdCopyBufferToImage(f->cb, f->stage.b, u->t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            off += (n + 15) & ~(size_t)15;
            free(u->data);
        }
    }
    for (int i = 0; i < R.nups; i++) {
        Tex *t = R.ups[i].t;
        if (t->stamp != stamp) continue;
        t->stamp = 0;
        barrier(f->cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        t->ready = true;
    }
    R.nups = 0;
}

void r_end(void) {
    Frame *f = &R.fr[R.fi];
    /* lay out instance buffer: BG | imgs below | TEXT | imgs above | UI */
    size_t total = R.layer[L_BG].n + R.layer[L_TEXT].n + R.layer[L_UI].n + R.nimgs_d;
    if (total * sizeof(Inst) > f->inst.size) {
        Buffer *old = xmalloc(sizeof *old);
        *old = f->inst;
        defer(1, old);
        buf_create(&f->inst, MAX(total * sizeof(Inst), f->inst.size * 2), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    }
    Inst *dst = f->inst.map;
    uint32_t off = 0;
    struct { uint32_t first, count; Tex *t; } draws[4096 + 8];
    int nd = 0;
#define EMIT_LAYER(L) do { \
        memcpy(dst + off, R.layer[L].v, R.layer[L].n * sizeof(Inst)); \
        if (R.layer[L].n && nd < (int)ARRLEN(draws)) draws[nd++] = (typeof(draws[0])){off, R.layer[L].n, R.atlas}; \
        off += R.layer[L].n; } while (0)
#define EMIT_IMGS(ABOVE) do { \
        for (int i = 0; i < R.nimgs_d; i++) if (R.imgs_d[i].above == (ABOVE)) { \
            dst[off] = R.imgs_d[i].in; \
            if (nd < (int)ARRLEN(draws)) draws[nd++] = (typeof(draws[0])){off, 1, R.imgs_d[i].t}; \
            off++; } } while (0)
    EMIT_LAYER(L_BG);
    EMIT_IMGS(false);
    EMIT_LAYER(L_TEXT);
    EMIT_IMGS(true);
    EMIT_LAYER(L_UI);

    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkResetCommandPool(R.dev, f->pool, 0);
    vkBeginCommandBuffer(f->cb, &bi);
    record_uploads(f);
    /* GL interop: acquire freshly rendered video frames, release retired ones back to GL */
    VkSemaphore waits[1 + 16], signals[1 + 32];
    VkPipelineStageFlags wstages[1 + 16];
    uint32_t nwait = 0, nsig = 0;
    SharedRel fired[32];
    int nfired = 0;
    waits[nwait] = f->acq;
    wstages[nwait++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    signals[nsig++] = R.done[R.cur_img];
    for (int i = 0; i < R.nacq; i++) {
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL, .dstQueueFamilyIndex = R.qf, .image = R.acq[i]->img,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(f->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        waits[nwait] = R.acq[i]->gl_done;
        wstages[nwait++] = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    }
    R.nacq = 0;
    for (int i = 0; i < R.nrel; i++) {
        SharedRel *rl = &R.rel[i];
        if (rl->after > R.completed) continue; /* an in-flight frame may still sample it */
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_READ_BIT, .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = R.qf, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL, .image = rl->t->img,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(f->cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        signals[nsig++] = rl->t->vk_done;
        fired[nfired++] = *rl;
        R.rel[i--] = R.rel[--R.nrel];
    }
    VkClearValue cv = {.color = R.clear};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = R.rp, .framebuffer = R.fbs[R.cur_img],
        .renderArea = {{0, 0}, R.ext}, .clearValueCount = 1, .pClearValues = &cv};
    vkCmdBeginRenderPass(f->cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = {0, 0, R.ext.width, R.ext.height, 0, 1};
    VkRect2D sc = {{0, 0}, R.ext};
    vkCmdSetViewport(f->cb, 0, 1, &vp);
    vkCmdSetScissor(f->cb, 0, 1, &sc);
    vkCmdBindPipeline(f->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, R.pipe);
    float pc[2] = {R.ext.width, R.ext.height};
    vkCmdPushConstants(f->cb, R.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 8, pc);
    VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(f->cb, 0, 1, &f->inst.b, &zero);
    Tex *bound = NULL;
    for (int i = 0; i < nd; i++) {
        if (draws[i].t != bound) {
            bound = draws[i].t;
            vkCmdBindDescriptorSets(f->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, R.pl, 0, 1, &bound->ds, 0, NULL);
        }
        vkCmdDraw(f->cb, 4, draws[i].count, 0, draws[i].first);
    }
    vkCmdEndRenderPass(f->cb);
    vkEndCommandBuffer(f->cb);

    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = nwait, .pWaitSemaphores = waits,
        .pWaitDstStageMask = wstages, .commandBufferCount = 1, .pCommandBuffers = &f->cb,
        .signalSemaphoreCount = nsig, .pSignalSemaphores = signals};
    vkResetFences(R.dev, 1, &f->fence);
    VKC(vkQueueSubmit(R.q, 1, &si, f->fence));
    for (int i = 0; i < nfired; i++) if (fired[i].done) fired[i].done(fired[i].ud);
    f->number = R.submitted++;
    wl_frame_request();
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &R.done[R.cur_img],
        .swapchainCount = 1, .pSwapchains = &R.sc, .pImageIndices = &R.cur_img};
    VkResult r = vkQueuePresentKHR(R.q, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) R.dirty_sc = true;
    R.fi = (R.fi + 1) % NFRAMES;
}
