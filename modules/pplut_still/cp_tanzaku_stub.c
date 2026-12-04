/* Thumb-2 Tanzaku Still 3D LUT trampoline for ILCE-6700 FW 2.00 (v12n)
 * Code, state and UIPC control words are placed by the Pilot CP allocator.
 */
#include <stdint.h>

#include "cp_still_layout.h"

extern uint32_t cp_tz_state[];
extern uint32_t cp_still_ctrl[];

#define TZ_STATE_BASE   cp_tz_state
#define TZ_CTRL_MODE    (cp_still_ctrl + CP_STILL_TZ_MODE_OFF / 4u)
#define TZ_CTRL_ENABLE  (cp_still_ctrl + CP_STILL_TZ_ENABLE_OFF / 4u)
#define TZ_MAGIC        0x545A4D4Cu

#define FW_VFX_START_XFER   0x00541975u /* Thumb */
#define FW_VFX_RELEASE_0    0x00B95EBBu /* Thumb */
#define FW_VFX_RELEASE_1    0x00B96E79u /* Thumb */
#define FW_MLUT_PRE         0x00B96863u /* Thumb */
#define FW_MLUT_UPDATE3D    0x00542345u /* Thumb */
#define FW_MLUT_EN_EIGAIN   0x00B96C89u /* Thumb */
#define FW_MLUT_POST        0x00B96D67u /* Thumb */
#define FW_DLY_TSK          0x005E7D7Cu /* ARM (even) */

#define CP_BASEPIC_VA       0x015BFE58u
#define CP_BASEPIC_FLAG_VA  0x015BFE5Cu
#define CP_ULUT_L3D_LO_VA   0x015BF3C8u
#define CP_ULUT_L3D_HI_VA   0x015BF3CCu
#define CP_ULUT_L3D_SZ_VA   0x015BF3D0u
#define CP_ULUT_REG_HI_VA   0x015BF3D4u
#define CP_ULUT_REG_LO_VA   0x015BF3D8u
#define CP_ULUT_REG_SZ_VA   0x015BF3DCu
#define CP_VFX_CTRL_VA      0x019CA038u

typedef uint32_t (*fn_xfer_t)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
typedef uint32_t (*fn_rel_t)(uint32_t *);
typedef uint32_t (*fn_pre_post_t)(uint32_t *);
typedef uint32_t (*fn_u3d_t)(const void *, const void *, uint32_t, const void *, uint32_t *);
typedef uint32_t (*fn_ei_t)(uint32_t, uint32_t, uint32_t *);
typedef void (*fn_dly_t)(uint32_t);

struct tz_state {
    volatile uint32_t w[29];
};

static inline void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void dmb_sy(void) { __asm__ volatile("dmb sy" ::: "memory"); }

static void tz_mlut_cb(uint32_t rc) __attribute__((used));
__attribute__((noinline)) static void tz_enable_ports(uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t mask);
__attribute__((noinline)) static void tz_clk_en(void);
__attribute__((noinline)) static void tz_post_if_match(uint32_t *hptr);

