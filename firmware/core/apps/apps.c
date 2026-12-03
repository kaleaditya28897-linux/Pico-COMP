/* App registry: launcher order. */
#include "comp/app.h"
#include "comp/util.h"

extern const app_t app_menu, app_help;

const app_t *const app_list[] = {
    &app_menu,
    &app_help,
};
const int app_count = COUNT(app_list);
