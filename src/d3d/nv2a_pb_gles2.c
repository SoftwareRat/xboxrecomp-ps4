/*
 * nv2a_pb_gles2.c - Hardware-accelerated NV2A pushbuffer backend for PlayStation 4
 *                   using Sony's Piglet (OpenGL ES 2.0 + EGL) and ShaccVSH.
 *
 * Implements struct nv2a_pb_backend (on_clear, on_zclear, on_draw, on_flip,
 * sync_guest, on_flip_ready) and drives the PS4's AMD GCN GPU at 1080p / 60fps.
 */
#if defined(__ORBIS__) || defined(PS4)

#include "d3d8_gles2.h"
#include "d3d8_swizzle.h"
#include "nv2a_pb_state.h"
#include "nv2a_backend_common.h"
#include "nv2a_texrep.h"
#include "platform/ps4_host.h"
#include "platform/recomp_env.h"
#include "xbox_memory_layout.h"

#include <stdbool.h>
#include <orbis/libkernel.h>
#include <orbis/Pigletv2VSH.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Dynamic Piglet / EGL / GLES2 Symbol Table (resolved via sceKernelDlsym)
 *
 * Resolving libScePigletv2VSH symbols at runtime after sceKernelLoadStartModule
 * removes libScePigletv2VSH.so from DT_NEEDED, allowing -z now (clean 3-segment
 * FSELF with zero duplicate PT_LOAD) while preventing eager VSH resolution
 * crashes (CE-34878-0) before main() runs.
 * ============================================================================ */

#define PGL_SYM_LIST(X) \
    X(bool, scePigletSetConfigurationVSH, (const OrbisPglConfig *)) \
    X(EGLDisplay, eglGetDisplay, (EGLNativeDisplayType)) \
    X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *)) \
    X(EGLBoolean, eglBindAPI, (EGLenum)) \
    X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *)) \
    X(EGLSurface, eglCreateWindowSurface, (EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *)) \
    X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *)) \
    X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext)) \
    X(EGLBoolean, eglSwapInterval, (EGLDisplay, EGLint)) \
    X(EGLBoolean, eglSwapBuffers, (EGLDisplay, EGLSurface)) \
    X(EGLBoolean, eglDestroyContext, (EGLDisplay, EGLContext)) \
    X(EGLBoolean, eglDestroySurface, (EGLDisplay, EGLSurface)) \
    X(EGLBoolean, eglTerminate, (EGLDisplay)) \
    X(EGLint, eglGetError, (void)) \
    X(const GLubyte *, glGetString, (GLenum)) \
    X(GLuint, glCreateShader, (GLenum)) \
    X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
    X(void, glCompileShader, (GLuint)) \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint *)) \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    X(void, glDeleteShader, (GLuint)) \
    X(GLuint, glCreateProgram, (void)) \
    X(void, glAttachShader, (GLuint, GLuint)) \
    X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *)) \
    X(void, glLinkProgram, (GLuint)) \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint *)) \
    X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    X(void, glDeleteProgram, (GLuint)) \
    X(void, glUseProgram, (GLuint)) \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar *)) \
    X(void, glUniform1i, (GLint, GLint)) \
    X(void, glUniform1f, (GLint, GLfloat)) \
    X(void, glUniform2f, (GLint, GLfloat, GLfloat)) \
    X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, glUniform4fv, (GLint, GLsizei, const GLfloat *)) \
    X(void, glGenBuffers, (GLsizei, GLuint *)) \
    X(void, glBindBuffer, (GLenum, GLuint)) \
    X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
    X(void, glGenTextures, (GLsizei, GLuint *)) \
    X(void, glDeleteTextures, (GLsizei, const GLuint *)) \
    X(void, glActiveTexture, (GLenum)) \
    X(void, glBindTexture, (GLenum, GLuint)) \
    X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
    X(void, glTexParameteri, (GLenum, GLenum, GLint)) \
    X(void, glGenFramebuffers, (GLsizei, GLuint *)) \
    X(void, glDeleteFramebuffers, (GLsizei, const GLuint *)) \
    X(void, glBindFramebuffer, (GLenum, GLuint)) \
    X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
    X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) \
    X(void, glGenRenderbuffers, (GLsizei, GLuint *)) \
    X(void, glDeleteRenderbuffers, (GLsizei, const GLuint *)) \
    X(void, glBindRenderbuffer, (GLenum, GLuint)) \
    X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
    X(void, glViewport, (GLint, GLint, GLsizei, GLsizei)) \
    X(void, glEnable, (GLenum)) \
    X(void, glDisable, (GLenum)) \
    X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) \
    X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, glClearDepthf, (GLfloat)) \
    X(void, glClearStencil, (GLint)) \
    X(void, glClear, (GLbitfield)) \
    X(void, glDepthFunc, (GLenum)) \
    X(void, glDepthMask, (GLboolean)) \
    X(void, glStencilFunc, (GLenum, GLint, GLuint)) \
    X(void, glStencilMask, (GLuint)) \
    X(void, glStencilOp, (GLenum, GLenum, GLenum)) \
    X(void, glBlendFunc, (GLenum, GLenum)) \
    X(void, glBlendEquation, (GLenum)) \
    X(void, glBlendColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, glCullFace, (GLenum)) \
    X(void, glFrontFace, (GLenum)) \
    X(void, glPolygonOffset, (GLfloat, GLfloat)) \
    X(void, glEnableVertexAttribArray, (GLuint)) \
    X(void, glDisableVertexAttribArray, (GLuint)) \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
    X(void, glDrawArrays, (GLenum, GLint, GLsizei)) \
    X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *)) \
    X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)) \
    X(void, glFlush, (void)) \
    X(GLenum, glCheckFramebufferStatus, (GLenum)) \
    X(GLenum, glGetError, (void))

#define PGL_DECL(ret, name, args) static ret (*pgl_##name) args = NULL;
PGL_SYM_LIST(PGL_DECL)
#undef PGL_DECL

