/*
 * Widescreen (16:9): the game's 3D drawn for the wider screen, and the picture shown across the whole of it.
 *
 * The game keeps the horizontal factor of its screen projection in one word, 0x49c054 (gp - 30108): the visible
 * width over the height, worked out from the display mode (0x129cb0, 0x143ae0: 0.8533 for the 4:3 modes; 1.0 for
 * a mode it sets for a few frames when loading). Its only reader is 0x12a820, which builds the projection (and the
 * screen matrix the cameras keep a copy of) from it. Called here instead (config/hle.txt), that function finds
 * three quarters of the 4:3 value there: the same picture height, a third more width, squeezed into the
 * 640-pixel frame buffer that the screen then stretches out again (the PCSX2 widescreen patch's values, 0.8533 ->
 * 0.64). The 2D parts (menus, the fight's gauges, text) are drawn in screen pixels and stretch with the picture.
 *
 * Shown: gs_gles.c's present takes the whole screen width (iw_wide()); the full-screen movies (the opening, the
 * story scenes: 4:3 pictures) fill it too, a little of their height cut and the rest stretched a little
 * (gs_gles.c's movie_keep: IW_MOVIE_CROP, IW_MOVIE_43).
 * IW_WIDE=0 (env.txt on the Vita): the game as it was, 4:3 in the middle of the screen.
 */
#include <stdlib.h>
#include "rt.h"
#include "target.h"

void F_0012a820(CPU *restrict c, uint8_t *restrict m);

static int s_wide = -1;
int iw_wide(void) {
    if (s_wide < 0) {
        const char *e = getenv("IW_WIDE");
        s_wide = e ? atoi(e) != 0 : 1;
        rt_log("screen: %s", s_wide ? "16:9 (the 3D wider, the picture across the screen; IW_WIDE=0 for 4:3)"
                                    : "4:3 (IW_WIDE=0)");
    }
    return s_wide;
}

#define ASPECT_ADDR (IW_GP - 30108u)
#define ASPECT_4_3 0x3f5a740eu    /* 0.85333 */
#define ASPECT_16_9 0x3f23d706u   /* 0.64 */

void hle_screen_matrix(CPU *restrict c, uint8_t *restrict m) {
    if (iw_wide() && g_r32(ASPECT_ADDR) == ASPECT_4_3)
        g_w32(ASPECT_ADDR, ASPECT_16_9);
    F_0012a820(c, m);
}
