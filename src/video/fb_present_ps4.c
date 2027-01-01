/*
 * fb_present_ps4.c - PlayStation 4 Vulkan 1.3 (Mesa RADV + ps4_vk_wsi)
 *                    zero-copy 1080p presenter & guest-thread lifecycle,
 *                    with automatic libSceVideoOut CPU fallback for shadPS4.
 */
#if defined(__ORBIS__) || defined(PS4)

#include "video_player.h"
#include "kernel/nv2a_pb_state.h"
#include "kernel/xbox_memory_layout.h"
#include "platform/ps4_dbg_menu.h"
#include "platform/ps4_host.h"
#include "platform/recomp_exit_hook.h"

#if defined(XBOXRECOMP_HAVE_VULKAN)
#include "d3d/nv2a_vk_core.h"
#include "d3d/nv2a_vk_glsl.h"
#endif

#include <orbis/libkernel.h>
#include <orbis/VideoOut.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static void (*s_restart_fn)(void) = NULL;
static char s_window_title[256] = "Takedawn PS4";
static volatile int s_running = 0;

/* ============================================================================
 * Live in-game PS4 Debug Menu state (toggle with L3+R3, D-Pad + X/Left/Right)
 * ============================================================================ */
extern int ac_ps4_flush_all_draws;
extern int ac_ps4_unaligned_vertex_fetch;

volatile int g_ps4_dbg_open        = 0;
volatile int g_ps4_dbg_page        = 0;
volatile int g_ps4_dbg_cursor      = 0;
volatile int g_ps4_dbg_atest       = 1;
volatile int g_ps4_dbg_akill       = 1;
volatile int g_ps4_dbg_clip        = 1;
volatile int g_ps4_dbg_a0_mode     = 0;
volatile int g_ps4_dbg_zwrite      = 1;
volatile int g_ps4_dbg_blend       = 1;
volatile int g_ps4_dbg_merge       = 0;
volatile int g_ps4_dbg_flush_all   = 0;
volatile int g_ps4_dbg_bc          = 1;
volatile int g_ps4_dbg_vraw        = 1;
volatile int g_ps4_dbg_zc          = 1;
volatile int g_ps4_dbg_cas         = 1;
volatile int g_ps4_dbg_pink        = 0;
volatile int g_ps4_dbg_lod         = 0; /* 0=1.0, 1=0.6, 2=0.4 */
volatile int g_ps4_dbg_tex_gen     = 1;
volatile int g_ps4_dbg_stage_cache = 1;
volatile int g_ps4_dbg_hash_5slice = 1;
volatile int g_ps4_dbg_unaligned_vf = 0;

/* Page 1: RADV/ACO flags saved to /data/takedawn/radv_cfg.txt (apply on restart)
 * [0]=novn [1]=noopt [2]=nosched [3]=nosched_ilp [4]=nodcc [5]=nofastclears
 * [6]=nohiz [7]=nobinning [8]=noatocdithering [9]=syncshaders [10]=nofmask
 * [11]=RADV_PS4_RASTER=1 [12]=nocache */
volatile int g_ps4_radv_cfg[PS4_DBG_ITEM_COUNT] = {
    1, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0
};

static const char *const k_radv_labels[PS4_DBG_ITEM_COUNT] = {
    "ACO NOVN",
    "ACO NOOPT",
    "ACO NOSCHED",
    "ACO NO ILP",
    "RADV NODCC",
    "RADV NOFASTCLR",
    "RADV NOHIZ",
    "RADV NOBINNING",
    "RADV NOATOC",
    "RADV SYNCSHD",
    "RADV NOFMASK",
    "PS4 RASTER=1",
    "NO SHD CACHE",
};

void ps4_dbg_radv_save(void)
{
    FILE *f = fopen("/data/takedawn/radv_cfg.txt", "w");
    if (!f) return;
    for (int i = 0; i < PS4_DBG_ITEM_COUNT; i++)
        fprintf(f, "%d=%d\n", i, g_ps4_radv_cfg[i] ? 1 : 0);
    fclose(f);
}

void ps4_dbg_radv_load(void)
{
    FILE *f = fopen("/data/takedawn/radv_cfg.txt", "r");
    if (!f) return;
    int idx = 0, val = 0;
    while (fscanf(f, "%d=%d\n", &idx, &val) == 2) {
        if (idx >= 0 && idx < PS4_DBG_ITEM_COUNT)
            g_ps4_radv_cfg[idx] = val ? 1 : 0;
    }
    fclose(f);
}

static const char *const k_dbg_labels[PS4_DBG_ITEM_COUNT] = {
    "ALPHA TEST",
    "ALPHA KILL",
    "CLIP DISCARD",
    "A=0 STATT KILL",
    "DEPTH WRITE",
    "ALPHA BLEND",
    "DRAW MERGING",
    "FLUSH DRAWS",
    "NATIVE BC1/2/3",
    "NATIVE VTX",
    "ZERO COPY VBUF",
    "CAS SCHAERFE",
    "SCENERY LOD",
};

const char *ps4_dbg_menu_label(int idx)
{
    if (idx < 0 || idx >= PS4_DBG_ITEM_COUNT) return "";
    return g_ps4_dbg_page ? k_radv_labels[idx] : k_dbg_labels[idx];
}

int ps4_dbg_menu_get(int idx)
{
    if (idx < 0 || idx >= PS4_DBG_ITEM_COUNT) return 0;
    if (g_ps4_dbg_page)
        return g_ps4_radv_cfg[idx];
    switch (idx) {
    case 0: return g_ps4_dbg_atest;
    case 1: return g_ps4_dbg_akill;
    case 2: return g_ps4_dbg_clip;
    case 3: return g_ps4_dbg_a0_mode;
    case 4: return g_ps4_dbg_zwrite;
    case 5: return g_ps4_dbg_blend;
    case 6: return g_ps4_dbg_merge;
    case 7: return g_ps4_dbg_flush_all;
    case 8: return g_ps4_dbg_bc;
    case 9: return g_ps4_dbg_vraw;
    case 10: return g_ps4_dbg_zc;
    case 11: return g_ps4_dbg_cas;
    case 12: return g_ps4_dbg_lod;
    default: return 0;
    }
}

