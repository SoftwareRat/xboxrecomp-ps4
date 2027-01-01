/*
 * ps4_pad.c - Native PlayStation 4 DualShock 4 input backend (libScePad).
 *
 * Supports up to 4 DualShock 4 controllers for Burnout 3 multiplayer / split
 * screen, full analog triggers (L2/R2), native dual-motor vibration, and
 * dynamic Burnout 3 lightbar feedback.
 */
#if defined(__ORBIS__) || defined(PS4)

#include "input_backend.h"
#include "pad_glyphs.h"
#include "platform/host_time.h"
#include "platform/ps4_dbg_menu.h"
#include "platform/ps4_host.h"

#include <orbis/Pad.h>
#include <orbis/UserService.h>

#include <stdio.h>
#include <string.h>

static int32_t  s_pad_handles[XBOX_MAX_CONTROLLERS] = { -1, -1, -1, -1 };
static int32_t  s_pad_users[XBOX_MAX_CONTROLLERS]   = { -1, -1, -1, -1 };
static DWORD    s_pkt_num[XBOX_MAX_CONTROLLERS]     = { 0, 0, 0, 0 };
static int      s_pad_inited = 0;

static SHORT ds4_axis_x(uint8_t v)
{
    int32_t s = ((int32_t)v - 128) * 257;
    if (s < -32768) s = -32768;
    if (s >  32767) s =  32767;
    return (SHORT)s;
}

static SHORT ds4_axis_y(uint8_t v)
{
    /* DS4 Y: 0=up, 255=down. Xbox Y: +32767=up, -32768=down. */
    int32_t s = (128 - (int32_t)v) * 257;
    if (s < -32768) s = -32768;
    if (s >  32767) s =  32767;
    return (SHORT)s;
}

static void ps4_pad_open_port(DWORD port)
{
    if (port >= XBOX_MAX_CONTROLLERS || s_pad_handles[port] >= 0)
        return;

    OrbisUserServiceLoginUserIdList list;
    memset(&list, 0, sizeof(list));
    if (sceUserServiceGetLoginUserIdList(&list) >= 0) {
        int32_t uid = list.userId[port];
        if (uid >= 0) {
            int32_t h = scePadOpen(uid, ORBIS_PAD_PORT_TYPE_STANDARD, 0, NULL);
            if (h >= 0) {
                s_pad_handles[port] = h;
                s_pad_users[port] = uid;
                /* Burnout 3 signature crimson-orange DualShock 4 lightbar */
                OrbisPadColor col = { 255, 50, 0 };
                scePadSetLightBar(h, &col);
                ps4_log("[PS4-PAD] Opened DualShock 4 on port %u (user=%d, handle=%d)\n",
                        (unsigned)port, uid, h);
                return;
            }
        }
    }

    if (port == 0) {
        int32_t uid = ps4_host_initial_user();
        int32_t h = scePadOpen(uid, ORBIS_PAD_PORT_TYPE_STANDARD, 0, NULL);
        if (h >= 0) {
            s_pad_handles[0] = h;
            s_pad_users[0] = uid;
            OrbisPadColor col = { 255, 50, 0 };
            scePadSetLightBar(h, &col);
            ps4_log("[PS4-PAD] Opened initial DualShock 4 on port 0 (handle=%d)\n", h);
        }
    }
}

static void ps4_pad_init(void)
{
    if (s_pad_inited) return;
    s_pad_inited = 1;
    ps4_host_init();
    scePadInit();
    for (DWORD i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        s_pad_handles[i] = -1;
        s_pad_users[i] = -1;
        ps4_pad_open_port(i);
    }
    /* Tell the glyph system we are on a PlayStation controller */
    xbox_InputSetActivePad(XBOX_PAD_FAMILY_PLAYSTATION, 0);
}

