#ifndef VIDEO_MODE_MENU_H
#define VIDEO_MODE_MENU_H

/* Movie settings and menu rows in A6700 appFw.so 2.00. */
enum {
    VMOD_FMT_HS_4K = 6,
    VMOD_FMT_S_4K,
    VMOD_FMT_S_HD,
    VMOD_FMT_SI_4K,
    VMOD_FMT_SI_HD,
};

enum {
    VMOD_RATE_60P,
    VMOD_RATE_50P,
    VMOD_RATE_30P,
    VMOD_RATE_25P,
    VMOD_RATE_24P,
    VMOD_RATE_120P,
    VMOD_RATE_100P,
};

typedef struct {
    uint32_t get_value;
    uint32_t set_value;
} VmodMovieSetting;

static const VmodMovieSetting kMovieFileFormat = { 0x2F74CE0u, 0x2351BA8u };
static const VmodMovieSetting kMovieFrameRates[] = {
    { 0x2F74D58u, 0x23685F4u }, /* HS 4K, setting 0x412 */
    { 0x2F74D80u, 0x2368578u }, /* S 4K, setting 0x413 */
    { 0x2F74DA8u, 0x23684FCu }, /* S HD, setting 0x414 */
    { 0x2F74DD0u, 0x2368480u }, /* S-I 4K, setting 0x415 */
    { 0x2F74DF8u, 0x2368404u }, /* S-I HD, setting 0x416 */
};
static const VmodMovieSetting kHs4kQuality24p = { 0x2F74E98u, 0x2369074u };
static const VmodMovieSetting kHs4kQuality50p = { 0x2F74E70u, 0x23690F0u };

#define VMOD_REGION_GETTER_OFF 0x2F82E50u
#define VMOD_MENU_HIDE_OFF     0x237DFC4u /* mov w0, #0; ret */

#define VMOD_M_6K     (1u << VMODE_6K)
#define VMOD_M_OG4K   (1u << VMODE_OG4K)
#define VMOD_M_OG57K  (1u << VMODE_OG57K)
#define VMOD_M_HD     ((1u << VMODE_OG2K) | (1u << VMODE_1080OS))
#define VMOD_M_4K_OG  (VMOD_M_OG4K | VMOD_M_OG57K)

typedef struct {
    uint32_t slot;    /* row + 0x40, stock visibility callback */
    uint32_t stock;
    uint8_t hide_mask;
    uint8_t pal_only;
} VmodMenuItem;