void ps4_dbg_menu_toggle(int idx)
{
    if (idx < 0 || idx >= PS4_DBG_ITEM_COUNT) return;
    if (g_ps4_dbg_page) {
        g_ps4_radv_cfg[idx] = !g_ps4_radv_cfg[idx];
        ps4_dbg_radv_save();
        return;
    }
    switch (idx) {
    case 0: g_ps4_dbg_atest = !g_ps4_dbg_atest; break;
    case 1: g_ps4_dbg_akill = !g_ps4_dbg_akill; break;
    case 2: g_ps4_dbg_clip = !g_ps4_dbg_clip; break;
    case 3: g_ps4_dbg_a0_mode = !g_ps4_dbg_a0_mode; break;
    case 4: g_ps4_dbg_zwrite = !g_ps4_dbg_zwrite; break;
    case 5: g_ps4_dbg_blend = !g_ps4_dbg_blend; break;
    case 6: g_ps4_dbg_merge = !g_ps4_dbg_merge; break;
    case 7: g_ps4_dbg_flush_all = !g_ps4_dbg_flush_all; ac_ps4_flush_all_draws = g_ps4_dbg_flush_all; break;
    case 8: g_ps4_dbg_bc = !g_ps4_dbg_bc; g_ps4_dbg_tex_gen++; break;
    case 9: g_ps4_dbg_vraw = !g_ps4_dbg_vraw; break;
    case 10: g_ps4_dbg_zc = !g_ps4_dbg_zc; break;
    case 11: g_ps4_dbg_cas = !g_ps4_dbg_cas; break;
    case 12: g_ps4_dbg_lod = (g_ps4_dbg_lod + 1) % 3; break;
    default: break;
    }
}

void ps4_dbg_menu_init(void)
{
    ac_ps4_flush_all_draws = g_ps4_dbg_flush_all;
    ac_ps4_unaligned_vertex_fetch = g_ps4_dbg_unaligned_vf;
}

/* ============================================================================
 * Vulkan 1.3 zero-copy presenter (Mesa 26.0.8 RADV + ps4_vk_wsi on VideoOut)
 * ============================================================================ */
#if defined(XBOXRECOMP_HAVE_VULKAN)

#define PS4_VK_SC_MAX 8

