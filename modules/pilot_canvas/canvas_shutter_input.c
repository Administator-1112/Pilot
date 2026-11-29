/* Observe the A6700 2.00 appFw physical shutter contact. */
#include "pilot_canvas_internal.h"

#define APP_INPUT_RECEIVE_CALL 0x0190C5E0u
#define APP_INPUT_RECEIVE_GOT  0x04F1FB78u
#define APP_INPUT_QUEUE        0x005503E0u
#define APP_INPUT_SHUTTER_HALF 0x01F1u

typedef int (*ReceiveMessage)(unsigned int queue, void **message, long timeout);
typedef unsigned int (*MessageSize)(void *message);

static ReceiveMessage g_receive;
static MessageSize g_message_size;
static int g_shutter_half;

static int observe_input(unsigned int queue, void **message, long timeout)
{
    int result = g_receive(queue, message, timeout);
    if (result == 0 && queue == APP_INPUT_QUEUE && message && *message &&
        g_message_size(*message) == 32u) {
        u32 key[3];
        memcpy(key, *message, sizeof(key));
        if (key[0] == APP_INPUT_SHUTTER_HALF && key[2] <= 1u)
            __atomic_store_n(&g_shutter_half, (int)key[2], __ATOMIC_RELEASE);
    }
    return result;
}

int canvas_install_shutter_input(void)
{
    static const u32 expected_call[] = {
        0x12800002u, 0xAA1303E1u, 0x52807C00u, 0x72A00AA0u, 0x97F97BC4u,
    };
    uintptr_t base = canvas_appfw_base();
    if (!base || !g_api || !g_api->memory_read || !g_api->memory_patch)
        return 0;

    u32 call[sizeof(expected_call) / sizeof(expected_call[0])];
    if (g_api->memory_read(base + APP_INPUT_RECEIVE_CALL, call, sizeof(call)) != PILOT_STATUS_OK ||
        memcmp(call, expected_call, sizeof(call)) != 0) {
        mlogf("CANVAS_FOCUS_INPUT unsupported receiver");
        return 0;
    }

    g_receive = (ReceiveMessage)dlsym(RTLD_DEFAULT, "osal_rcv_msg_tmo");
    g_message_size = (MessageSize)dlsym(RTLD_DEFAULT, "osal_msg_size");
    if (!g_receive || !g_message_size) {
        mlogf("CANVAS_FOCUS_INPUT receiver symbols unavailable");
        return 0;
    }
    uintptr_t original = (uintptr_t)g_receive;
    uintptr_t replacement = (uintptr_t)observe_input;
    PilotStatus rc = g_api->memory_patch(base + APP_INPUT_RECEIVE_GOT, &original,
                                         &replacement, sizeof(replacement));
    mlogf("CANVAS_FOCUS_INPUT install=%d queue=%x key=%x", rc,
          APP_INPUT_QUEUE, APP_INPUT_SHUTTER_HALF);
    return rc == PILOT_STATUS_OK;
}

int canvas_shutter_half_held(void)
{
    return __atomic_load_n(&g_shutter_half, __ATOMIC_ACQUIRE);
}