static int pgl_resolve_symbols(int32_t mod)
{
    if (mod < 0) return 0;
#define PGL_LOAD(ret, name, args) do { \
    void *_fn = NULL; \
    if (sceKernelDlsym(mod, #name, &_fn) < 0 || !_fn) { \
        fprintf(stderr, "[PS4-GLES2] sceKernelDlsym failed for %s\n", #name); \
        return 0; \
    } \
    pgl_##name = (ret (*) args)_fn; \
} while (0);
    PGL_SYM_LIST(PGL_LOAD)
#undef PGL_LOAD
    return 1;
}

#define scePigletSetConfigurationVSH pgl_scePigletSetConfigurationVSH
#define eglGetDisplay                pgl_eglGetDisplay
#define eglInitialize                pgl_eglInitialize
#define eglBindAPI                   pgl_eglBindAPI
#define eglChooseConfig              pgl_eglChooseConfig
#define eglCreateWindowSurface       pgl_eglCreateWindowSurface
#define eglCreateContext             pgl_eglCreateContext
#define eglMakeCurrent               pgl_eglMakeCurrent
#define eglSwapInterval              pgl_eglSwapInterval
#define eglSwapBuffers               pgl_eglSwapBuffers
#define eglDestroyContext            pgl_eglDestroyContext
#define eglDestroySurface            pgl_eglDestroySurface
#define eglTerminate                 pgl_eglTerminate
#define eglGetError                  pgl_eglGetError
#define glGetString                  pgl_glGetString
#define glCreateShader               pgl_glCreateShader
#define glShaderSource               pgl_glShaderSource
#define glCompileShader              pgl_glCompileShader
#define glGetShaderiv                pgl_glGetShaderiv
#define glGetShaderInfoLog           pgl_glGetShaderInfoLog
#define glDeleteShader               pgl_glDeleteShader
#define glCreateProgram              pgl_glCreateProgram
#define glAttachShader               pgl_glAttachShader
#define glBindAttribLocation         pgl_glBindAttribLocation
#define glLinkProgram                pgl_glLinkProgram
#define glGetProgramiv               pgl_glGetProgramiv
#define glGetProgramInfoLog          pgl_glGetProgramInfoLog
#define glDeleteProgram              pgl_glDeleteProgram
#define glUseProgram                 pgl_glUseProgram
#define glGetUniformLocation         pgl_glGetUniformLocation
#define glUniform1i                  pgl_glUniform1i
#define glUniform1f                  pgl_glUniform1f
#define glUniform2f                  pgl_glUniform2f
#define glUniform4f                  pgl_glUniform4f
#define glUniform4fv                 pgl_glUniform4fv
#define glGenBuffers                 pgl_glGenBuffers
#define glBindBuffer                 pgl_glBindBuffer
#define glBufferData                 pgl_glBufferData
#define glGenTextures                pgl_glGenTextures
#define glDeleteTextures             pgl_glDeleteTextures
#define glActiveTexture              pgl_glActiveTexture
#define glBindTexture                pgl_glBindTexture
#define glTexImage2D                 pgl_glTexImage2D
#define glTexParameteri              pgl_glTexParameteri
#define glGenFramebuffers            pgl_glGenFramebuffers
#define glDeleteFramebuffers         pgl_glDeleteFramebuffers
#define glBindFramebuffer            pgl_glBindFramebuffer
#define glFramebufferTexture2D       pgl_glFramebufferTexture2D
#define glFramebufferRenderbuffer    pgl_glFramebufferRenderbuffer
#define glGenRenderbuffers           pgl_glGenRenderbuffers
#define glDeleteRenderbuffers        pgl_glDeleteRenderbuffers
#define glBindRenderbuffer           pgl_glBindRenderbuffer
#define glRenderbufferStorage        pgl_glRenderbufferStorage
#define glViewport                   pgl_glViewport
#define glEnable                     pgl_glEnable
#define glDisable                    pgl_glDisable
#define glColorMask                  pgl_glColorMask
#define glClearColor                 pgl_glClearColor
#define glClearDepthf                pgl_glClearDepthf
#define glClearStencil               pgl_glClearStencil
#define glClear                      pgl_glClear
#define glDepthFunc                  pgl_glDepthFunc
#define glDepthMask                  pgl_glDepthMask
#define glStencilFunc                pgl_glStencilFunc
#define glStencilMask                pgl_glStencilMask
#define glStencilOp                  pgl_glStencilOp
#define glBlendFunc                  pgl_glBlendFunc
#define glBlendEquation              pgl_glBlendEquation
#define glBlendColor                 pgl_glBlendColor
#define glCullFace                   pgl_glCullFace
#define glFrontFace                  pgl_glFrontFace
#define glPolygonOffset              pgl_glPolygonOffset
#define glEnableVertexAttribArray    pgl_glEnableVertexAttribArray
#define glDisableVertexAttribArray   pgl_glDisableVertexAttribArray
#define glVertexAttribPointer        pgl_glVertexAttribPointer
#define glDrawArrays                 pgl_glDrawArrays
#define glDrawElements               pgl_glDrawElements
#define glReadPixels                 pgl_glReadPixels
#define glFlush                      pgl_glFlush
#define glCheckFramebufferStatus     pgl_glCheckFramebufferStatus
#define glGetError                   pgl_glGetError

/* ============================================================================
 * Piglet EGL + GLES2 Context
 * ============================================================================ */

#define PS4_DISPLAY_W 1920
#define PS4_DISPLAY_H 1080

static EGLDisplay s_egl_dpy = EGL_NO_DISPLAY;
static EGLSurface s_egl_sfc = EGL_NO_SURFACE;
static EGLContext s_egl_ctx = EGL_NO_CONTEXT;
static int        s_gl_ready = 0;
static int        s_win_w = PS4_DISPLAY_W;
static int        s_win_h = PS4_DISPLAY_H;
static int        s_render_scale = 2; /* 2x (1280x960 -> 1080p) default on PS4 */
static uint32_t   s_flip_gen = 0;

/* Built-in shaders */
static GLuint s_vs_pass_id   = 0; /* 2D screen-space vertex shader */
static GLuint s_fs_default   = 0; /* default texture * diffuse fragment shader */
static GLuint s_prog_present = 0; /* fullscreen flip presentation quad */
static GLint  s_present_u_tex = -1;
static GLuint s_present_vbo  = 0;

/* Streaming geometry buffers */
static GLuint   s_vbo = 0;
static GLuint   s_ibo = 0;
static float   *s_vtx_scratch = NULL;
static size_t   s_vtx_cap_floats = 0;
static uint32_t *s_idx32_scratch = NULL;
static uint16_t *s_idx16_scratch = NULL;
static size_t   s_idx_cap = 0;
static int      s_have_uint_idx = 0;
static int      s_have_depth24_stencil8 = 0;

/* White 1x1 fallback texture */
static GLuint s_white_tex = 0;
static GLuint s_white_cube = 0;

/* ============================================================================
 * Render Target (FBO) Cache
 * ============================================================================ */

#define MAX_RT_CACHE 32

typedef struct {
    uint32_t offset;
    uint32_t gw, gh;     /* guest dimensions */
    uint32_t hw, hh;     /* host scaled dimensions */
    GLuint   fbo;
    GLuint   color_tex;
    GLuint   depth_rb;
    int      used;
    int      has_gpu_draws;
} GlRenderTarget;

static GlRenderTarget s_rts[MAX_RT_CACHE];
static GlRenderTarget *s_cur_rt = NULL;

/* ============================================================================
 * Texture Cache
 * ============================================================================ */

#define MAX_TEX_CACHE 512

typedef struct {
    uint32_t offset, fmt, w, h, pitch, levels;
    int      cube;
    uint64_t hash;
    uint32_t last_flip;
    GLuint   gl_tex;
    int      used;
} GlTexEntry;

static GlTexEntry s_tex_cache[MAX_TEX_CACHE];
static uint32_t  *s_tex_decode_buf = NULL;
static size_t     s_tex_decode_cap = 0;

/* ============================================================================
 * Shader Program Cache
 * ============================================================================ */

#define MAX_PROG_CACHE 256

typedef struct {
    uint32_t vsh_hash;
    uint32_t rc_hash;
    int      is_prog;
    GLuint   prog;
    GLint    u_c;
    GLint    u_vp_scale;
    GLint    u_vp_off;
    GLint    u_inv_fb;
    GLint    u_fog_param;
    GLint    u_fog_mode;
    GLint    u_fog_gen;
    GLint    u_tex[4];
    GLint    u_cube[4];
    GLint    u_rc_c0;
    GLint    u_rc_c1;
    GLint    u_rc_sf0;
    GLint    u_rc_sf1;
    GLint    u_fog_color;
    GLint    u_atest;
    uint16_t inputs_read;
    int      used;
} GlProgEntry;

static GlProgEntry s_prog_cache[MAX_PROG_CACHE];

/* ============================================================================
 * Helpers
 * ============================================================================ */

static uint32_t fnv1a_32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static uint64_t fnv1a_64_sampled(const uint8_t *p, size_t len)
{
    uint64_t h = 14695981039346656037ULL;
    size_t step = (len > 4096) ? (len / 512) : 1;
    if (step < 1) step = 1;
    for (size_t i = 0; i < len; i += step) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    if (len > 0) {
        h ^= p[len - 1];
        h *= 1099511628211ULL;
    }
    return h;
}

static void argb_to_vec4(uint32_t c, float out[4])
{
    out[0] = ((c >> 16) & 0xFF) / 255.0f;
    out[1] = ((c >>  8) & 0xFF) / 255.0f;
    out[2] = ((c >>  0) & 0xFF) / 255.0f;
    out[3] = ((c >> 24) & 0xFF) / 255.0f;
}

static GLuint compile_shader(GLenum type, const char *src)
{
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), NULL, log);
        ps4_log("[PS4-GLES2] Shader compile error (%s): %s\n",
                type == GL_VERTEX_SHADER ? "VS" : "FS", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

/* ============================================================================
 * Built-in Shaders
 * ============================================================================ */

static const char k_vs_pass_src[] =
    "precision highp float;\n"
    "attribute vec4 a0;\n"
    "attribute vec4 a3;\n"
    "attribute vec4 a4;\n"
    "attribute vec4 a9;\n"
    "attribute vec4 a10;\n"
    "attribute vec4 a11;\n"
    "attribute vec4 a12;\n"
    "uniform vec2 u_inv_fb;\n"
    "varying vec4 v_d0;\n"
    "varying vec4 v_d1;\n"
    "varying vec4 v_t0;\n"
    "varying vec4 v_t1;\n"
    "varying vec4 v_t2;\n"
    "varying vec4 v_t3;\n"
    "varying float v_fog;\n"
    "void main() {\n"
    "    float nx = a0.x * u_inv_fb.x * 2.0 - 1.0;\n"
    "    float ny = 1.0 - a0.y * u_inv_fb.y * 2.0;\n"
    "    float nz = clamp(a0.z, 0.0, 1.0) * 2.0 - 1.0;\n"
    "    gl_Position = vec4(nx, ny, nz, 1.0);\n"
    "    v_d0 = a3; v_d1 = a4;\n"
    "    v_t0 = a9; v_t1 = a10; v_t2 = a11; v_t3 = a12;\n"
    "    v_fog = 1.0;\n"
    "}\n";

static const char k_fs_default_src[] =
    "precision highp float;\n"
    "varying vec4 v_d0;\n"
    "varying vec4 v_t0;\n"
    "uniform sampler2D u_tex0;\n"
    "void main() {\n"
    "    gl_FragColor = texture2D(u_tex0, v_t0.xy) * v_d0;\n"
    "}\n";

static const char k_vs_present_src[] =
    "precision highp float;\n"
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "    v_uv = a_uv;\n"
    "}\n";

static const char k_fs_present_src[] =
    "precision highp float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "void main() {\n"
    "    gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);\n"
    "}\n";

/* ============================================================================
 * Context Init / Shutdown
 * ============================================================================ */

int nv2a_pb_gles2_init_context(int width, int height)
{
    if (s_gl_ready)
        return 1;

    if (!ps4_host_load_piglet() || !pgl_resolve_symbols(ps4_host_piglet_module())) {
        fprintf(stderr, "[PS4-GLES2] Piglet module or symbols unavailable\n");
        return 0;
    }

    if (width <= 0) width = PS4_DISPLAY_W;
    if (height <= 0) height = PS4_DISPLAY_H;
    s_win_w = width;
    s_win_h = height;

    OrbisPglConfig pgl_cfg;
    memset(&pgl_cfg, 0, sizeof(pgl_cfg));
    pgl_cfg.size = sizeof(pgl_cfg);
    pgl_cfg.flags = ORBIS_PGL_FLAGS_USE_COMPOSITE_EXT |
                    ORBIS_PGL_FLAGS_USE_FLEXIBLE_MEMORY | 0x60;
    pgl_cfg.processOrder = 1;
    pgl_cfg.systemSharedMemorySize    = 64u  * 1024u * 1024u;
    pgl_cfg.videoSharedMemorySize     = 128u * 1024u * 1024u;
    pgl_cfg.maxMappedFlexibleMemory   = 64u  * 1024u * 1024u;
    pgl_cfg.drawCommandBufferSize     = 2u * 1024u * 1024u;
    pgl_cfg.lcueResourceBufferSize    = 2u * 1024u * 1024u;
    pgl_cfg.dbgPosCmd_0x40 = (uint32_t)width;
    pgl_cfg.dbgPosCmd_0x44 = (uint32_t)height;
    pgl_cfg.unk_0x5C = 2;

    if (!scePigletSetConfigurationVSH(&pgl_cfg)) {
        ps4_log("[PS4-GLES2] scePigletSetConfigurationVSH failed\n");
        return 0;
    }

    s_egl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (s_egl_dpy == EGL_NO_DISPLAY) {
        /* Retry with leaner memory pools in case Direct Memory is tight */
        pgl_cfg.systemSharedMemorySize  = 32u * 1024u * 1024u;
        pgl_cfg.videoSharedMemorySize   = 64u * 1024u * 1024u;
        pgl_cfg.maxMappedFlexibleMemory = 32u * 1024u * 1024u;
        pgl_cfg.drawCommandBufferSize   = 1u * 1024u * 1024u;
        pgl_cfg.lcueResourceBufferSize  = 1u * 1024u * 1024u;
        scePigletSetConfigurationVSH(&pgl_cfg);
        s_egl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    if (s_egl_dpy == EGL_NO_DISPLAY) {
        ps4_log("[PS4-GLES2] eglGetDisplay failed (0x%x)\n", eglGetError());
        return 0;
    }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(s_egl_dpy, &major, &minor)) {
        ps4_log("[PS4-GLES2] eglInitialize failed (0x%x)\n", eglGetError());
        return 0;
    }

    eglBindAPI(EGL_OPENGL_ES_API);

    /* Window surface uses 0 depth/stencil (matching OpenOrbis PigletApplication);
     * NV2A render targets attach their own FBO depth/stencil buffers. */
    static const EGLint k_cfg_attribs[] = {
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 0,
        EGL_STENCIL_SIZE, 0,
        EGL_SAMPLE_BUFFERS, 0,
        EGL_SAMPLES, 0,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_NONE
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!eglChooseConfig(s_egl_dpy, k_cfg_attribs, &cfg, 1, &ncfg) || ncfg < 1) {
        ps4_log("[PS4-GLES2] eglChooseConfig failed (0x%x, ncfg=%d)\n", eglGetError(), (int)ncfg);
        return 0;
    }

    OrbisPglWindow win = { 0, (khronos_uint32_t)width, (khronos_uint32_t)height, 0 };
    static const EGLint k_win_attribs[] = {
        EGL_RENDER_BUFFER, EGL_BACK_BUFFER,
        EGL_NONE
    };
    s_egl_sfc = eglCreateWindowSurface(s_egl_dpy, cfg, &win, k_win_attribs);
    if (s_egl_sfc == EGL_NO_SURFACE) {
        ps4_log("[PS4-GLES2] eglCreateWindowSurface failed (0x%x)\n", eglGetError());
        return 0;
    }

    static const EGLint k_ctx_attribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE
    };
    s_egl_ctx = eglCreateContext(s_egl_dpy, cfg, EGL_NO_CONTEXT, k_ctx_attribs);
    if (s_egl_ctx == EGL_NO_CONTEXT) {
        ps4_log("[PS4-GLES2] eglCreateContext failed (0x%x)\n", eglGetError());
        return 0;
    }

    if (!eglMakeCurrent(s_egl_dpy, s_egl_sfc, s_egl_sfc, s_egl_ctx)) {
        ps4_log("[PS4-GLES2] eglMakeCurrent failed (0x%x)\n", eglGetError());
        return 0;
    }

    /* Burnout 3 already paces at 60 Hz via VBlank; swap interval 0 avoids
     * double-waiting and dropping to 30 FPS on 17 ms frames. */
    eglSwapInterval(s_egl_dpy, 0);

    const char *exts = (const char *)glGetString(GL_EXTENSIONS);
    if (exts) {
        s_have_uint_idx = (strstr(exts, "GL_OES_element_index_uint") != NULL);
        s_have_depth24_stencil8 = (strstr(exts, "GL_OES_packed_depth_stencil") != NULL);
    }

    ps4_log("[PS4-GLES2] Hardware GPU Context ready %dx%d | %s | %s | uint_idx=%d d24s8=%d\n",
            width, height,
            (const char *)glGetString(GL_VERSION),
            (const char *)glGetString(GL_RENDERER),
            s_have_uint_idx, s_have_depth24_stencil8);

    /* Built-in shaders */
    s_vs_pass_id = compile_shader(GL_VERTEX_SHADER, k_vs_pass_src);
    s_fs_default = compile_shader(GL_FRAGMENT_SHADER, k_fs_default_src);

    GLuint pvs = compile_shader(GL_VERTEX_SHADER, k_vs_present_src);
    GLuint pfs = compile_shader(GL_FRAGMENT_SHADER, k_fs_present_src);
    if (pvs && pfs) {
        s_prog_present = glCreateProgram();
        glAttachShader(s_prog_present, pvs);
        glAttachShader(s_prog_present, pfs);
        glBindAttribLocation(s_prog_present, 0, "a_pos");
        glBindAttribLocation(s_prog_present, 1, "a_uv");
        glLinkProgram(s_prog_present);
        s_present_u_tex = glGetUniformLocation(s_prog_present, "u_tex");
        glDeleteShader(pvs);
        glDeleteShader(pfs);
    }

    glGenBuffers(1, &s_vbo);
    glGenBuffers(1, &s_ibo);
    glGenBuffers(1, &s_present_vbo);

    /* Fallback 1x1 white textures */
    static const uint32_t k_white = 0xFFFFFFFFu;
    glGenTextures(1, &s_white_tex);
    glBindTexture(GL_TEXTURE_2D, s_white_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &k_white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    glGenTextures(1, &s_white_cube);
    glBindTexture(GL_TEXTURE_CUBE_MAP, s_white_cube);
    for (int f = 0; f < 6; f++) {
        glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, 1, 1, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, &k_white);
    }
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    /* Read render scale from environment if set */
    const char *rs = recomp_env(RENV_RENDER_SCALE);
    if (rs && *rs) {
        int v = atoi(rs);
        if (v >= 1 && v <= 4) s_render_scale = v;
    }

    s_gl_ready = 1;
    ps4_log("[PS4-GLES2] Shaders & buffers ready (vs=%u fs=%u pres=%u scale=%d)\n",
            s_vs_pass_id, s_fs_default, s_prog_present, s_render_scale);
    return 1;
}

void nv2a_pb_gles2_shutdown(void)
{
    if (!s_gl_ready) return;
    eglMakeCurrent(s_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (s_egl_ctx != EGL_NO_CONTEXT) eglDestroyContext(s_egl_dpy, s_egl_ctx);
    if (s_egl_sfc != EGL_NO_SURFACE) eglDestroySurface(s_egl_dpy, s_egl_sfc);
    if (s_egl_dpy != EGL_NO_DISPLAY) eglTerminate(s_egl_dpy);
    s_egl_ctx = EGL_NO_CONTEXT;
    s_egl_sfc = EGL_NO_SURFACE;
    s_egl_dpy = EGL_NO_DISPLAY;
    s_gl_ready = 0;
}

static int ensure_gl(void)
{
    if (!s_gl_ready)
        return nv2a_pb_gles2_init_context(PS4_DISPLAY_W, PS4_DISPLAY_H);
    return 1;
}

/* ============================================================================
 * Render Target Management
 * ============================================================================ */

static GlRenderTarget *get_or_create_rt(uint32_t offset, uint32_t gw, uint32_t gh)
{
    if (gw < 16) gw = 640;
    if (gh < 16) gh = 480;

    uint32_t hw = gw * (uint32_t)s_render_scale;
    uint32_t hh = gh * (uint32_t)s_render_scale;
    if (hw > 1920) hw = 1920;
    if (hh > 1080) hh = 1080;

    int free_slot = -1;
    for (int i = 0; i < MAX_RT_CACHE; i++) {
        if (s_rts[i].used) {
            if (s_rts[i].offset == offset) {
                /* Reuse the same FBO for this guest surface offset even when
                 * the title narrows clip_w/clip_h (e.g. 640x480 -> 640x464);
                 * only reallocate if the surface actually grew. */
                if (gw <= s_rts[i].gw && gh <= s_rts[i].gh)
                    return &s_rts[i];
                glDeleteFramebuffers(1, &s_rts[i].fbo);
                glDeleteTextures(1, &s_rts[i].color_tex);
                glDeleteRenderbuffers(1, &s_rts[i].depth_rb);
                free_slot = i;
                break;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }

    if (free_slot < 0) {
        free_slot = 0;
        glDeleteFramebuffers(1, &s_rts[0].fbo);
        glDeleteTextures(1, &s_rts[0].color_tex);
        glDeleteRenderbuffers(1, &s_rts[0].depth_rb);
    }

    GlRenderTarget *rt = &s_rts[free_slot];
    memset(rt, 0, sizeof(*rt));
    rt->offset = offset;
    rt->gw = gw;
    rt->gh = gh;
    rt->hw = hw;
    rt->hh = hh;
    rt->used = 1;

    glGenTextures(1, &rt->color_tex);
    glBindTexture(GL_TEXTURE_2D, rt->color_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)hw, (GLsizei)hh, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &rt->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, rt->color_tex, 0);

    glGenRenderbuffers(1, &rt->depth_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rt->depth_rb);
    GLenum dfmt = GL_DEPTH24_STENCIL8_OES;
    glRenderbufferStorage(GL_RENDERBUFFER, dfmt, (GLsizei)hw, (GLsizei)hh);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                              GL_RENDERBUFFER, rt->depth_rb);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                              GL_RENDERBUFFER, rt->depth_rb);
    GLenum fbo_st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fbo_st != GL_FRAMEBUFFER_COMPLETE) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
        dfmt = GL_DEPTH_COMPONENT16;
        glRenderbufferStorage(GL_RENDERBUFFER, dfmt, (GLsizei)hw, (GLsizei)hh);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                  GL_RENDERBUFFER, rt->depth_rb);
        fbo_st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    }
    if (fbo_st != GL_FRAMEBUFFER_COMPLETE) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
        dfmt = 0;
        fbo_st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    }
    static int s_fbo_logged = 0;
    if (++s_fbo_logged <= 3) {
        ps4_log("[PS4-GLES2] FBO #%d %ux%u (guest %ux%u) status=0x%X dfmt=0x%X err=0x%X\n",
                s_fbo_logged, hw, hh, gw, gh, (unsigned)fbo_st, (unsigned)dfmt, (unsigned)glGetError());
    }
    return rt;
}