static const VmodMenuItem kMovieMenuItems[] = {
    /* File format */
    { 0x4BA1EF8u, 0x2351858u, VMOD_M_6K, 0 }, /* S 4K (legacy row) */
    { 0x4BA1F98u, 0x2351858u, VMOD_M_6K, 0 }, /* S HD (legacy row) */
    { 0x4BA2038u, 0x2351858u, VMOD_M_6K, 0 },
    { 0x4BA20D8u, 0x2351858u, VMOD_M_6K, 0 },
    { 0x4BA2178u, 0x2351858u, VMOD_M_6K, 0 },
    { 0x4BA2218u, 0x2351858u, VMOD_M_6K, 0 }, /* HS 8K */
    { 0x4BA22B8u, 0x2351858u, VMOD_M_OG57K, 1 }, /* HS 4K */
    { 0x4BA2358u, 0x2351858u, VMOD_M_6K, 0 }, /* S 4K */
    { 0x4BA23F8u, 0x2351858u, VMOD_M_6K, 0 }, /* S HD */
    { 0x4BA2498u, 0x2351858u, VMOD_M_6K, 0 }, /* S-I 4K */
    { 0x4BA2538u, 0x2351858u, VMOD_M_6K, 0 }, /* S-I HD */

    /* XAVC HS 4K frame rates */
    { 0x4C37B28u, 0x2351580u, VMOD_M_6K | VMOD_M_4K_OG, 0 }, /* 60p */
    { 0x4C37D08u, 0x2351670u, VMOD_M_6K | VMOD_M_4K_OG, 0 }, /* 120p */
    { 0x4C37DA8u, 0x2350F7Cu, VMOD_M_6K | VMOD_M_4K_OG, 0 }, /* 100p */
    /* XAVC S 4K frame rates */
    { 0x4C31778u, 0x2351578u, VMOD_M_4K_OG, 0 }, /* 60p */
    { 0x4C31818u, 0x235127Cu, VMOD_M_OG57K, 0 }, /* 50p */
    { 0x4C318B8u, 0x2351574u, VMOD_M_4K_OG, 0 }, /* 30p */
    { 0x4C31A98u, 0x22F93F8u, VMOD_M_4K_OG, 0 }, /* 120p */
    { 0x4C31B38u, 0x22F9464u, VMOD_M_4K_OG, 0 }, /* 100p */
    /* XAVC S-I 4K frame rates */
    { 0x4C3CBB8u, 0x235155Cu, VMOD_M_4K_OG, 0 }, /* 60p */
    { 0x4C3CC58u, 0x2351268u, VMOD_M_OG57K, 0 }, /* 50p */
    { 0x4C3CCF8u, 0x2351558u, VMOD_M_4K_OG, 0 }, /* 30p */
    /* XAVC S HD frame rates */
    { 0x4C31F98u, 0x2351560u, VMOD_M_HD, 0 }, /* 120p */
    { 0x4C32038u, 0x235126Cu, VMOD_M_HD, 0 }, /* 100p */

    /* XAVC HS 4K Record Setting, the 4:2:2 rows and low-bitrate 50p rows in 6K */
    { 0x4C553D8u, 0x2351858u, VMOD_M_6K, 0 }, /* 50p 200M (4:2:2) */
    { 0x4C55518u, 0x2351858u, VMOD_M_6K, 0 }, /* 50p 100M (4:2:2) */
    { 0x4C555B8u, 0x2351858u, VMOD_M_6K, 0 }, /* 50p 75M  (4:2:0) */
    { 0x4C55658u, 0x2351858u, VMOD_M_6K, 0 }, /* 50p 45M  (4:2:0) */
    { 0x4C48D88u, 0x2351858u, VMOD_M_6K, 0 }, /* 24p 100M (4:2:2) */
    { 0x4C48EC8u, 0x2351858u, VMOD_M_6K, 0 }, /* 24p 50M  (4:2:2) */
};

static uint32_t movie_target_format(int mode, int pal, uint32_t format) {
    if (mode == VMODE_6K)
        return VMOD_FMT_HS_4K;
    if (mode == VMODE_OG2K || mode == VMODE_1080OS)
        return format == VMOD_FMT_SI_HD ? format : VMOD_FMT_S_HD;
    if (format == VMOD_FMT_S_4K || format == VMOD_FMT_SI_4K)
        return format;
    if (pal)
        return mode == VMODE_OG4K && format == VMOD_FMT_HS_4K ? format : VMOD_FMT_S_4K;
    return VMOD_FMT_HS_4K;
}

static uint32_t movie_target_rate(int mode, int pal, uint32_t format, uint32_t rate) {
    if (format == VMOD_FMT_HS_4K)
        return pal ? VMOD_RATE_50P : VMOD_RATE_24P;

    /* Sony's enum is ordered differently from the actual frame rates. */
    uint32_t lowest = pal ? VMOD_RATE_25P : VMOD_RATE_24P;
    if (rate == lowest)
        return rate;
    if (mode == VMODE_OG2K || mode == VMODE_1080OS) {
        if ((pal && rate == VMOD_RATE_50P) ||
            (!pal && (rate == VMOD_RATE_30P || rate == VMOD_RATE_60P)))
            return rate;
    }
    if (mode == VMODE_OG4K && pal && rate == VMOD_RATE_50P)
        return rate;
    return lowest;
}

static uint32_t movie_target_6k_quality(uint32_t rate, uint32_t quality) {
    if (rate == VMOD_RATE_50P)
        return 12u; /* 150M only; 75M (21) and 45M (26) starve 6K@50p */
    return quality == 17u || quality == 24u ? quality : 27u; /* 100M / 50M / 30M */
}

#endif
