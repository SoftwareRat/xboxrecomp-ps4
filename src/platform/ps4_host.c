/*
 * ps4_host.c - PlayStation 4 (OpenOrbis / Orbis OS) host bootstrap and paths.
 */
#if defined(__ORBIS__) || defined(PS4)

#include "ps4_host.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <orbis/libkernel.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/Net.h>

#define PS4_APP_DIR  "/app0"
#define PS4_DATA_DIR "/data/takedawn"

static int     s_inited       = 0;
static int     s_piglet_ready = 0;
static int     s_shacc_ready  = 0;
static int32_t s_piglet_mod   = -1;
static int32_t s_shacc_mod    = -1;
static int32_t s_initial_user = -1;

static void ps4_mkdir_p(const char *path)
{
    char tmp[512];
    size_t n = strlen(path);
    if (!n || n >= sizeof(tmp))
        return;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0777);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0777);
}

static int s_log_fd = -1;

void ps4_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    if (s_log_fd >= 0) {
        (void)write(s_log_fd, buf, (size_t)n);
        (void)fsync(s_log_fd);
    }
    (void)write(2, buf, (size_t)n);
}

int ps4_host_load_piglet(void)
{
    if (s_piglet_ready)
        return 1;

    const char *rand_word = sceKernelGetFsSandboxRandomWord();
    char prefix[256];
    if (rand_word && rand_word[0]) {
        snprintf(prefix, sizeof(prefix), "/%s/common/lib/", rand_word);
    } else {
        snprintf(prefix, sizeof(prefix), "/system/common/lib/");
    }

    char path[384];
    int mstart_ret = 0;

    /* 1. Load ShaccVSH FIRST so Piglet's runtime GLSL ES -> GCN compiler is
     *    already resident when Piglet initializes. Check user's VSH path first! */
    static const char *const k_shacc_paths[] = {
        "/data/self/system/common/lib/libSceShaccVSH.sprx",
        "/data/takedawn/libSceShaccVSH.sprx",
        "/app0/sce_module/libSceShaccVSH.sprx",
        NULL
    };
    s_shacc_mod = -1;
    for (int i = 0; k_shacc_paths[i] && s_shacc_mod < 0; i++) {
        ps4_log("[PS4] Trying %s...\n", k_shacc_paths[i]);
        s_shacc_mod = sceKernelLoadStartModule(k_shacc_paths[i], 0, NULL, 0, NULL, &mstart_ret);
    }
    if (s_shacc_mod < 0) {
        snprintf(path, sizeof(path), "%slibSceShaccVSH.sprx", prefix);
        ps4_log("[PS4] Trying %s...\n", path);
        s_shacc_mod = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, &mstart_ret);
    }
    if (s_shacc_mod >= 0) {
        s_shacc_ready = 1;
        ps4_log("[PS4] Loaded libSceShaccVSH.sprx (id=%d, ret=%d)\n",
                s_shacc_mod, mstart_ret);
    } else {
        ps4_log("[PS4] ShaccVSH not loaded (0x%08X)\n", (unsigned)s_shacc_mod);
    }

    /* 2. Load Piglet (OpenGL ES 2.0 + EGL driver) */
    static const char *const k_piglet_paths[] = {
        "/data/self/system/common/lib/libScePigletv2VSH.sprx",
        "/data/takedawn/libScePigletv2VSH.sprx",
        "/app0/sce_module/libScePigletv2VSH.sprx",
        NULL
    };
    s_piglet_mod = -1;
    for (int i = 0; k_piglet_paths[i] && s_piglet_mod < 0; i++) {
        ps4_log("[PS4] Trying %s...\n", k_piglet_paths[i]);
        s_piglet_mod = sceKernelLoadStartModule(k_piglet_paths[i], 0, NULL, 0, NULL, &mstart_ret);
    }
    if (s_piglet_mod < 0) {
        snprintf(path, sizeof(path), "%slibScePigletv2VSH.sprx", prefix);
        ps4_log("[PS4] Trying %s...\n", path);
        s_piglet_mod = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, &mstart_ret);
    }
    if (s_piglet_mod >= 0) {
        s_piglet_ready = 1;
        ps4_log("[PS4] Loaded libScePigletv2VSH.sprx (id=%d, ret=%d)\n",
                s_piglet_mod, mstart_ret);
    } else {
        ps4_log("[PS4] Piglet not loaded (0x%08X)\n", (unsigned)s_piglet_mod);
        return 0;
    }

    return s_piglet_ready;
}