static GlRenderTarget *bind_current_rt(void)
{
    const struct nv2a_pb_gpu *gpu = nv2a_pb_gpu_state();
    uint32_t gw = gpu->clip_x + gpu->clip_w;
    uint32_t gh = gpu->clip_y + gpu->clip_h;
    if (gw < 16 || gh < 16) { gw = 640; gh = 480; }
    GlRenderTarget *rt = get_or_create_rt(gpu->color_offset, gw, gh);
    s_cur_rt = rt;
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    glViewport(0, 0, (GLsizei)rt->hw, (GLsizei)rt->hh);
    return rt;
}

/* ============================================================================
 * Texture Upload & Cache
 * ============================================================================ */

static GLenum nv2a_wrap_to_gl(uint32_t addr)
{
    switch (addr & 0xF) {
    case 1: return GL_REPEAT;
    case 2: return GL_MIRRORED_REPEAT;
    default: return GL_CLAMP_TO_EDGE;
    }
}

static void argb_to_rgba_inplace(uint32_t *px, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        uint32_t c = px[i];
        /* A8R8G8B8 little-endian (B,G,R,A) -> GL_RGBA (R,G,B,A) */
        px[i] = (c & 0xFF00FF00u) | ((c & 0x00FF0000u) >> 16) | ((c & 0x000000FFu) << 16);
    }
}

