#include "scare_animation.h"
#include "generated_scares.h"
#include "generated_power_out.h"
static const ScareAnimation sequences[] = {{scare_145, 31, scare_145_speed, 0},
                                           {scare_143, 11, scare_143_speed, 1},
                                           {scare_144, 16, scare_144_speed, 1},
                                           {scare_146, 18, scare_146_speed, 0}};
static const ScareAnimation power_out = {power_out_frames, POWER_OUT_COUNT, POWER_OUT_SPEED, 0};
enum { SCARE_FINAL_POSE_HOLD_MS = 500 };

static unsigned scare_playback_duration(const ScareAnimation *a) {
    unsigned cycles = a->loop ? 4 : 1;
    unsigned rate = a->speed * 60;
    return (a->count * cycles * 100000u + rate - 1) / rate;
}

const ScareAnimation *scare_animation(int killer) {
    return killer == SCARE_POWER_OUT   ? &power_out
           : killer >= 0 && killer < 4 ? &sequences[killer]
                                       : 0;
}
unsigned scare_duration(int killer) {
    const ScareAnimation *a = scare_animation(killer);
    if (!a)
        return 1700;
    unsigned duration = scare_playback_duration(a);
    return killer == SCARE_POWER_OUT ? duration : duration + SCARE_FINAL_POSE_HOLD_MS;
}
int scare_frame(int killer, unsigned ms) {
    const ScareAnimation *a = scare_animation(killer);
    if (!a)
        return 0;
    /* Spread powered Freddy's single pass across the existing death timer. */
    if (killer == 0) {
        unsigned duration = scare_duration(killer);
        return ms >= duration ? a->count - 1 : (int)(ms * a->count / duration);
    }
    /* Loop through the entire scream. Only one-shot animations clamp below. */
    /* Android CRunKyso.Animation adds speed * normalized 60 Hz delta to
     * AnimCounter and advances once per 100 units. Speed is not FPS. */
    unsigned frame = ms * (unsigned)a->speed * 60 / 100000;
    return a->loop                       ? (int)(frame % (unsigned)a->count)
           : frame >= (unsigned)a->count ? a->count - 1
                                         : (int)frame;
}
int scare_image(int handle) {
    for (int k = 0; k < 4; ++k)
        for (int f = 0; f < sequences[k].count; ++f)
            if (sequences[k].frames[f] == handle)
                return 1;
    for (int f = 0; f < POWER_OUT_COUNT; ++f)
        if (power_out.frames[f] == handle)
            return 1;
    return 0;
}
void animation_texture_size(int handle, unsigned *width, unsigned *height) {
    /* Existing files are at 75% source scale. A 50% source texture lets a
     * complete sequence remain resident within the 64 MiB GPU cache. Geometry
     * stays unchanged and the GPU filters the image to the display size. */
    if (scare_image(handle)) {
        *width = (*width * 2 + 1) / 3;
        *height = (*height * 2 + 1) / 3;
    } else if ((handle >= 265 && handle <= 290) || handle == 292 ||
               handle == 296 || handle == 297) {
        /* Camera room object 51, animation 51. Keep the sequence small enough
         * to preload alongside the office and monitor textures. */
        *width = (*width * 3 + 5) / 10;
        *height = (*height * 3 + 5) / 10;
    }
}