static const struct nvk_core *s_vk = NULL;
static VkSwapchainKHR   s_sc = VK_NULL_HANDLE;
static VkImage          s_sc_img[PS4_VK_SC_MAX];
static VkImageView      s_sc_view[PS4_VK_SC_MAX];
static uint32_t         s_sc_n = 0;
static VkExtent2D       s_sc_ext = { 1920, 1080 };
static VkCommandPool    s_pool = VK_NULL_HANDLE;
static VkCommandBuffer  s_cb[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
static VkFence          s_fence[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
static int              s_fi = 0;

/* Single-pass GPU CAS/RCAS sharpening upscaler (960x720 -> 1920x1080). */
static VkDescriptorSetLayout s_cas_dsl = VK_NULL_HANDLE;
static VkPipelineLayout      s_cas_pl  = VK_NULL_HANDLE;
static VkDescriptorPool      s_cas_dp  = VK_NULL_HANDLE;
static VkDescriptorSet       s_cas_ds[3];
static VkImageView           s_cas_ds_view[3];
static VkSampler             s_cas_smp = VK_NULL_HANDLE;
static VkPipeline            s_cas_pso = VK_NULL_HANDLE;
static int                   s_cas_ready = 0;

static void ps4_cas_init(void)
{
    static const char *kVs =
        "#version 450\n"
        "layout(location = 0) out vec2 v_uv;\n"
        "void main() {\n"
        "    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
        "    v_uv = p;\n"
        "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
    /* AMD CAS / RCAS-inspired directional edge-aware sharpening in 1 pass. */
    static const char *kFs =
        "#version 450\n"
        "layout(set = 0, binding = 0) uniform sampler2D u_tex;\n"
        "layout(push_constant) uniform PC { vec4 inv_src; vec4 param; } pc;\n"
        "layout(location = 0) in vec2 v_uv;\n"
        "layout(location = 0) out vec4 o_col;\n"
        "void main() {\n"
        "    vec2 uv = clamp(v_uv * pc.param.xy, vec2(0.0), pc.param.xy);\n"
        "    vec2 dx = vec2(pc.inv_src.x, 0.0);\n"
        "    vec2 dy = vec2(0.0, pc.inv_src.y);\n"
        "    vec3 e = texture(u_tex, uv).rgb;\n"
        "    vec3 n = texture(u_tex, uv - dy).rgb;\n"
        "    vec3 s = texture(u_tex, uv + dy).rgb;\n"
        "    vec3 w = texture(u_tex, uv - dx).rgb;\n"
        "    vec3 r = texture(u_tex, uv + dx).rgb;\n"
        "    vec3 mn = min(min(min(n, s), min(w, r)), e);\n"
        "    vec3 mx = max(max(max(n, s), max(w, r)), e);\n"
        "    vec3 nb_mn = min(min(n, s), min(w, r));\n"
        "    vec3 nb_mx = max(max(n, s), max(w, r));\n"
        "    vec3 nb_avg = (n + s + w + r) * 0.25;\n"
        "    const vec3 luma = vec3(0.299, 0.587, 0.114);\n"
        "    float le  = dot(e, luma);\n"
        "    float lmn = dot(nb_mn, luma);\n"
        "    float lmx = dot(nb_mx, luma);\n"
        "    /* Suppress isolated 1-pixel stipple/dither dots without blurring edges. */\n"
        "    float gap = max(lmn - le, le - lmx);\n"
        "    float desp = smoothstep(0.02, 0.09, gap);\n"
        "    vec3 ec = mix(e, nb_avg, desp * 0.95);\n"
        "    vec3 amp = clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0);\n"
        "    amp = sqrt(amp);\n"
        "    float k = -pc.inv_src.z * (1.0 - desp);\n"
        "    vec3 wt = amp * k;\n"
        "    vec3 outc = (ec + (n + s + w + r) * wt) / (1.0 + 4.0 * wt);\n"
        "    o_col = vec4(clamp(outc, 0.0, 1.0), 1.0);\n"
        "}\n";

    const char *env = getenv("RECOMP_PS4_SHARP");
    if (env && env[0] == '0')
        return;

    const uint32_t *vw = NULL, *fw = NULL;
    size_t vn = 0, fn = 0;
    int vc = 0, fc = 0;
    char err[512] = "";
    if (!nvk_glsl_spirv(NVK_STAGE_VERTEX, kVs, &vw, &vn, &vc, err, sizeof err) ||
        !nvk_glsl_spirv(NVK_STAGE_FRAGMENT, kFs, &fw, &fn, &fc, err, sizeof err)) {
        ps4_log("[PS4-VK] CAS upscaler shader compile skipped (%s)\n", err);
        return;
    }

    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule vm = VK_NULL_HANDLE, fm = VK_NULL_HANDLE;
    smi.codeSize = vn * 4; smi.pCode = vw;
    if (vkCreateShaderModule(s_vk->dev, &smi, NULL, &vm) != VK_SUCCESS) return;
    smi.codeSize = fn * 4; smi.pCode = fw;
    if (vkCreateShaderModule(s_vk->dev, &smi, NULL, &fm) != VK_SUCCESS) {
        vkDestroyShaderModule(s_vk->dev, vm, NULL); return;
    }

    VkSamplerCreateInfo sp = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sp.magFilter = VK_FILTER_LINEAR; sp.minFilter = VK_FILTER_LINEAR;
    sp.addressModeU = sp.addressModeV = sp.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(s_vk->dev, &sp, NULL, &s_cas_smp) != VK_SUCCESS) goto fail;

    VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dli.bindingCount = 1; dli.pBindings = &b;
    if (vkCreateDescriptorSetLayout(s_vk->dev, &dli, NULL, &s_cas_dsl) != VK_SUCCESS) goto fail;

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 1; pli.pSetLayouts = &s_cas_dsl;
    pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(s_vk->dev, &pli, NULL, &s_cas_pl) != VK_SUCCESS) goto fail;

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpi.maxSets = 3; dpi.poolSizeCount = 1; dpi.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(s_vk->dev, &dpi, NULL, &s_cas_dp) != VK_SUCCESS) goto fail;

    VkDescriptorSetLayout dsls[3] = { s_cas_dsl, s_cas_dsl, s_cas_dsl };
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = s_cas_dp; dai.descriptorSetCount = 3; dai.pSetLayouts = dsls;
    if (vkAllocateDescriptorSets(s_vk->dev, &dai, s_cas_ds) != VK_SUCCESS) goto fail;

    VkPipelineShaderStageCreateInfo ss[2];
    memset(ss, 0, sizeof ss);
    ss[0].sType = ss[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ss[0].stage = VK_SHADER_STAGE_VERTEX_BIT; ss[0].module = vm; ss[0].pName = "main";
    ss[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; ss[1].module = fm; ss[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba;
    memset(&cba, 0, sizeof cba);
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipelineRenderingCreateInfo pr = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    pr.colorAttachmentCount = 1; pr.pColorAttachmentFormats = &cf;

    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gp.pNext = &pr; gp.stageCount = 2; gp.pStages = ss;
    gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp;
    gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cb;
    gp.pDynamicState = &dy; gp.layout = s_cas_pl;
    if (vkCreateGraphicsPipelines(s_vk->dev, VK_NULL_HANDLE, 1, &gp, NULL, &s_cas_pso) == VK_SUCCESS) {
        s_cas_ready = 1;
        ps4_log("[PS4-VK] GPU CAS/RCAS sharpening upscaler ACTIVE (1920x1080)\n");
    }
fail:
    vkDestroyShaderModule(s_vk->dev, vm, NULL);
    vkDestroyShaderModule(s_vk->dev, fm, NULL);
}

/* Three GPU slots: back (ack thread writes), ready (published), front (presenting) */
static struct nvk_image s_slot[3];
static int              s_slot_back  = 0;
static int              s_slot_ready = -1;
static int              s_slot_front = 1;
static uint32_t         s_slot_w[3]  = { 0, 0, 0 };
static uint32_t         s_slot_h[3]  = { 0, 0, 0 };
static uint32_t         s_pub_gen    = 0;
static uint32_t         s_pres_gen   = 0;
static int              s_vk_ready   = 0;

static pthread_mutex_t  s_pub_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   s_pub_cv = PTHREAD_COND_INITIALIZER;

static VkSurfaceKHR ps4_vk_make_surface(VkInstance inst, void *ctx)
{
    (void)ctx;
    PFN_vkCreateHeadlessSurfaceEXT fn =
        (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(
            inst, "vkCreateHeadlessSurfaceEXT");
    if (!fn) {
        fprintf(stderr, "[PS4-VK] vkCreateHeadlessSurfaceEXT not found\n");
        return VK_NULL_HANDLE;
    }
    VkHeadlessSurfaceCreateInfoEXT ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    VkResult r = fn(inst, &ci, NULL, &surf);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "[PS4-VK] vkCreateHeadlessSurfaceEXT failed: %s\n",
                nvk_result_str(r));
        return VK_NULL_HANDLE;
    }
    return surf;
}

static int ps4_vk_init(void)
{
    static const char *const exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME,
    };
    char err[256] = "";
    s_vk = nvk_core_init(exts, 2, ps4_vk_make_surface, NULL, err, sizeof err);
    if (!s_vk) {
        ps4_log("[PS4-VK] Vulkan init failed (%s) — falling back to libSceVideoOut\n",
                err[0] ? err : "unknown");
        return 0;
    }

    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
        s_vk->phys, s_vk->surface, &caps);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "[PS4-VK] SurfaceCapabilities failed: %s\n", nvk_result_str(r));
        return 0;
    }
    s_sc_ext.width  = (caps.currentExtent.width  && caps.currentExtent.width  != 0xFFFFFFFFu)
                      ? caps.currentExtent.width  : 1920u;
    s_sc_ext.height = (caps.currentExtent.height && caps.currentExtent.height != 0xFFFFFFFFu)
                      ? caps.currentExtent.height : 1080u;

    uint32_t img_count = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount && img_count > caps.maxImageCount)
        img_count = caps.maxImageCount;

    VkSwapchainCreateInfoKHR sci;
    memset(&sci, 0, sizeof sci);
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = s_vk->surface;
    sci.minImageCount = img_count;
    sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = s_sc_ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    const char *mb_env = getenv("RECOMP_PS4_MAILBOX");
    if (!(mb_env && mb_env[0] == '0')) {
        uint32_t nm = 0;
        VkPresentModeKHR modes[8];
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(s_vk->phys, s_vk->surface, &nm, NULL) == VK_SUCCESS && nm) {
            if (nm > 8) nm = 8;
            if (vkGetPhysicalDeviceSurfacePresentModesKHR(s_vk->phys, s_vk->surface, &nm, modes) == VK_SUCCESS) {
                for (uint32_t i = 0; i < nm; i++) {
                    if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) {
                        mode = VK_PRESENT_MODE_MAILBOX_KHR;
                        break;
                    }
                }
            }
        }
    }
    sci.presentMode = mode;
    sci.clipped = VK_TRUE;

    r = vkCreateSwapchainKHR(s_vk->dev, &sci, NULL, &s_sc);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "[PS4-VK] vkCreateSwapchainKHR failed: %s\n", nvk_result_str(r));
        return 0;
    }

    s_sc_n = PS4_VK_SC_MAX;
    r = vkGetSwapchainImagesKHR(s_vk->dev, s_sc, &s_sc_n, s_sc_img);
    if (r != VK_SUCCESS || !s_sc_n) {
        fprintf(stderr, "[PS4-VK] vkGetSwapchainImagesKHR failed: %s\n", nvk_result_str(r));
        return 0;
    }

    VkCommandPoolCreateInfo pci;
    memset(&pci, 0, sizeof pci);
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = s_vk->qfam;
    if (vkCreateCommandPool(s_vk->dev, &pci, NULL, &s_pool) != VK_SUCCESS)
        return 0;

    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof cbai);
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = s_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 2;
    if (vkAllocateCommandBuffers(s_vk->dev, &cbai, s_cb) != VK_SUCCESS)
        return 0;

    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof fci);
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (int i = 0; i < 2; i++) {
        if (vkCreateFence(s_vk->dev, &fci, NULL, &s_fence[i]) != VK_SUCCESS)
            return 0;
    }

    for (uint32_t i = 0; i < s_sc_n; i++) {
        VkImageViewCreateInfo iv;
        memset(&iv, 0, sizeof iv);
        iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        iv.image = s_sc_img[i];
        iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        iv.format = VK_FORMAT_B8G8R8A8_UNORM;
        iv.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        iv.subresourceRange.levelCount = 1;
        iv.subresourceRange.layerCount = 1;
        vkCreateImageView(s_vk->dev, &iv, NULL, &s_sc_view[i]);
    }
    /* Delay ps4_cas_init() until the first presented frame so Mesa/glslang
     * does not spawn shader worker threads before guest-main starts. */

    s_vk_ready = 1;
    ps4_log("[PS4-VK] 1080p Vulkan 1.3 swapchain ready (%ux%u, %u images, %s, %s)\n",
            s_sc_ext.width, s_sc_ext.height, s_sc_n,
            mode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX" : "FIFO", s_vk->name);
    return 1;
}