static GLuint bind_stage_texture(const struct nv2a_stage *st, const uint8_t *mem)
{
    if (!st->valid || !st->on || st->width == 0 || st->height == 0)
        return st->cube ? s_white_cube : s_white_tex;

    uint32_t extent = nv2a_tex_extent(st->color, st->width, st->height, st->pitch, 1);
    if (extent == 0 || st->offset == 0)
        return st->cube ? s_white_cube : s_white_tex;

    uint64_t hash = fnv1a_64_sampled(mem + st->offset, extent);
    int slot = -1, oldest = 0;
    uint32_t oldest_flip = 0xFFFFFFFFu;

    for (int i = 0; i < MAX_TEX_CACHE; i++) {
        GlTexEntry *e = &s_tex_cache[i];
        if (e->used) {
            if (e->offset == st->offset && e->fmt == st->color &&
                e->w == st->width && e->h == st->height && e->cube == st->cube) {
                e->last_flip = s_flip_gen;
                if (e->hash == hash)
                    return e->gl_tex;
                slot = i;
                break;
            }
            if (e->last_flip < oldest_flip) {
                oldest_flip = e->last_flip;
                oldest = i;
            }
        } else if (slot < 0) {
            slot = i;
        }
    }

    if (slot < 0) slot = oldest;
    GlTexEntry *e = &s_tex_cache[slot];
    if (!e->gl_tex) glGenTextures(1, &e->gl_tex);

    size_t texels = (size_t)st->width * (size_t)st->height;
    if (texels > s_tex_decode_cap) {
        uint32_t *nb = (uint32_t *)realloc(s_tex_decode_buf, texels * sizeof(uint32_t));
        if (!nb) return st->cube ? s_white_cube : s_white_tex;
        s_tex_decode_buf = nb;
        s_tex_decode_cap = texels;
    }

    const uint32_t *pal = st->palette ? (const uint32_t *)(mem + st->palette) : NULL;
    GLenum target = st->cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    glBindTexture(target, e->gl_tex);

    if (st->cube) {
        uint32_t fstride = nv2a_tex_face_stride(st->color, st->width, st->height,
                                                st->pitch, st->fmt_levels);
        for (int f = 0; f < 6; f++) {
            nv2a_tex_decode(mem + st->offset + (uint32_t)f * fstride, st->color,
                            st->width, st->height, st->pitch, 1, pal, st->pal_len,
                            s_tex_decode_buf);
            argb_to_rgba_inplace(s_tex_decode_buf, texels);
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA,
                         (GLsizei)st->width, (GLsizei)st->height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, s_tex_decode_buf);
        }
    } else {
        nv2a_tex_decode(mem + st->offset, st->color, st->width, st->height,
                        st->pitch, 1, pal, st->pal_len, s_tex_decode_buf);
        /* Apply PlayStation button prompt / mod texture replacements */
        nv2a_texrep_apply(mem + st->offset, st->color, st->width, st->height,
                          st->pitch, 1, s_tex_decode_buf);
        argb_to_rgba_inplace(s_tex_decode_buf, texels);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                     (GLsizei)st->width, (GLsizei)st->height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, s_tex_decode_buf);
    }

    GLenum minf = nv2a_tex_filter_linear(st->filter, 0) ? GL_LINEAR : GL_NEAREST;
    GLenum magf = nv2a_tex_filter_linear(st->filter, 1) ? GL_LINEAR : GL_NEAREST;
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, minf);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, magf);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, nv2a_wrap_to_gl(st->addr_u));
    glTexParameteri(target, GL_TEXTURE_WRAP_T, nv2a_wrap_to_gl(st->addr_v));

    e->offset = st->offset;
    e->fmt = st->color;
    e->w = st->width;
    e->h = st->height;
    e->pitch = st->pitch;
    e->levels = 1;
    e->cube = st->cube;
    e->hash = hash;
    e->last_flip = s_flip_gen;
    e->used = 1;
    return e->gl_tex;
}

