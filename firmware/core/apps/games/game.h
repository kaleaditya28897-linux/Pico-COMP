/* The Games app runs one game at a time through this interface. Games keep small statics and put
 * anything bigger in game_mem(), draw inside the app area and use high_score() for their best result. */
#ifndef COMP_GAME_H
#define COMP_GAME_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *name;
    const char *blurb;
    void (*start)(void);
    void (*key)(int key);
    void (*tick)(void);          /* every 100 ms while in front */
    void (*draw)(void);
    bool (*save)(void);          /* optional: save a game in progress (adventure, dungeon) */
} game_t;

extern const game_t game_snake, game_blocks, game_adventure, game_dungeon;

int high_score(const char *game);
bool high_score_submit(const char *game, int score);    /* true if it is a new best */
void game_over(const char *msg);                        /* back to the game list after a message */
unsigned game_rand(void);                               /* small PRNG, seeded from the clock */
/* the running game's state: GAME_MEM zeroed bytes in the app arena, called from start(). It is gone
 * once the Games app is left (after save()). */
#define GAME_MEM 6144
void *game_mem(size_t n);

#endif
