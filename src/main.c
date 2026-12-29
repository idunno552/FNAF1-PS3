#include <stdio.h>

#include "core/game.h"
#include "core/scene_engine.h"

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    GameSave save;
    Game game;
    game_defaults(&save);
    game_init(&game, &save, 0x46534e31u);

    printf("fnaf1_ps3: native game-core smoke\n");
    game_input(&game, IN_OK, 0, 0); /* Skip the warning screen. */
    printf("title phase=%d\n", game.phase);

    game_start(&game, 1);
    printf("night intro phase=%d night=%d power=%d\n", game.phase, game.night, game.power);
    game_tick(&game, NIGHT_INTRO_DURATION_MS);
    printf("night play phase=%d night=%d hour=%d power=%d\n", game.phase, game.night,
           game.hour, game.power);

    game_input(&game, IN_DIRECT_MONITOR, 0, 0);
    printf("monitor=%d camera=%d queued_sounds=%d\n", game.monitor, game.camera,
           game.sound_count);

    int scene_rc = scene_open(3);
    if (scene_rc == 0) {
        scene_tick(20.0f);
        printf("scene=%d instances=%d unsupported=%d/%d\n", runtime.scene->index,
               runtime.count, runtime.unsupported_conditions, runtime.unsupported_actions);
    } else {
        printf("scene_open(3)=%d\n", scene_rc);
    }
    printf("fnaf1_ps3: done\n");
    return 0;
}