/* ============================================================================
 * Shader Program Cache
 * ============================================================================ */

static GlProgEntry *get_or_create_program(const struct nv2a_pb_vsh *vsh,
                                          const NV2ACombinerState *rc,
                                          int is_prog)
{
    uint32_t vlen = 0;
    uint32_t vhash = is_prog ? nv2a_vsh_program_hash(vsh, &vlen) : 0x50415353u;
    uint32_t rhash = vsh->rc_set ? fnv1a_32(rc, sizeof(*rc)) : 0x44454641u;

    int free_slot = -1;
    for (int i = 0; i < MAX_PROG_CACHE; i++) {
        GlProgEntry *p = &s_prog_cache[i];
        if (p->used) {
            if (p->vsh_hash == vhash && p->rc_hash == rhash && p->is_prog == is_prog)
                return p;
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }

    if (free_slot < 0) {
        free_slot = 0;
        if (s_prog_cache[0].prog) glDeleteProgram(s_prog_cache[0].prog);
    }

    GlProgEntry *p = &s_prog_cache[free_slot];
    memset(p, 0, sizeof(*p));

    static char vs_src[48 * 1024];
    static char fs_src[48 * 1024];

    GLuint vs = 0;
    int owns_vs = 0;
    uint16_t inputs_read = (1u << 0) | (1u << 3) | (1u << 4) |
                           (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12);

    if (is_prog && vlen > 0) {
        NV2AVshProgram parsed;
        d3d8_vsh_parse(&vsh->prog[vsh->start][0], (int)vlen, &parsed);
        inputs_read = parsed.inputs_read;
        if (d3d8_vsh_emit_gles2(&parsed, vs_src, sizeof(vs_src)) > 0) {
            vs = compile_shader(GL_VERTEX_SHADER, vs_src);
            owns_vs = 1;
        }
    }
    if (!vs) {
        vs = s_vs_pass_id;
        owns_vs = 0;
    }

    GLuint fs = 0;
    int owns_fs = 0;
    if (vsh->rc_set && d3d8_combiners_emit_gles2(rc, fs_src, sizeof(fs_src)) > 0) {
        fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
        owns_fs = 1;
    }
    if (!fs) {
        fs = s_fs_default;
        owns_fs = 0;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    for (int a = 0; a < NV_VERTEX_ATTRS; a++) {
        char aname[8];
        snprintf(aname, sizeof(aname), "a%d", a);
        glBindAttribLocation(prog, (GLuint)a, aname);
    }
    glLinkProgram(prog);

    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512];
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        ps4_log("[PS4-GLES2] Program link error: %s\n", log);
        glDeleteProgram(prog);
        prog = 0;
    }
    if (owns_vs) glDeleteShader(vs);
    if (owns_fs) glDeleteShader(fs);

    p->vsh_hash = vhash;
    p->rc_hash = rhash;
    p->is_prog = is_prog;
    p->prog = prog;
    p->inputs_read = inputs_read;
    p->used = 1;

    if (prog) {
        p->u_c         = glGetUniformLocation(prog, "u_c");
        p->u_vp_scale  = glGetUniformLocation(prog, "u_vp_scale");
        p->u_vp_off    = glGetUniformLocation(prog, "u_vp_off");
        p->u_inv_fb    = glGetUniformLocation(prog, "u_inv_fb");
        p->u_fog_param = glGetUniformLocation(prog, "u_fog_param");
        p->u_fog_mode  = glGetUniformLocation(prog, "u_fog_mode");
        p->u_fog_gen   = glGetUniformLocation(prog, "u_fog_gen");
        for (int t = 0; t < 4; t++) {
            char un[16];
            snprintf(un, sizeof(un), "u_tex%d", t);
            p->u_tex[t] = glGetUniformLocation(prog, un);
            snprintf(un, sizeof(un), "u_cube%d", t);
            p->u_cube[t] = glGetUniformLocation(prog, un);
        }
        p->u_rc_c0     = glGetUniformLocation(prog, "u_rc_c0");
        p->u_rc_c1     = glGetUniformLocation(prog, "u_rc_c1");
        p->u_rc_sf0    = glGetUniformLocation(prog, "u_rc_sf0");
        p->u_rc_sf1    = glGetUniformLocation(prog, "u_rc_sf1");
        p->u_fog_color = glGetUniformLocation(prog, "u_fog_color");
        p->u_atest     = glGetUniformLocation(prog, "u_atest");
    }

    return p;
}

