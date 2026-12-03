/* App registry: launcher order. */
#include "comp/app.h"
#include "comp/util.h"

extern const app_t app_menu, app_help, app_write, app_files, app_todo, app_cal, app_notes, app_settings, app_calc, app_sheet, app_db, app_clock, app_track, app_games, app_typing, app_terminal, app_logger, app_usbdrive, app_web, app_chat, app_mail, app_feeds, app_sync, app_remote;

const app_t *const app_list[] = {
    &app_menu,
    &app_write,
    &app_notes,
    &app_todo,
    &app_cal,
    &app_calc,
    &app_sheet,
    &app_db,
    &app_clock,
    &app_track,
    &app_games,
    &app_typing,
    &app_mail,
    &app_feeds,
    &app_sync,
    &app_remote,
    &app_web,
    &app_chat,
    &app_terminal,
    &app_logger,
    &app_usbdrive,
    &app_files,
    &app_settings,
    &app_help,
};
const int app_count = COUNT(app_list);