#define DBG_OV_W 168
#define DBG_OV_H 144

static struct nvk_image s_dbg_im;
static VkBuffer         s_dbg_buf = VK_NULL_HANDLE;
static VkDeviceMemory   s_dbg_mem = VK_NULL_HANDLE;
static uint32_t        *s_dbg_ptr = NULL;
static int              s_dbg_ready = 0;

/* Minimal 5x7 font (5 columns, bit 0 = top row, bit 6 = bottom row). */
static const uint8_t *dbg_glyph5x7(char c)
{
    static const uint8_t sp[5] = {0,0,0,0,0};
    static const uint8_t A[5]  = {0x7E,0x11,0x11,0x11,0x7E};
    static const uint8_t B[5]  = {0x7F,0x49,0x49,0x49,0x36};
    static const uint8_t C[5]  = {0x3E,0x41,0x41,0x41,0x22};
    static const uint8_t D[5]  = {0x7F,0x41,0x41,0x22,0x1C};
    static const uint8_t E[5]  = {0x7F,0x49,0x49,0x49,0x41};
    static const uint8_t F[5]  = {0x7F,0x09,0x09,0x09,0x01};
    static const uint8_t G[5]  = {0x3E,0x41,0x49,0x49,0x7A};
    static const uint8_t H[5]  = {0x7F,0x08,0x08,0x08,0x7F};
    static const uint8_t I[5]  = {0x00,0x41,0x7F,0x41,0x00};
    static const uint8_t J[5]  = {0x20,0x40,0x41,0x3F,0x01};
    static const uint8_t K[5]  = {0x7F,0x08,0x14,0x22,0x41};
    static const uint8_t L[5]  = {0x7F,0x40,0x40,0x40,0x40};
    static const uint8_t M[5]  = {0x7F,0x02,0x0C,0x02,0x7F};
    static const uint8_t N[5]  = {0x7F,0x04,0x08,0x10,0x7F};
    static const uint8_t O[5]  = {0x3E,0x41,0x41,0x41,0x3E};
    static const uint8_t P[5]  = {0x7F,0x09,0x09,0x09,0x06};
    static const uint8_t Q[5]  = {0x3E,0x41,0x51,0x21,0x5E};
    static const uint8_t R[5]  = {0x7F,0x09,0x19,0x29,0x46};
    static const uint8_t S[5]  = {0x46,0x49,0x49,0x49,0x31};
    static const uint8_t T[5]  = {0x01,0x01,0x7F,0x01,0x01};
    static const uint8_t U[5]  = {0x3F,0x40,0x40,0x40,0x3F};
    static const uint8_t V[5]  = {0x1F,0x20,0x40,0x20,0x1F};
    static const uint8_t W[5]  = {0x3F,0x40,0x38,0x40,0x3F};
    static const uint8_t X[5]  = {0x63,0x14,0x08,0x14,0x63};
    static const uint8_t Y[5]  = {0x07,0x08,0x70,0x08,0x07};
    static const uint8_t Z[5]  = {0x61,0x51,0x49,0x45,0x43};
    static const uint8_t n0[5] = {0x3E,0x51,0x49,0x45,0x3E};
    static const uint8_t n1[5] = {0x00,0x42,0x7F,0x40,0x00};
    static const uint8_t n2[5] = {0x42,0x61,0x51,0x49,0x46};
    static const uint8_t n3[5] = {0x21,0x41,0x45,0x4B,0x31};
    static const uint8_t n4[5] = {0x18,0x14,0x12,0x7F,0x10};
    static const uint8_t n5[5] = {0x27,0x45,0x45,0x45,0x39};
    static const uint8_t n6[5] = {0x3C,0x4A,0x49,0x49,0x30};
    static const uint8_t n7[5] = {0x01,0x71,0x09,0x05,0x03};
    static const uint8_t n8[5] = {0x36,0x49,0x49,0x49,0x36};
    static const uint8_t n9[5] = {0x06,0x49,0x49,0x29,0x1E};
    static const uint8_t sl[5] = {0x20,0x10,0x08,0x04,0x02};
    static const uint8_t pl[5] = {0x08,0x08,0x3E,0x08,0x08};
    static const uint8_t gt[5] = {0x41,0x22,0x14,0x08,0x00};
    static const uint8_t lb[5] = {0x00,0x7F,0x41,0x41,0x00};
    static const uint8_t rb[5] = {0x00,0x41,0x41,0x7F,0x00};
    static const uint8_t eq[5] = {0x14,0x14,0x14,0x14,0x14};
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    switch (c) {
    case 'A': return A; case 'B': return B; case 'C': return C; case 'D': return D;
    case 'E': return E; case 'F': return F; case 'G': return G; case 'H': return H;
    case 'I': return I; case 'J': return J; case 'K': return K; case 'L': return L;
    case 'M': return M; case 'N': return N; case 'O': return O; case 'P': return P;
    case 'Q': return Q; case 'R': return R; case 'S': return S; case 'T': return T;
    case 'U': return U; case 'V': return V; case 'W': return W; case 'X': return X;
    case 'Y': return Y; case 'Z': return Z;
    case '0': return n0; case '1': return n1; case '2': return n2; case '3': return n3;
    case '4': return n4; case '5': return n5; case '6': return n6; case '7': return n7;
    case '8': return n8; case '9': return n9;
    case '/': return sl; case '+': return pl; case '>': return gt;
    case '[': return lb; case ']': return rb; case '=': return eq;
    default:  return sp;
    }
}