/* ============================================================================
 * GL State Helpers
 * ============================================================================ */

static GLenum nv2a_cmp_to_gl(uint32_t f)
{
    switch (f & 7u) {
    case 0: return GL_NEVER;
    case 1: return GL_LESS;
    case 2: return GL_EQUAL;
    case 3: return GL_LEQUAL;
    case 4: return GL_GREATER;
    case 5: return GL_NOTEQUAL;
    case 6: return GL_GEQUAL;
    default: return GL_ALWAYS;
    }
}

static GLenum nv2a_blend_factor_to_gl(uint32_t f)
{
    switch (f) {
    case 0x0000: return GL_ZERO;
    case 0x0001: return GL_ONE;
    case 0x0300: return GL_SRC_COLOR;
    case 0x0301: return GL_ONE_MINUS_SRC_COLOR;
    case 0x0302: return GL_SRC_ALPHA;
    case 0x0303: return GL_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return GL_DST_ALPHA;
    case 0x0305: return GL_ONE_MINUS_DST_ALPHA;
    case 0x0306: return GL_DST_COLOR;
    case 0x0307: return GL_ONE_MINUS_DST_COLOR;
    case 0x0308: return GL_SRC_ALPHA_SATURATE;
    case 0x8001: return GL_CONSTANT_COLOR;
    case 0x8002: return GL_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return GL_CONSTANT_ALPHA;
    case 0x8004: return GL_ONE_MINUS_CONSTANT_ALPHA;
    default:     return GL_ONE;
    }
}

static GLenum nv2a_blend_eq_to_gl(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return GL_FUNC_SUBTRACT;
    case 0x800B: return GL_FUNC_REVERSE_SUBTRACT;
    default:     return GL_FUNC_ADD;
    }
}

static GLenum nv2a_stencil_op_to_gl(uint32_t op)
{
    switch (op) {
    case 0x0000: return GL_ZERO;
    case 0x1E01: return GL_REPLACE;
    case 0x1E02: return GL_INCR;
    case 0x1E03: return GL_DECR;
    case 0x150A: return GL_INVERT;
    case 0x8507: return GL_INCR_WRAP;
    case 0x8508: return GL_DECR_WRAP;
    default:     return GL_KEEP;
    }
}

/* ============================================================================
 * Backend Hooks
 * ============================================================================ */