int ps4_host_init(void)
{
    if (s_inited)
        return 1;
    s_inited = 1;

    /* Ensure writable directory tree exists FIRST */
    ps4_mkdir_p(PS4_DATA_DIR);
    ps4_mkdir_p(PS4_DATA_DIR "/saves");
    ps4_mkdir_p(PS4_DATA_DIR "/mods");
    ps4_mkdir_p(PS4_DATA_DIR "/music");
    ps4_mkdir_p(PS4_DATA_DIR "/Burnout 3 Takedown");

    /* Open raw crash-proof log fd (never freopen stderr on OpenOrbis!) */
    s_log_fd = open(PS4_DATA_DIR "/ps4_boot.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    ps4_log("[PS4] ps4_host_init() starting...\n");

    /* On real PS4, internal system modules MUST be loaded before calling their APIs! */
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_PAD);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_VIDEO_OUT);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
    ps4_log("[PS4] Internal sysmodules loaded\n");

    sceSystemServiceHideSplashScreen();
    ps4_log("[PS4] Splash hidden\n");

    int32_t rc_us = sceUserServiceInitialize(NULL);
    if (sceUserServiceGetInitialUser(&s_initial_user) < 0) {
        s_initial_user = 0;
    }
    ps4_log("[PS4] UserService rc=0x%08X user=%d\n", (unsigned)rc_us, s_initial_user);

    int32_t rc_net = sceNetInit();
    ps4_log("[PS4] sceNetInit rc=0x%08X\n", (unsigned)rc_net);

#if !defined(XBOXRECOMP_HAVE_VULKAN)
    ps4_host_load_piglet();
#endif

    chdir(PS4_DATA_DIR);
    ps4_log("[PS4] Host initialized (user=%d, data=%s, vulkan=%d, piglet=%d)\n",
            s_initial_user, PS4_DATA_DIR,
#if defined(XBOXRECOMP_HAVE_VULKAN)
            1,
#else
            0,
#endif
            s_piglet_ready);
    return 1;
}

int ps4_host_piglet_ready(void) { return s_piglet_ready; }
int32_t ps4_host_piglet_module(void) { return s_piglet_mod; }
int ps4_host_shacc_ready(void)  { return s_shacc_ready; }
const char *ps4_host_app_dir(void)  { return PS4_APP_DIR; }
const char *ps4_host_data_dir(void) { return PS4_DATA_DIR; }
int32_t ps4_host_initial_user(void) { return s_initial_user; }

int ps4_host_find_file(const char *rel_path, char *out, unsigned out_size)
{
    static const char *const k_roots[] = {
        PS4_DATA_DIR,
        "/data/takedawn/Burnout 3 Takedown",
        "/mnt/usb0/takedawn",
        "/mnt/usb0",
        "/mnt/usb1/takedawn",
        "/mnt/usb1",
        PS4_APP_DIR,
        PS4_APP_DIR "/assets",
    };
    struct stat st;
    if (!rel_path || !*rel_path || !out || out_size < 4)
        return 0;

    /* Already absolute? */
    if (rel_path[0] == '/') {
        if (stat(rel_path, &st) == 0) {
            snprintf(out, out_size, "%s", rel_path);
            return 1;
        }
        return 0;
    }

    for (size_t i = 0; i < sizeof(k_roots) / sizeof(k_roots[0]); i++) {
        snprintf(out, out_size, "%s/%s", k_roots[i], rel_path);
        if (stat(out, &st) == 0)
            return 1;
    }
    return 0;
}

void ps4_host_exit(int code)
{
    (void)code;
    sceSystemServiceLoadExec("exit", NULL);
    _exit(code);
}

/* Minimal settings persistence when xbox_overlay is not built on PS4 */
#ifndef XBOXRECOMP_HAVE_OVERLAY
typedef struct {
    char key[64];
    char val[256];
} Ps4SettingKV;

static Ps4SettingKV s_ps4_kv[32];
static int          s_ps4_kv_count = 0;

const char *xbox_SettingsPath(void)
{
    return PS4_DATA_DIR "/settings.toml";
}

