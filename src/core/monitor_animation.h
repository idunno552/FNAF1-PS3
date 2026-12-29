#ifndef FNAF_MONITOR_ANIMATION_H
#define FNAF_MONITOR_ANIMATION_H
#include "animation_tween.h"
/* Original objects 69/73: eleven reversed frames at the Vita's 30 fps rate. */
enum {
    MONITOR_FRAMES = 11,
	MONITOR_SPEED = 50,
    MONITOR_FPS = MONITOR_SPEED * 60 / 100,
    MONITOR_DURATION = (MONITOR_FRAMES * 1000 + MONITOR_FPS - 1) / MONITOR_FPS
};
typedef SpriteTween MonitorFrame;
static inline MonitorFrame monitor_frame(unsigned ms) {
    return sprite_tween(ms, MONITOR_FRAMES, MONITOR_SPEED * 60 / 100);
}
static inline unsigned monitor_reverse(unsigned ms) {
    return sprite_reverse(ms, MONITOR_FRAMES, MONITOR_SPEED * 60 / 100);
}
#endif