static void gles2_on_clear(uint32_t param)
{
    if (!(param & 0xF0u) || !ensure_gl()) return;
    const struct nv2a_pb_gpu *gpu = nv2a_pb_gpu_state();
    bind_current_rt();

    float col[4];
    argb_to_vec4(gpu->clear_color, col);
    glColorMask((param & 0x10u) != 0, (param & 0x20u) != 0,
                (param & 0x40u) != 0, (param & 0x80u) != 0);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(col[0], col[1], col[2], col[3]);
    glClear(GL_COLOR_BUFFER_BIT);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

static void gles2_on_zclear(uint32_t param)
{
    if (!(param & 0x03u) || !ensure_gl()) return;
    const struct nv2a_pb_vsh *vsh = nv2a_pb_vsh_state();
    bind_current_rt();

    GLbitfield mask = 0;
    if (param & 0x01u) {
        glDepthMask(GL_TRUE);
        float z = (float)(vsh->zclear >> 8) / 16777215.0f;
        glClearDepthf(z);
        mask |= GL_DEPTH_BUFFER_BIT;
    }
    if ((param & 0x02u) && s_have_depth24_stencil8) {
        glStencilMask(0xFF);
        glClearStencil((GLint)(vsh->zclear & 0xFFu));
        mask |= GL_STENCIL_BUFFER_BIT;
    }
    if (mask) {
        glDisable(GL_SCISSOR_TEST);
        glClear(mask);
    }
}

static void gles2_on_draw(const struct nv2a_pb_draw *draw)
{
    if (!draw || !draw->idx || draw->idx_count == 0 || !ensure_gl()) return;

    const struct nv2a_pb_gpu *gpu = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *vsh = nv2a_pb_vsh_state();
    const uint8_t *mem = (const uint8_t *)(uintptr_t)xbox_GetMemoryOffset();

    GlRenderTarget *rt = bind_current_rt();

    /* Decode all 4 texture stages */
    struct nv2a_stage stages[4];
    const uint32_t *tregs = nv2a_pb_tex_regs();
    const uint8_t  *tset  = nv2a_pb_tex_regs_set();
    uint32_t smodes = 0;
    for (int t = 0; t < 4; t++) {
        nv2a_stage_decode(t, tregs + t * 16, tset + t * 16,
                          vsh->shader_set, vsh->shader_prog,
                          nv2a_pb_dma_resolve, NV2A_STAGE_P8_PALETTE,
                          &stages[t]);
        smodes |= ((uint32_t)(stages[t].mode & 0x1F) << (t * 5));
    }

    NV2ACombinerState rc;
    memset(&rc, 0, sizeof(rc));
    if (vsh->rc_set) {
        d3d8_combiners_from_regs(vsh->rc_cicw, vsh->rc_aicw,
                                 vsh->rc_cocw, vsh->rc_aocw,
                                 vsh->rc_ctl, vsh->rc_fcw0, vsh->rc_fcw1,
                                 smodes, &rc);
        rc.fog_input = vsh->fog_enable ? 1 : 0;
        rc.alpha_kill = (uint8_t)nv2a_alpha_kill_mask(stages, gpu->flips);
    }

    GlProgEntry *pe = get_or_create_program(vsh, &rc, draw->program);
    if (!pe || !pe->prog) return;
    glUseProgram(pe->prog);

    /* Find min/max vertex index and expand primitive topology */
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (uint32_t i = 0; i < draw->idx_count; i++) {
        if (draw->idx[i] < lo) lo = draw->idx[i];
        if (draw->idx[i] > hi) hi = draw->idx[i];
    }
    if (lo > hi) return;
    uint32_t vcount = hi - lo + 1u;

    size_t need_idx = (size_t)draw->idx_count * 3u;
    if (need_idx > s_idx_cap) {
        uint32_t *i32 = (uint32_t *)realloc(s_idx32_scratch, need_idx * sizeof(uint32_t));
        uint16_t *i16 = (uint16_t *)realloc(s_idx16_scratch, need_idx * sizeof(uint16_t));
        if (!i32 || !i16) return;
        s_idx32_scratch = i32;
        s_idx16_scratch = i16;
        s_idx_cap = need_idx;
    }

    enum nv2a_topology topo = NV2A_TOPO_NONE;
    uint32_t icount = nv2a_prim_to_list(draw->prim, draw->idx, draw->idx_count,
                                        lo, s_idx32_scratch, &topo);
    if (icount == 0 || topo == NV2A_TOPO_NONE) return;

    /* Gather active vertex attribute slots */
    int slots[NV_VERTEX_ATTRS];
    int nf4 = 0;
    for (int a = 0; a < NV_VERTEX_ATTRS; a++) {
        if (pe->inputs_read & (1u << a))
            slots[nf4++] = a;
    }
    if (nf4 == 0) return;

    size_t need_floats = (size_t)vcount * (size_t)nf4 * 4u;
    if (need_floats > s_vtx_cap_floats) {
        float *vb = (float *)realloc(s_vtx_scratch, need_floats * sizeof(float));
        if (!vb) return;
        s_vtx_scratch = vb;
        s_vtx_cap_floats = need_floats;
    }

    nv2a_vtx_gather(draw, slots, nf4, lo, vcount, vsh->inl, mem, s_vtx_scratch);

    /* Upload VBO */
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(need_floats * sizeof(float)),
                 s_vtx_scratch, GL_STREAM_DRAW);

    GLsizei stride = (GLsizei)(nf4 * 4 * sizeof(float));
    for (int a = 0; a < NV_VERTEX_ATTRS; a++)
        glDisableVertexAttribArray((GLuint)a);
    for (int k = 0; k < nf4; k++) {
        GLuint loc = (GLuint)slots[k];
        glEnableVertexAttribArray(loc);
        glVertexAttribPointer(loc, 4, GL_FLOAT, GL_FALSE, stride,
                              (const void *)(uintptr_t)(k * 4 * sizeof(float)));
    }

    /* Upload IBO */
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
    GLenum idx_type;
    if (s_have_uint_idx && vcount > 65535u) {
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(icount * sizeof(uint32_t)),
                     s_idx32_scratch, GL_STREAM_DRAW);
        idx_type = GL_UNSIGNED_INT;
    } else {
        for (uint32_t i = 0; i < icount; i++)
            s_idx16_scratch[i] = (uint16_t)s_idx32_scratch[i];
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(icount * sizeof(uint16_t)),
                     s_idx16_scratch, GL_STREAM_DRAW);
        idx_type = GL_UNSIGNED_SHORT;
    }

    /* Upload uniforms */
    if (pe->u_c >= 0)
        glUniform4fv(pe->u_c, NV2A_VSH_CONSTANTS, &vsh->c[0][0]);
    if (pe->u_vp_scale >= 0)
        glUniform4fv(pe->u_vp_scale, 1, vsh->vp_scale);
    if (pe->u_vp_off >= 0)
        glUniform4fv(pe->u_vp_off, 1, vsh->vp_off);
    if (pe->u_inv_fb >= 0)
        glUniform2f(pe->u_inv_fb, 1.0f / (float)rt->gw, 1.0f / (float)rt->gh);
    if (pe->u_fog_param >= 0)
        glUniform4f(pe->u_fog_param, vsh->fog_param[0], vsh->fog_param[1],
                    vsh->fog_param[2], 0.0f);
    if (pe->u_fog_mode >= 0)
        glUniform1f(pe->u_fog_mode, vsh->fog_enable ? 1.0f : 0.0f);
    if (pe->u_fog_gen >= 0)
        glUniform1f(pe->u_fog_gen, (float)vsh->fog_gen);

    if (pe->u_rc_c0 >= 0) {
        float c0[8][4];
        for (int s = 0; s < 8; s++) argb_to_vec4(vsh->rc_f0[s], c0[s]);
        glUniform4fv(pe->u_rc_c0, 8, &c0[0][0]);
    }
    if (pe->u_rc_c1 >= 0) {
        float c1[8][4];
        for (int s = 0; s < 8; s++) argb_to_vec4(vsh->rc_f1[s], c1[s]);
        glUniform4fv(pe->u_rc_c1, 8, &c1[0][0]);
    }
    if (pe->u_rc_sf0 >= 0) {
        float sf0[4]; argb_to_vec4(vsh->rc_sf[0], sf0);
        glUniform4fv(pe->u_rc_sf0, 1, sf0);
    }
    if (pe->u_rc_sf1 >= 0) {
        float sf1[4]; argb_to_vec4(vsh->rc_sf[1], sf1);
        glUniform4fv(pe->u_rc_sf1, 1, sf1);
    }
    if (pe->u_fog_color >= 0) {
        float fc[4]; argb_to_vec4(vsh->fog_color, fc);
        glUniform4fv(pe->u_fog_color, 1, fc);
    }
    if (pe->u_atest >= 0) {
        glUniform4f(pe->u_atest, vsh->atest_enable ? 1.0f : 0.0f,
                    (float)(vsh->atest_func & 7u),
                    (float)(vsh->atest_ref & 0xFFu) / 255.0f, 0.0f);
    }

    /* Bind textures (units 0..3 for 2D, units 4..7 for cubemaps) */
    for (int t = 0; t < 4; t++) {
        GLuint tid = bind_stage_texture(&stages[t], mem);
        if (stages[t].cube) {
            glActiveTexture(GL_TEXTURE4 + t);
            glBindTexture(GL_TEXTURE_CUBE_MAP, tid);
            if (pe->u_cube[t] >= 0) glUniform1i(pe->u_cube[t], 4 + t);
            glActiveTexture(GL_TEXTURE0 + t);
            glBindTexture(GL_TEXTURE_2D, s_white_tex);
            if (pe->u_tex[t] >= 0) glUniform1i(pe->u_tex[t], t);
        } else {
            glActiveTexture(GL_TEXTURE0 + t);
            glBindTexture(GL_TEXTURE_2D, tid);
            if (pe->u_tex[t] >= 0) glUniform1i(pe->u_tex[t], t);
            glActiveTexture(GL_TEXTURE4 + t);
            glBindTexture(GL_TEXTURE_CUBE_MAP, s_white_cube);
            if (pe->u_cube[t] >= 0) glUniform1i(pe->u_cube[t], 4 + t);
        }
    }

    /* Blend state */
    if (gpu->blend_enable) {
        glEnable(GL_BLEND);
        glBlendFunc(nv2a_blend_factor_to_gl(gpu->blend_sfactor),
                    nv2a_blend_factor_to_gl(gpu->blend_dfactor));
        glBlendEquation(nv2a_blend_eq_to_gl(gpu->blend_equation));
        float bc[4]; argb_to_vec4(gpu->blend_color, bc);
        glBlendColor(bc[0], bc[1], bc[2], bc[3]);
    } else {
        glDisable(GL_BLEND);
    }

    /* Color write mask (gpu->color_keep has inverted ARGB bits) */
    glColorMask((gpu->color_keep & 0x00FF0000u) == 0,
                (gpu->color_keep & 0x0000FF00u) == 0,
                (gpu->color_keep & 0x000000FFu) == 0,
                (gpu->color_keep & 0xFF000000u) == 0);

    /* Depth state */
    if (vsh->depth_enable) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(nv2a_cmp_to_gl(vsh->depth_func));
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    glDepthMask(vsh->depth_mask ? GL_TRUE : GL_FALSE);

    /* Stencil state */
    if (vsh->stencil_enable && s_have_depth24_stencil8) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(nv2a_cmp_to_gl(vsh->stencil_func),
                      (GLint)(vsh->stencil_ref & 0xFFu),
                      vsh->stencil_rmask & 0xFFu);
        glStencilMask(vsh->stencil_wmask & 0xFFu);
        glStencilOp(nv2a_stencil_op_to_gl(vsh->stencil_op[0]),
                    nv2a_stencil_op_to_gl(vsh->stencil_op[1]),
                    nv2a_stencil_op_to_gl(vsh->stencil_op[2]));
    } else {
        glDisable(GL_STENCIL_TEST);
    }

    /* Cull & polygon offset.
     * NV2A front_face (0x0900=CW, 0x0901=CCW) is in Y-down screen space;
     * GLES2 NDC is Y-up, which flips triangle winding (CW <-> CCW). */
    if (vsh->cull_enable) {
        glEnable(GL_CULL_FACE);
        glCullFace(vsh->cull_face == 0x0404 ? GL_FRONT :
                   vsh->cull_face == 0x0408 ? GL_FRONT_AND_BACK : GL_BACK);
        glFrontFace(vsh->front_face == 0x0900 ? GL_CCW : GL_CW);
    } else {
        glDisable(GL_CULL_FACE);
    }

    if (vsh->poly_offset) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(vsh->poly_factor, vsh->poly_bias);
    } else {
        glDisable(GL_POLYGON_OFFSET_FILL);
    }

    /* Draw */
    GLenum mode = (topo == NV2A_TOPO_POINTS) ? GL_POINTS :
                  (topo == NV2A_TOPO_LINES)  ? GL_LINES  : GL_TRIANGLES;
    glDrawElements(mode, (GLsizei)icount, idx_type, (const void *)0);
    if (rt) rt->has_gpu_draws = 1;
}

