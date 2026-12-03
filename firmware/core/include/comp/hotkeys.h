/* Global hotkeys: the one table behind the dispatcher, the Help screen and the printed sticker
 * (`comp_sim --sticker` writes docs/hotkey-sticker.md). App-specific keys are shown in each app's
 * hotkey bar instead. */
#ifndef COMP_HOTKEYS_H
#define COMP_HOTKEYS_H

typedef enum { HK_APP, HK_SCHEME, HK_STANDBY, HK_HELP_APP } hk_action_t;

typedef struct {
    int key;               /* KEY_FN | KEY_F2 ... */
    hk_action_t action;
    const char *arg;       /* app id for HK_APP */
    const char *label;     /* sticker text */
} hotkey_t;

extern const hotkey_t hotkeys[];
extern const int hotkey_count;

/* conventions every app follows (shown on the sticker too) */
typedef struct {
    const char *keys;
    const char *meaning;
} convention_t;
extern const convention_t key_conventions[];
extern const int key_convention_count;

#endif