static DWORD ps4_pad_get_state(DWORD port, XBOX_INPUT_STATE *out)
{
    if (port >= XBOX_MAX_CONTROLLERS || !out)
        return ERROR_DEVICE_NOT_CONNECTED;

    if (!s_pad_inited)
        ps4_pad_init();

    if (s_pad_handles[port] < 0)
        ps4_pad_open_port(port);

    if (s_pad_handles[port] < 0)
        return ERROR_DEVICE_NOT_CONNECTED;

    OrbisPadData data;
    memset(&data, 0, sizeof(data));
    int32_t rc = scePadReadState(s_pad_handles[port], &data);
    if (rc < 0 || !data.connected)
        return ERROR_DEVICE_NOT_CONNECTED;

    memset(out, 0, sizeof(*out));
    out->dwPacketNumber = ++s_pkt_num[port];

    uint32_t b = data.buttons;
    if (port == 0) {
        static uint32_t s_prev_b;
        uint32_t pressed = b & ~s_prev_b;
        int combo = ((b & ORBIS_PAD_BUTTON_L3) && (b & ORBIS_PAD_BUTTON_R3) &&
                     (pressed & (ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3)));
        if (combo) {
            g_ps4_dbg_open = !g_ps4_dbg_open;
        } else if (g_ps4_dbg_open) {
            if (pressed & (ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1)) {
                g_ps4_dbg_page = g_ps4_dbg_page ? 0 : 1;
            }
            if (pressed & ORBIS_PAD_BUTTON_UP) {
                int c = g_ps4_dbg_cursor - 1;
                if (c < 0) c = PS4_DBG_ITEM_COUNT - 1;
                g_ps4_dbg_cursor = c;
            }
            if (pressed & ORBIS_PAD_BUTTON_DOWN) {
                int c = g_ps4_dbg_cursor + 1;
                if (c >= PS4_DBG_ITEM_COUNT) c = 0;
                g_ps4_dbg_cursor = c;
            }
            if (pressed & (ORBIS_PAD_BUTTON_LEFT | ORBIS_PAD_BUTTON_RIGHT | ORBIS_PAD_BUTTON_CROSS)) {
                ps4_dbg_menu_toggle(g_ps4_dbg_cursor);
            }
            if (pressed & ORBIS_PAD_BUTTON_CIRCLE) {
                g_ps4_dbg_open = 0;
            }
            s_prev_b = b;
            /* Absorb controller input while debug menu is open. */
            return ERROR_SUCCESS;
        }
        s_prev_b = b;
    }

    WORD w = 0;
    if (b & ORBIS_PAD_BUTTON_UP)        w |= XBOX_GAMEPAD_DPAD_UP;
    if (b & ORBIS_PAD_BUTTON_DOWN)      w |= XBOX_GAMEPAD_DPAD_DOWN;
    if (b & ORBIS_PAD_BUTTON_LEFT)      w |= XBOX_GAMEPAD_DPAD_LEFT;
    if (b & ORBIS_PAD_BUTTON_RIGHT)     w |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (b & ORBIS_PAD_BUTTON_OPTIONS)   w |= XBOX_GAMEPAD_START;
    if (b & ORBIS_PAD_BUTTON_TOUCH_PAD) w |= XBOX_GAMEPAD_BACK;
    if (b & ORBIS_PAD_BUTTON_L3)        w |= XBOX_GAMEPAD_LEFT_THUMB;
    if (b & ORBIS_PAD_BUTTON_R3)        w |= XBOX_GAMEPAD_RIGHT_THUMB;
    out->Gamepad.wButtons = w;

    out->Gamepad.bAnalogButtons[XBOX_BUTTON_A]        = (b & ORBIS_PAD_BUTTON_CROSS)    ? 255 : 0;
    out->Gamepad.bAnalogButtons[XBOX_BUTTON_B]        = (b & ORBIS_PAD_BUTTON_CIRCLE)   ? 255 : 0;
    out->Gamepad.bAnalogButtons[XBOX_BUTTON_X]        = (b & ORBIS_PAD_BUTTON_SQUARE)   ? 255 : 0;
    out->Gamepad.bAnalogButtons[XBOX_BUTTON_Y]        = (b & ORBIS_PAD_BUTTON_TRIANGLE) ? 255 : 0;
    out->Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK]    = (b & ORBIS_PAD_BUTTON_R1)       ? 255 : 0;
    out->Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE]    = (b & ORBIS_PAD_BUTTON_L1)       ? 255 : 0;
    out->Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] = data.analogButtons.l2;
    out->Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] = data.analogButtons.r2;

    out->Gamepad.sThumbLX = ds4_axis_x(data.leftStick.x);
    out->Gamepad.sThumbLY = ds4_axis_y(data.leftStick.y);
    out->Gamepad.sThumbRX = ds4_axis_x(data.rightStick.x);
    out->Gamepad.sThumbRY = ds4_axis_y(data.rightStick.y);

    return ERROR_SUCCESS;
}

static DWORD ps4_pad_set_state(DWORD port, const XBOX_VIBRATION *vib)
{
    if (port >= XBOX_MAX_CONTROLLERS || s_pad_handles[port] < 0 || !vib)
        return ERROR_DEVICE_NOT_CONNECTED;

    OrbisPadVibeParam vp;
    vp.lgMotor = (uint8_t)(vib->wLeftMotorSpeed >> 8);
    vp.smMotor = (uint8_t)(vib->wRightMotorSpeed >> 8);
    scePadSetVibration(s_pad_handles[port], &vp);

    /* Dynamic Burnout 3 DualShock 4 Lightbar:
     * Idle crimson-orange -> bright flame-amber/white during heavy Takedown/Crash rumble */
    uint32_t peak = (vp.lgMotor > vp.smMotor) ? vp.lgMotor : vp.smMotor;
    OrbisPadColor col;
    col.r = 255;
    col.g = (uint8_t)(50 + ((peak * 205u) / 255u));
    col.b = (uint8_t)((peak * 160u) / 255u);
    scePadSetLightBar(s_pad_handles[port], &col);

    return ERROR_SUCCESS;
}

static uint64_t ps4_pad_now_ms(void)
{
    return xbox_HostNowNs() / 1000000ULL;
}

static void ps4_pad_shutdown(void)
{
    OrbisPadVibeParam zero = { 0, 0 };
    for (DWORD i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        if (s_pad_handles[i] >= 0) {
            scePadSetVibration(s_pad_handles[i], &zero);
            scePadResetLightBar(s_pad_handles[i]);
            scePadClose(s_pad_handles[i]);
            s_pad_handles[i] = -1;
        }
    }
    s_pad_inited = 0;
}

const xbox_input_backend xbox_input_host_backend = {
    .init      = ps4_pad_init,
    .get_state = ps4_pad_get_state,
    .set_state = ps4_pad_set_state,
    .keyboard  = NULL,
    .now_ms    = ps4_pad_now_ms,
    .shutdown  = ps4_pad_shutdown,
};

#endif /* __ORBIS__ || PS4 */