static void dbg_draw_str(uint32_t *fb, int x, int y, const char *s, uint32_t col)
{
    for (; *s; s++, x += 6) {
        const uint8_t *g = dbg_glyph5x7(*s);
        for (int cx = 0; cx < 5; cx++) {
            uint8_t bits = g[cx];
            int px = x + cx;
            if ((unsigned)px >= DBG_OV_W) continue;
            for (int cy = 0; cy < 7; cy++) {
                int py = y + cy;
                if ((unsigned)py >= DBG_OV_H) continue;
                if (bits & (1u << cy))
                    fb[py * DBG_OV_W + px] = col;
            }
        }
    }
}

static void ps4_dbg_overlay_init(void)
{
    if (s_dbg_ready || !s_vk) return;
    if (!nvk_image_new(&s_dbg_im, VK_FORMAT_B8G8R8A8_UNORM, DBG_OV_W, DBG_OV_H, 1,
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return;
    VkDeviceSize sz = (VkDeviceSize)DBG_OV_W * DBG_OV_H * 4u;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = sz;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(s_vk->dev, &bci, NULL, &s_dbg_buf) != VK_SUCCESS)
        return;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(s_vk->dev, s_dbg_buf, &mr);
    int mt = nvk_mem_type(mr.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          0);
    if (mt < 0) return;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = (uint32_t)mt;
    if (vkAllocateMemory(s_vk->dev, &mai, NULL, &s_dbg_mem) != VK_SUCCESS)
        return;
    if (vkBindBufferMemory(s_vk->dev, s_dbg_buf, s_dbg_mem, 0) != VK_SUCCESS)
        return;
    if (vkMapMemory(s_vk->dev, s_dbg_mem, 0, sz, 0, (void **)&s_dbg_ptr) != VK_SUCCESS)
        return;
    s_dbg_ready = 1;
}

static void ps4_dbg_draw_overlay(VkCommandBuffer cb, VkImage dst)
{
    if (!s_dbg_ready) {
        ps4_dbg_overlay_init();
        if (!s_dbg_ready) return;
    }
    uint32_t *fb = s_dbg_ptr;
    const uint32_t bg     = 0xFF10141Au;
    const uint32_t border = 0xFF3A88FFu;
    const uint32_t sel_bg = 0xFF283448u;
    const uint32_t white  = 0xFFFFFFFFu;
    const uint32_t yellow = 0xFFFFE040u;
    const uint32_t green  = 0xFF30E850u;
    const uint32_t red    = 0xFFFF4040u;
    const uint32_t cyan   = 0xFF40D8FFu;

    for (int y = 0; y < DBG_OV_H; y++) {
        for (int x = 0; x < DBG_OV_W; x++) {
            int bd = (x == 0 || y == 0 || x == DBG_OV_W - 1 || y == DBG_OV_H - 1 || y == 14);
            fb[y * DBG_OV_W + x] = bd ? border : bg;
        }
    }
    dbg_draw_str(fb, 6, 4,
                 g_ps4_dbg_page ? "RADV 2/2 [L1/R1]" : "DEV 1/2 [L1/R1]",
                 g_ps4_dbg_page ? yellow : cyan);
    int cur = g_ps4_dbg_cursor;
    for (int i = 0; i < PS4_DBG_ITEM_COUNT; i++) {
        int y = 18 + i * 9;
        if (i == cur) {
            for (int ry = y - 1; ry < y + 8; ry++)
                for (int rx = 2; rx < DBG_OV_W - 2; rx++)
                    fb[ry * DBG_OV_W + rx] = sel_bg;
            dbg_draw_str(fb, 4, y, ">", yellow);
        }
        dbg_draw_str(fb, 12, y, ps4_dbg_menu_label(i), i == cur ? yellow : white);
        int v = ps4_dbg_menu_get(i);
        if (!g_ps4_dbg_page && i == 12) {
            const char *lt = (v == 1) ? "0.6" : (v == 2) ? "0.4" : "1.0";
            uint32_t lc = (v == 0) ? green : (v == 1) ? yellow : red;
            dbg_draw_str(fb, DBG_OV_W - 22, y, lt, lc);
        } else {
            dbg_draw_str(fb, DBG_OV_W - 22, y, v ? "ON" : "OFF", v ? green : red);
        }
    }

    nvk_image_barrier(cb, s_dbg_im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bic;
    memset(&bic, 0, sizeof bic);
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = DBG_OV_W;
    bic.imageExtent.height = DBG_OV_H;
    bic.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cb, s_dbg_buf, s_dbg_im.img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    nvk_image_barrier(cb, s_dbg_im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    nvk_image_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit ob;
    memset(&ob, 0, sizeof ob);
    ob.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ob.srcSubresource.layerCount = 1;
    ob.srcOffsets[1].x = DBG_OV_W;
    ob.srcOffsets[1].y = DBG_OV_H;
    ob.srcOffsets[1].z = 1;
    ob.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ob.dstSubresource.layerCount = 1;
    ob.dstOffsets[0].x = 40;
    ob.dstOffsets[0].y = 40;
    ob.dstOffsets[1].x = 40 + DBG_OV_W * 3;
    ob.dstOffsets[1].y = 40 + DBG_OV_H * 3;
    ob.dstOffsets[1].z = 1;
    vkCmdBlitImage(cb, s_dbg_im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ob, VK_FILTER_NEAREST);
    nvk_image_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}

static void ps4_vk_present_slot(int slot_idx, uint32_t sw, uint32_t sh)
{
    if (!s_vk_ready || slot_idx < 0 || !s_slot[slot_idx].img || !sw || !sh)
        return;

    int fi = s_fi;
    s_fi ^= 1;

    VkResult r = vkWaitForFences(s_vk->dev, 1, &s_fence[fi], VK_TRUE, 1000000000ULL);
    if (r != VK_SUCCESS) return;
    vkResetFences(s_vk->dev, 1, &s_fence[fi]);

    uint32_t img_idx = 0;
    r = vkAcquireNextImageKHR(s_vk->dev, s_sc, 200000000ULL,
                              VK_NULL_HANDLE, VK_NULL_HANDLE, &img_idx);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
        return;

    VkCommandBuffer cb = s_cb[fi];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);

    VkImage dst = s_sc_img[img_idx];

    /* Compute destination rect inside 1920x1080: in widescreen mode Burnout 3
     * renders anamorphic 16:9 inside the 4:3 buffer, so fill the full 16:9 screen. */
    uint32_t dw = s_sc_ext.width, dh = s_sc_ext.height;
    int32_t dx0 = 0, dy0 = 0, dx1 = (int32_t)dw, dy1 = (int32_t)dh;
    const char *ws_env = getenv("RECOMP_WIDESCREEN");
    int widescreen = !(ws_env && ws_env[0] == '0');
    double src_aspect = (double)sw / (double)sh;
    double dst_aspect = (double)dw / (double)dh;
    int pillarbox = !widescreen && src_aspect < dst_aspect - 0.05;
    if (pillarbox) {
        int32_t rw = (int32_t)((double)dh * src_aspect + 0.5);
        dx0 = ((int32_t)dw - rw) / 2;
        dx1 = dx0 + rw;
    }

    static int s_cas_tried;
    if (!s_cas_tried) {
        s_cas_tried = 1;
        ps4_cas_init();
    }

    if (g_ps4_dbg_cas && s_cas_ready && s_sc_view[img_idx] && s_slot[slot_idx].view) {
        if (s_cas_ds_view[slot_idx] != s_slot[slot_idx].view) {
            VkDescriptorImageInfo dii = { s_cas_smp, s_slot[slot_idx].view, VK_IMAGE_LAYOUT_GENERAL };
            VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            wr.dstSet = s_cas_ds[slot_idx];
            wr.dstBinding = 0;
            wr.descriptorCount = 1;
            wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr.pImageInfo = &dii;
            vkUpdateDescriptorSets(s_vk->dev, 1, &wr, 0, NULL);
            s_cas_ds_view[slot_idx] = s_slot[slot_idx].view;
        }
        nvk_image_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        ca.imageView = s_sc_view[img_idx];
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = pillarbox ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color.float32[3] = 1.0f;
        VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
        ri.renderArea.extent = s_sc_ext;
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cb, &ri);
        VkViewport vp = { (float)dx0, (float)dy0, (float)(dx1 - dx0), (float)(dy1 - dy0), 0.0f, 1.0f };
        VkRect2D sc = { { dx0, dy0 }, { (uint32_t)(dx1 - dx0), (uint32_t)(dy1 - dy0) } };
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_cas_pso);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_cas_pl, 0, 1, &s_cas_ds[slot_idx], 0, NULL);
        float pc[8] = {
            1.0f / (float)sw, 1.0f / (float)sh, 0.10f /* sharpness */, 0.0f,
            (float)sw / (float)s_slot[slot_idx].w, (float)sh / (float)s_slot[slot_idx].h, 0.0f, 0.0f
        };
        vkCmdPushConstants(cb, s_cas_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRendering(cb);
        nvk_image_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    } else {
        nvk_image_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (pillarbox) {
            VkClearColorValue blk = { { 0.0f, 0.0f, 0.0f, 1.0f } };
            VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &blk, 1, &rng);
        }
        VkImageBlit bl;
        memset(&bl, 0, sizeof bl);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.srcSubresource.layerCount = 1;
        bl.srcOffsets[1].x = (int32_t)sw;
        bl.srcOffsets[1].y = (int32_t)sh;
        bl.srcOffsets[1].z = 1;
        bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.dstSubresource.layerCount = 1;
        bl.dstOffsets[0].x = dx0;
        bl.dstOffsets[0].y = dy0;
        bl.dstOffsets[1].x = dx1;
        bl.dstOffsets[1].y = dy1;
        bl.dstOffsets[1].z = 1;

        vkCmdBlitImage(cb, s_slot[slot_idx].img, VK_IMAGE_LAYOUT_GENERAL,
                       dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &bl, VK_FILTER_LINEAR);

        nvk_image_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    if (g_ps4_dbg_open) {
        ps4_dbg_draw_overlay(cb, dst);
    }
    vkEndCommandBuffer(cb);

    VkSubmitInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;

    VkPresentInfoKHR pi;
    memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.swapchainCount = 1;
    pi.pSwapchains = &s_sc;
    pi.pImageIndices = &img_idx;

    nvk_queue_lock();
    VkResult sr = vkQueueSubmit(s_vk->queue, 1, &si, s_fence[fi]);
    VkResult pr = vkQueuePresentKHR(s_vk->queue, &pi);
    nvk_queue_unlock();

    static uint32_t s_pres_cnt = 0;
    static uint64_t s_fps_t0 = 0;
    static uint32_t s_fps_n = 0;
    s_pres_cnt++;
    s_fps_n++;
    if (s_pres_cnt <= 5 || (s_pres_cnt % 120) == 0) {
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        uint64_t now_ms = (uint64_t)now_ts.tv_sec * 1000ULL + (uint64_t)now_ts.tv_nsec / 1000000ULL;
        unsigned fps_x10 = 0;
        if (s_fps_t0 && now_ms > s_fps_t0)
            fps_x10 = (unsigned)((uint64_t)s_fps_n * 10000ULL / (now_ms - s_fps_t0));
        s_fps_t0 = now_ms;
        s_fps_n = 0;
        ps4_log("[PS4-VK] present #%u (%ux%u -> %ux%u) %u.%u fps submit=%d present=%d\n",
                s_pres_cnt, sw, sh, dw, dh, fps_x10 / 10u, fps_x10 % 10u, (int)sr, (int)pr);
    }
}