static void gles2_on_flip(uint32_t surface, uint32_t pitch)
{
    if (!ensure_gl()) {
        /* Automatic fallback to native libSceVideoOut if Piglet init failed */
        extern void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch);
        xbox_FramebufferWindowPresent(nv2a_pb_dma_resolve(surface), pitch);
        return;
    }
    s_flip_gen++;

    /* Find the render target matching the presented surface */
    GlRenderTarget *rt = s_cur_rt;
    for (int i = 0; i < MAX_RT_CACHE; i++) {
        if (s_rts[i].used && s_rts[i].offset == surface) {
            rt = &s_rts[i];
            break;
        }
    }

    /* If the CPU wrote directly to this surface (e.g. XMV intro videos) and no
     * GPU render target was drawn for it, upload guest RAM to a streaming GL texture */
    static GLuint s_cpu_tex = 0;
    static uint32_t *s_cpu_rgba = NULL;
    static uint32_t s_cpu_w = 0, s_cpu_h = 0;
    GLuint present_tex = (rt && rt->color_tex) ? rt->color_tex : 0;
    uint32_t present_w = rt ? rt->gw : 640u;
    uint32_t present_h = rt ? rt->gh : 480u;
    int flip_v = 0;

    if (!present_tex && surface && pitch) {
        uint32_t va = nv2a_pb_dma_resolve(surface);
        const struct nv2a_pb_present *pres = nv2a_pb_present_state();
        uint32_t sw = (pres && pres->w >= 64 && pres->w <= 1920) ? pres->w : 640u;
        uint32_t sh = (pres && pres->h >= 64 && pres->h <= 1080) ? pres->h : 480u;
        if (!s_cpu_tex) {
            glGenTextures(1, &s_cpu_tex);
            glBindTexture(GL_TEXTURE_2D, s_cpu_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        if (sw != s_cpu_w || sh != s_cpu_h) {
            free(s_cpu_rgba);
            s_cpu_rgba = (uint32_t *)malloc((size_t)sw * (size_t)sh * 4u);
            s_cpu_w = sw;
            s_cpu_h = sh;
        }
        if (s_cpu_rgba) {
            const uint8_t *src_base = (const uint8_t *)(uintptr_t)xbox_GetMemoryOffset() + va;
            for (uint32_t y = 0; y < sh; y++) {
                const uint32_t *sr = (const uint32_t *)(src_base + (size_t)y * pitch);
                uint32_t *dr = s_cpu_rgba + (size_t)y * sw;
                for (uint32_t x = 0; x < sw; x++) {
                    uint32_t c = sr[x]; /* Xbox X8R8G8B8 -> GL RGBA8 */
                    dr[x] = 0xFF000000u | (c & 0x0000FF00u) | ((c & 0x00FF0000u) >> 16) | ((c & 0x000000FFu) << 16);
                }
            }
            glBindTexture(GL_TEXTURE_2D, s_cpu_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)sw, (GLsizei)sh, 0, GL_RGBA, GL_UNSIGNED_BYTE, s_cpu_rgba);
            present_tex = s_cpu_tex;
            present_w = sw;
            present_h = sh;
            flip_v = 1;
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, s_win_w, s_win_h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (present_tex && s_prog_present) {
        float v0 = flip_v ? 1.0f : 0.0f;
        float v1 = flip_v ? 0.0f : 1.0f;

        const float quad[16] = {
            -1.0f, -1.0f, 0.0f, v0,
             1.0f, -1.0f, 1.0f, v0,
            -1.0f,  1.0f, 0.0f, v1,
             1.0f,  1.0f, 1.0f, v1,
        };

        glUseProgram(s_prog_present);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, present_tex);
        if (s_present_u_tex >= 0) glUniform1i(s_present_u_tex, 0);

        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ARRAY_BUFFER, s_present_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STREAM_DRAW);
        for (int a = 2; a < NV_VERTEX_ATTRS; a++)
            glDisableVertexAttribArray((GLuint)a);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)(2 * sizeof(float)));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    eglSwapBuffers(s_egl_dpy, s_egl_sfc);
    if (s_flip_gen <= 3 || s_flip_gen == 30) {
        uint32_t px = 0;
        if (rt && rt->fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
            glReadPixels((GLint)(rt->hw / 2), (GLint)(rt->hh / 2), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        ps4_log("[PS4-GLES2] GPU flip #%u (rt=%p tex=%u %ux%u center=0x%08X err=0x%X)\n",
                s_flip_gen, (void *)rt, present_tex, present_w, present_h, px, (unsigned)glGetError());
    }
}

static void gles2_sync_guest(uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h)
{
    if (!s_gl_ready || !s_cur_rt) return;
    uint32_t va = nv2a_pb_dma_resolve(offset);
    uint8_t *dst = (uint8_t *)(uintptr_t)xbox_GetMemoryOffset() + va;
    uint32_t *tmp = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!tmp) return;

    glBindFramebuffer(GL_FRAMEBUFFER, s_cur_rt->fbo);
    glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *row_dst = (uint32_t *)(dst + (size_t)y * pitch);
        const uint32_t *row_src = tmp + (size_t)(h - 1u - y) * w;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t c = row_src[x];
            row_dst[x] = (c & 0xFF00FF00u) | ((c & 0x00FF0000u) >> 16) | ((c & 0x000000FFu) << 16);
        }
    }
    free(tmp);
}

static void gles2_on_flip_ready(void)
{
    if (s_gl_ready)
        glFlush();
}

static const struct nv2a_pb_backend s_gles2_backend = {
    .on_clear      = gles2_on_clear,
    .on_zclear     = gles2_on_zclear,
    .on_draw       = gles2_on_draw,
    .on_flip       = gles2_on_flip,
    .on_zpass      = NULL,
    .on_zpass_clear= NULL,
    .on_report     = NULL,
    .on_poll       = NULL,
    .writes_back   = 0,
    .sync_guest    = gles2_sync_guest,
    .on_flip_ready = gles2_on_flip_ready,
};

void nv2a_pb_gles2_register_from_env(void)
{
    const char *b = recomp_env(RENV_PB_BACKEND);
    if (b && *b && strcmp(b, "gles2") != 0 && strcmp(b, "piglet") != 0 && strcmp(b, "auto") != 0)
        return;
    if (!ps4_host_piglet_ready() || !ps4_host_shacc_ready()) {
        fprintf(stderr, "  [GPU] Piglet/ShaccVSH not both available (piglet=%d shacc=%d); "
                "using NV2A rasteriser + native PS4 libSceVideoOut 1080p\n",
                ps4_host_piglet_ready(), ps4_host_shacc_ready());
        return;
    }
    nv2a_pb_set_backend(&s_gles2_backend);
    ps4_log("[PS4-GLES2] Hardware GPU backend registered (Piglet + ShaccVSH, 1080p)\n");
    fprintf(stderr, "  [GPU] PS4 Piglet GLES2 backend registered (default 1080p)\n");
}

#endif /* __ORBIS__ || PS4 */