const char *xbox_SettingsText(const char *key, int *locked)
{
    if (locked) *locked = 0;
    if (!key) return NULL;
    for (int i = 0; i < s_ps4_kv_count; i++) {
        if (strcmp(s_ps4_kv[i].key, key) == 0)
            return s_ps4_kv[i].val;
    }
    return NULL;
}

void xbox_SettingsSetText(const char *key, const char *value)
{
    if (!key || !*key) return;
    for (int i = 0; i < s_ps4_kv_count; i++) {
        if (strcmp(s_ps4_kv[i].key, key) == 0) {
            snprintf(s_ps4_kv[i].val, sizeof(s_ps4_kv[i].val), "%s", value ? value : "");
            return;
        }
    }
    if (s_ps4_kv_count < 32) {
        snprintf(s_ps4_kv[s_ps4_kv_count].key, sizeof(s_ps4_kv[0].key), "%s", key);
        snprintf(s_ps4_kv[s_ps4_kv_count].val, sizeof(s_ps4_kv[0].val), "%s", value ? value : "");
        s_ps4_kv_count++;
    }
}

void xbox_SettingsFlush(void)
{
    FILE *f = fopen(xbox_SettingsPath(), "wb");
    if (!f) return;
    for (int i = 0; i < s_ps4_kv_count; i++)
        fprintf(f, "%s = \"%s\"\n", s_ps4_kv[i].key, s_ps4_kv[i].val);
    fclose(f);
}
#endif

/* ── In-memory POSIX environment table for PS4 ───────────────────────────────
 * PS4 Orbis OS has no process environment store (setenv/getenv are broken or
 * stubbed in libSceLibcInternal), which caused every env_default() in main.c
 * (RECOMP_VBLANK=1, RECOMP_APU_DSP_ACK=auto, RECOMP_USB=1, etc.) to be lost. */
#define PS4_ENV_MAX 256
typedef struct {
    char key[96];
    char val[384];
    int  used;
} Ps4EnvEntry;

static Ps4EnvEntry s_ps4_env[PS4_ENV_MAX];
static volatile int s_ps4_env_lock = 0;

static inline void ps4_env_acquire(void)
{
    while (__atomic_test_and_set(&s_ps4_env_lock, __ATOMIC_ACQUIRE)) {}
}
static inline void ps4_env_release(void)
{
    __atomic_clear(&s_ps4_env_lock, __ATOMIC_RELEASE);
}

char *ps4_getenv(const char *name)
{
    if (!name || !*name) return NULL;
    ps4_env_acquire();
    for (int i = 0; i < PS4_ENV_MAX; i++) {
        if (s_ps4_env[i].used && strcmp(s_ps4_env[i].key, name) == 0) {
            char *res = s_ps4_env[i].val;
            ps4_env_release();
            return res;
        }
    }
    ps4_env_release();
    return NULL;
}

int ps4_setenv(const char *name, const char *value, int overwrite)
{
    if (!name || !*name || !value) return -1;
    ps4_env_acquire();
    int free_idx = -1;
    for (int i = 0; i < PS4_ENV_MAX; i++) {
        if (s_ps4_env[i].used) {
            if (strcmp(s_ps4_env[i].key, name) == 0) {
                if (overwrite) {
                    snprintf(s_ps4_env[i].val, sizeof(s_ps4_env[i].val), "%s", value);
                }
                ps4_env_release();
                return 0;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx >= 0) {
        snprintf(s_ps4_env[free_idx].key, sizeof(s_ps4_env[free_idx].key), "%s", name);
        snprintf(s_ps4_env[free_idx].val, sizeof(s_ps4_env[free_idx].val), "%s", value);
        s_ps4_env[free_idx].used = 1;
        ps4_env_release();
        return 0;
    }
    ps4_env_release();
    return -1;
}

int ps4_unsetenv(const char *name)
{
    if (!name || !*name) return -1;
    ps4_env_acquire();
    for (int i = 0; i < PS4_ENV_MAX; i++) {
        if (s_ps4_env[i].used && strcmp(s_ps4_env[i].key, name) == 0) {
            s_ps4_env[i].used = 0;
            s_ps4_env[i].key[0] = '\0';
            s_ps4_env[i].val[0] = '\0';
            break;
        }
    }
    ps4_env_release();
    return 0;
}

#endif /* __ORBIS__ || PS4 */