static void ps4_vk_shutdown(void)
{
    if (!s_vk_ready) return;
    s_vk_ready = 0;
    nvk_queue_lock();
    vkDeviceWaitIdle(s_vk->dev);
    nvk_queue_unlock();
    for (int i = 0; i < 3; i++)
        nvk_image_free(&s_slot[i]);
    for (int i = 0; i < 2; i++) {
        if (s_fence[i]) vkDestroyFence(s_vk->dev, s_fence[i], NULL);
        s_fence[i] = VK_NULL_HANDLE;
    }
    if (s_pool) {
        vkDestroyCommandPool(s_vk->dev, s_pool, NULL);
        s_pool = VK_NULL_HANDLE;
    }
    if (s_sc) {
        vkDestroySwapchainKHR(s_vk->dev, s_sc, NULL);
        s_sc = VK_NULL_HANDLE;
    }
}

int xbox_FramebufferWindowVulkan(void)
{
    return s_vk_ready;
}

void *xbox_FramebufferWindowBackTexture(uint32_t w, uint32_t h)
{
    if (!s_vk_ready || !w || !h) return NULL;
    pthread_mutex_lock(&s_pub_mu);
    int k = s_slot_back;
    pthread_mutex_unlock(&s_pub_mu);

    if (!s_slot[k].img || s_slot[k].w != w || s_slot[k].h != h) {
        nvk_queue_lock();
        vkDeviceWaitIdle(s_vk->dev);
        nvk_queue_unlock();
        nvk_image_free(&s_slot[k]);
        if (!nvk_image_new(&s_slot[k], VK_FORMAT_B8G8R8A8_UNORM, w, h, 1,
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                           VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT)) {
            return NULL;
        }
    }
    s_slot_w[k] = w;
    s_slot_h[k] = h;
    return &s_slot[k];
}

