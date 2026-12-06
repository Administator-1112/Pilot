#ifndef SHUTTER_CAPTURE_RATE_H
#define SHUTTER_CAPTURE_RATE_H

#include <stdint.h>

typedef struct {
    uint32_t numerator;
    uint32_t denominator;
} ShutterCaptureRate;

/* Movie model order in appFw 2.00. NTSC labels are rounded in the UI. */
static int shutter_movie_rate(uint32_t code, ShutterCaptureRate *out)
{
    static const ShutterCaptureRate rates[] = {
        {60000, 1001}, {50, 1}, {30000, 1001}, {25, 1},
        {24000, 1001}, {120000, 1001}, {100, 1},
    };
    if (code >= sizeof(rates) / sizeof(rates[0]))
        return 0;
    *out = rates[code];
    return 1;
}

/* CP SET_O_U_CRANK_MODE capture code. The NTSC/PAL setting selects the
 * member of each pair that appFw collapses into a single CP code. */
static int shutter_sq_rate(uint8_t code, uint32_t region, ShutterCaptureRate *out)
{
    static const ShutterCaptureRate rates[2][9] = {
        {{60000, 1001}, {30000, 1001}, {15000, 1001}, {8000, 1001},
         {4000, 1001}, {2000, 1001}, {1000, 1001}, {120000, 1001}, {240000, 1001}},
        {{50, 1}, {25, 1}, {12, 1}, {6, 1}, {3, 1}, {2, 1}, {1, 1}, {100, 1}, {200, 1}},
    };
    if (region >= 2u || code >= 9u)
        return 0;
    *out = rates[region][code];
    return 1;
}

static double shutter_reciprocal_seconds(ShutterCaptureRate rate, unsigned angle_cdeg)
{
    return (36000.0 * rate.numerator) / ((double)angle_cdeg * rate.denominator);
}

#endif
