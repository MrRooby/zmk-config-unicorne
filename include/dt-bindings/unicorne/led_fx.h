/*
 * Commands for the &led_fx behavior (synchronized LED effects).
 */

#pragma once

#define LFX_TOG 0  /* toggle on/off */
#define LFX_ON 1   /* turn on */
#define LFX_OFF 2  /* turn off */
#define LFX_BRI 3  /* brightness up */
#define LFX_BRD 4  /* brightness down */
#define LFX_NEXT 5 /* next mode: orange, battery, rainbow, breathing orange */
#define LFX_PREV 6 /* previous mode */

/* Internal: central -> peripheral state + clock sync. Not for keymaps. */
#define LFX_SYNC 0x7F