void *xbox_FramebufferWindowBackScene(uint32_t w, uint32_t h, int valid)
{
    (void)w; (void)h; (void)valid;
    return NULL;
}

void xbox_FramebufferWindowPublishTexture(void)
{
    if (!s_vk_ready) return;
    pthread_mutex_lock(&s_pub_mu);
    int old_ready = s_slot_ready;
    s_slot_ready = s_slot_back;
    if (old_ready >= 0) {
        s_slot_back = old_ready;
    } else {
        /* Pick the slot that is neither front nor ready */
        for (int i = 0; i < 3; i++) {
            if (i != s_slot_ready && i != s_slot_front) {
                s_slot_back = i;
                break;
            }
        }
    }
    s_pub_gen++;
    pthread_cond_signal(&s_pub_cv);
    pthread_mutex_unlock(&s_pub_mu);
}

#else

int xbox_FramebufferWindowVulkan(void) { return 0; }
void *xbox_FramebufferWindowBackTexture(uint32_t w, uint32_t h) { (void)w; (void)h; return NULL; }
void *xbox_FramebufferWindowBackScene(uint32_t w, uint32_t h, int valid) { (void)w; (void)h; (void)valid; return NULL; }
void xbox_FramebufferWindowPublishTexture(void) {}

#endif /* XBOXRECOMP_HAVE_VULKAN */

/* ============================================================================
 * Fallback 720p libSceVideoOut CPU presenter (used in shadPS4 if RADV fails)
 * ============================================================================ */
#define PS4_VO_W      1280u
#define PS4_VO_H      720u
#define PS4_VO_BUFS   3
#define PS4_VO_FB_SZ  (PS4_VO_W * PS4_VO_H * 4u)

static int32_t   s_vo_handle   = -1;
static void     *s_vo_mem      = NULL;
static off_t     s_vo_dmem_off = 0;
static size_t    s_vo_dmem_sz  = 0;
static uint32_t *s_vo_fb[PS4_VO_BUFS] = { NULL, NULL, NULL };
static int       s_vo_cur      = 0;
static int64_t   s_vo_flip_arg = 1;
static int       s_vo_ready    = 0;
static int       s_vo_failed   = 0;

static int ps4_vo_init(void)
{
    if (s_vo_ready)  return 1;
    if (s_vo_failed) return 0;

    s_vo_handle = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, NULL);
    if (s_vo_handle < 0) {
        s_vo_failed = 1;
        return 0;
    }

    size_t align = 0x200000;
    s_vo_dmem_sz = ((size_t)PS4_VO_BUFS * PS4_VO_FB_SZ + align - 1) & ~(align - 1);
    size_t total_dmem = sceKernelGetDirectMemorySize();
    int32_t rc = sceKernelAllocateDirectMemory(0, (off_t)total_dmem, s_vo_dmem_sz,
                                               align, 3, &s_vo_dmem_off);
    if (rc < 0)
        rc = sceKernelAllocateDirectMemory(0, (off_t)total_dmem, s_vo_dmem_sz,
                                           align, 0, &s_vo_dmem_off);
    if (rc < 0) {
        s_vo_failed = 1;
        return 0;
    }

    s_vo_mem = NULL;
    rc = sceKernelMapDirectMemory(&s_vo_mem, s_vo_dmem_sz, 0x33, 0, s_vo_dmem_off, align);
    if (rc < 0 || !s_vo_mem) {
        s_vo_failed = 1;
        return 0;
    }

    memset(s_vo_mem, 0, s_vo_dmem_sz);
    for (int i = 0; i < PS4_VO_BUFS; i++)
        s_vo_fb[i] = (uint32_t *)((uint8_t *)s_vo_mem + (size_t)i * PS4_VO_FB_SZ);

    OrbisVideoOutBufferAttribute attr;
    memset(&attr, 0, sizeof(attr));
    sceVideoOutSetBufferAttribute(&attr, 0x80000000u, 1u, 0u, PS4_VO_W, PS4_VO_H, PS4_VO_W);

    void *ptrs[PS4_VO_BUFS] = { s_vo_fb[0], s_vo_fb[1], s_vo_fb[2] };
    rc = sceVideoOutRegisterBuffers(s_vo_handle, 0, ptrs, PS4_VO_BUFS, &attr);
    if (rc < 0) {
        s_vo_failed = 1;
        return 0;
    }

    sceVideoOutSetFlipRate(s_vo_handle, 0);
    s_vo_ready = 1;
    fprintf(stderr, "[PS4-VO] Fallback %ux%u libSceVideoOut ready\n", PS4_VO_W, PS4_VO_H);
    return 1;
}

static void ps4_vo_shutdown(void)
{
    if (!s_vo_ready) return;
    if (s_vo_handle >= 0) {
        sceVideoOutClose(s_vo_handle);
        s_vo_handle = -1;
    }
    if (s_vo_mem) {
        munmap(s_vo_mem, s_vo_dmem_sz);
        s_vo_mem = NULL;
    }
    if (s_vo_dmem_sz) {
        sceKernelReleaseDirectMemory(s_vo_dmem_off, s_vo_dmem_sz);
        s_vo_dmem_sz = 0;
    }
    s_vo_ready = 0;
}

/* ============================================================================
 * Host window lifecycle & guest thread
 * ============================================================================ */
typedef struct {
    int (*fn)(void);
    int   rc;
    volatile int done;
} Ps4GuestArg;

static void *ps4_guest_thread(void *arg)
{
    Ps4GuestArg *a = (Ps4GuestArg *)arg;
    ps4_log("[PS4] Guest thread starting...\n");
    a->rc = a->fn ? a->fn() : 0;
    ps4_log("[PS4] Guest thread exited with rc=%d\n", a->rc);
    __atomic_store_n(&a->done, 1, __ATOMIC_RELEASE);
#if defined(XBOXRECOMP_HAVE_VULKAN)
    pthread_mutex_lock(&s_pub_mu);
    pthread_cond_broadcast(&s_pub_cv);
    pthread_mutex_unlock(&s_pub_mu);
#endif
    return NULL;
}