__attribute__((section(".text.entry"), used))
uint32_t tz_xfer_hook(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3,
                      uint32_t s0, uint32_t s1)
{
    struct tz_state *const st = (struct tz_state *)TZ_STATE_BASE;
    uint32_t mode = *(volatile uint32_t *)TZ_CTRL_MODE;
    uint32_t en = *(volatile uint32_t *)TZ_CTRL_ENABLE;
    uint32_t hnd = 0u;
    uint32_t rc;

    st->w[0] = 0x545A4D4Cu;
    st->w[1]++;
    st->w[22] = mode;
    st->w[28] = 1u;
    dsb_sy();

    if (en == 0u && st->w[3] == 0u)
        goto bypass;

    volatile uint32_t *shm = (volatile uint32_t *)0x015BF000u;
    if (shm[0xE58u / 4u] != 10u || shm[0xE5Cu / 4u] != 0u)
        goto bypass;

    uint32_t l3d_lo = shm[0x3C8u / 4u];
    uint32_t reg_lo = shm[0x3D0u / 4u];
    uint32_t l3d_sz = shm[0x3D8u / 4u];
    uint32_t reg_sz = shm[0x3DCu / 4u];
    if ((!l3d_lo) | (!l3d_sz) | (!reg_lo) | (!reg_sz))
        goto bypass;

    hnd = *(volatile uint32_t *)s1;
    uint32_t port_mask;
    if (mode == 0u)
        port_mask = 0xFu;
    else if (mode >= 5u)
        port_mask = 0u;
    else
        port_mask = (mode & 1u) ? 1u : 2u;

    volatile uint32_t *vc = (volatile uint32_t *)CP_VFX_CTRL_VA;
    uint32_t hw_en = (vc[0] | vc[1] | vc[2] | vc[3]) & 0x200000u;
    uint32_t lut_seq = shm[0x420u / 4u];

    if (st->w[3] != hnd || st->w[4] != l3d_lo || st->w[5] != reg_lo ||
        st->w[14] != lut_seq || !hw_en) {
        tz_clk_en();
        if (st->w[3] == hnd) {
            st->w[11] = ((fn_pre_post_t)FW_MLUT_POST)(&hnd);
            st->w[3] = 0u;
        }
        uint32_t pre_rc = ((fn_pre_post_t)FW_MLUT_PRE)(&hnd);
        st->w[8] = pre_rc;
        if (pre_rc != 0u)
            goto bypass;

        struct { uint32_t lo, hi, sz; } l3d_d = { l3d_lo, shm[0x3CCu / 4u], l3d_sz };
        struct { uint32_t lo, hi, sz; } reg_d = { reg_lo, shm[0x3D4u / 4u], reg_sz };
        st->w[6] = 0u;
        st->w[7] = 0xFFFFFFFFu;
        dsb_sy();

        uint32_t u3d_rc = ((fn_u3d_t)FW_MLUT_UPDATE3D)(&l3d_d, &reg_d, 6u,
                                                       (const void *)tz_mlut_cb, &hnd);
        st->w[9] = u3d_rc;
        if (u3d_rc != 0u)
            goto post_and_bypass;

        uint32_t w = 0u;
        while (st->w[6] == 0u && w < 200u) {
            ((fn_dly_t)FW_DLY_TSK)(1u);
            w++;
        }
        dmb_sy();
        st->w[12] = w;
        if (st->w[6] == 0u || st->w[7] != 0u)
            goto post_and_bypass;

        st->w[23] = ((fn_ei_t)FW_MLUT_EN_EIGAIN)(100u, 100u, &hnd);
        st->w[3] = hnd;
        st->w[4] = l3d_lo;
        st->w[5] = reg_lo;
        st->w[14] = lut_seq;
        st->w[15]++;
    } else {
        st->w[13] |= 1u;
        if (port_mask != 0u)
            tz_clk_en();
    }

    tz_enable_ports(a1, a2, a3, s0, port_mask);
    st->w[2]++;
    rc = ((fn_xfer_t)FW_VFX_START_XFER)(a0, a1, a2, a3, s0, s1);
    st->w[10] = rc;

    volatile uint32_t *ml_hw = (volatile uint32_t *)0xF4009000u;
    st->w[21] = (ml_hw[0x50u / 4u] << 16) | (ml_hw[0x54u / 4u] & 0xFFFFu);

    if (rc != 0u) {
        st->w[13] |= 2u;
        tz_enable_ports(a1, a2, a3, s0, 0u);
        tz_clk_en();
        st->w[3] = 0u;
        st->w[11] = ((fn_pre_post_t)FW_MLUT_POST)(&hnd);
        goto done;
    post_and_bypass:
        tz_clk_en();
        st->w[3] = 0u;
        st->w[11] = ((fn_pre_post_t)FW_MLUT_POST)(&hnd);
    bypass:
        rc = ((fn_xfer_t)FW_VFX_START_XFER)(a0, a1, a2, a3, s0, s1);
    }
done:
    st->w[28] = 0u;
    dsb_sy();
    return rc;
}

__attribute__((used))
uint32_t tz_rel0_hook(uint32_t *hptr)
{
    tz_post_if_match(hptr);
    return ((fn_rel_t)FW_VFX_RELEASE_0)(hptr);
}

__attribute__((used))
uint32_t tz_rel1_hook(uint32_t *hptr)
{
    tz_post_if_match(hptr);
    return ((fn_rel_t)FW_VFX_RELEASE_1)(hptr);
}

static void tz_mlut_cb(uint32_t rc)
{
    struct tz_state *const st = (struct tz_state *)TZ_STATE_BASE;
    st->w[7] = rc;
    dmb_sy();
    st->w[6] = 1u;
    dsb_sy();
}

static void tz_clk_en(void)
{
    volatile uint32_t *p = (volatile uint32_t *)0xF40010FCu;
    *p = 0x1111u;
    *(volatile uint32_t *)0xF41010FCu = 0x1111u;
    *(volatile uint32_t *)0xF42010FCu = 0x1111u;
    *(volatile uint32_t *)0xF43010FCu = 0x1111u;
    dsb_sy();
}

static void tz_enable_ports(uint32_t r1, uint32_t r2, uint32_t r3, uint32_t s0, uint32_t mask)
{
    uint32_t arr[4] = { r1, r2, r3, s0 };
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint32_t base = arr[i];
        if (!base)
            continue;
        for (uint32_t j = 0u; j < 4u; ++j) {
            volatile uint32_t *p = (volatile uint32_t *)(base + j * 0x70u);
            if (p[0x158u / 4u] != 0u)
                p[0x1C4u / 4u] = (mask >> j) & 1u;
        }
    }
}

static void tz_post_if_match(uint32_t *hptr)
{
    struct tz_state *const st = (struct tz_state *)TZ_STATE_BASE;
    if (st->w[3] != 0u && hptr && st->w[3] == *hptr) {
        st->w[13] |= 4u;
        tz_clk_en();
        st->w[11] = ((fn_pre_post_t)FW_MLUT_POST)(hptr);
        st->w[3] = 0u;
    }
}