int xbox_HostWindowMain(int (*guest_main)(void))
{
    extern void takedawn_ps4_start_guards(void) __attribute__((weak));
    ps4_host_init();
    __atomic_store_n(&s_running, 1, __ATOMIC_RELEASE);

#if defined(XBOXRECOMP_HAVE_VULKAN)
    ps4_vk_init();
#endif
    if (takedawn_ps4_start_guards)
        takedawn_ps4_start_guards();

    Ps4GuestArg arg;
    arg.fn   = guest_main;
    arg.rc   = 0;
    arg.done = 0;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);

    pthread_t th;
    int prc = pthread_create(&th, &attr, ps4_guest_thread, &arg);
    ps4_log("[PS4] pthread_create(guest) rc=%d (vk_ready=%d)\n", prc, s_vk_ready);
    if (prc != 0) {
        extern void takedawn_ps4_dump_threads(void) __attribute__((weak));
        if (takedawn_ps4_dump_threads)
            takedawn_ps4_dump_threads();
        pthread_attr_destroy(&attr);
        return guest_main ? guest_main() : 1;
    }
    pthread_attr_destroy(&attr);

#if defined(XBOXRECOMP_HAVE_VULKAN)
    if (s_vk_ready) {
        while (!__atomic_load_n(&arg.done, __ATOMIC_ACQUIRE)) {
            int to_present = -1;
            uint32_t pw = 0, ph = 0;

            pthread_mutex_lock(&s_pub_mu);
            if (s_pub_gen == s_pres_gen && !__atomic_load_n(&arg.done, __ATOMIC_ACQUIRE)) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 16000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&s_pub_cv, &s_pub_mu, &ts);
            }
            if (s_slot_ready >= 0 && s_pub_gen != s_pres_gen) {
                int old_front = s_slot_front;
                s_slot_front = s_slot_ready;
                s_slot_ready = -1;
                (void)old_front;
                to_present = s_slot_front;
                pw = s_slot_w[to_present];
                ph = s_slot_h[to_present];
                s_pres_gen = s_pub_gen;
            }
            pthread_mutex_unlock(&s_pub_mu);

            if (to_present >= 0) {
                ps4_vk_present_slot(to_present, pw, ph);
            }
        }
    }
#endif

    pthread_join(th, NULL);
    __atomic_store_n(&s_running, 0, __ATOMIC_RELEASE);
#if defined(XBOXRECOMP_HAVE_VULKAN)
    ps4_vk_shutdown();
#endif
    ps4_vo_shutdown();
    return arg.rc;
}

int xbox_FramebufferWindowRunning(void)
{
    return __atomic_load_n(&s_running, __ATOMIC_ACQUIRE);
}

void xbox_FramebufferWindowStart(void)
{
#if defined(XBOXRECOMP_HAVE_VULKAN)
    if (s_vk_ready) return;
#endif
    ps4_vo_init();
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    (void)fb_va; (void)pitch;
}

void xbox_FramebufferWindowPresentPixels(const void *px, uint32_t w, uint32_t h,
                                         uint32_t pitch, uint32_t bpp)
{
    if (!px || !w || !h || bpp != 4u) return;
#if defined(XBOXRECOMP_HAVE_VULKAN)
    if (s_vk_ready) return; /* GPU zero-copy path already presented this frame */
#endif
    if (!ps4_vo_init()) return;

    const uint8_t *src_base = (const uint8_t *)px;
    uint32_t *dst_base = s_vo_fb[s_vo_cur];
    const uint32_t y_step = (h << 16) / PS4_VO_H;
    const uint32_t x_step = (w << 16) / PS4_VO_W;
    uint32_t y_acc = 0;
    for (uint32_t dy = 0; dy < PS4_VO_H; dy++) {
        const uint32_t *src_row = (const uint32_t *)(src_base + (size_t)(y_acc >> 16) * pitch);
        uint32_t *dst_row = dst_base + (size_t)dy * PS4_VO_W;
        y_acc += y_step;
        uint32_t x_acc = 0;
        for (uint32_t dx = 0; dx < PS4_VO_W; dx++) {
            dst_row[dx] = src_row[x_acc >> 16] | 0xFF000000u;
            x_acc += x_step;
        }
    }
    int32_t frc = sceVideoOutSubmitFlip(s_vo_handle, s_vo_cur, ORBIS_VIDEO_OUT_FLIP_VSYNC, s_vo_flip_arg);
    if (frc == 0) {
        s_vo_flip_arg++;
        s_vo_cur = (s_vo_cur + 1) % PS4_VO_BUFS;
    }
}

void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    if (!fb_va) return;
#if defined(XBOXRECOMP_HAVE_VULKAN)
    if (s_vk_ready) return;
#endif
    const struct nv2a_pb_present *pres = nv2a_pb_present_state();
    uint32_t sw = (pres && pres->w >= 64 && pres->w <= 1920) ? pres->w : 640u;
    uint32_t sh = (pres && pres->h >= 64 && pres->h <= 1080) ? pres->h : 480u;
    if (!pitch) pitch = sw * 4u;
    const uint8_t *src_base = (const uint8_t *)(uintptr_t)xbox_GetMemoryOffset() + fb_va;
    xbox_FramebufferWindowPresentPixels(src_base, sw, sh, pitch, 4u);
}

int xbox_FramebufferWindowVblank(uint64_t *t_ns, uint64_t *period_ns)
{
    (void)t_ns; (void)period_ns;
    return 0;
}

int xbox_FramebufferDumpBmp(const char *path)
{
    (void)path;
    return 0;
}

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    (void)name; (void)max_chars;
}

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    (void)draws;
}

void xbox_HostWindowSetTitle(const char *title)
{
    if (title && *title)
        snprintf(s_window_title, sizeof(s_window_title), "%s", title);
}

void xbox_FramebufferWindowSetRestart(void (*fn)(void))
{
    s_restart_fn = fn;
}

void xbox_HostWindowShot(const char *path) { (void)path; }
void xbox_HostWindowShotBurst(const char *prefix, unsigned n)
{
    (void)prefix; (void)n;
}

void xbox_HostReportProbe(int may_init)
{
    (void)may_init;
    fprintf(stderr, "[PS4] System: PlayStation 4 (Orbis OS / AMD Jaguar x86-64 / Mesa 26.0.8 RADV Vulkan 1.3)\n");
}

#endif /* __ORBIS__ || PS4 */
