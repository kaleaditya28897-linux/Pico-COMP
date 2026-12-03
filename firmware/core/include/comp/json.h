/* A streaming JSON parser: feed it bytes as they arrive, in any pieces, and it calls back for every
 * scalar value with the path that leads to it. Nothing of the document is kept but the path, so a
 * response of any size (a Matrix /sync) parses in about 2 KB. Strings are UTF-8, with escapes
 * (\uXXXX, surrogate pairs) decoded; the caller gives the value buffer (val, val_cap; JSON_VAL_MAX is
 * the usual size), and longer values are cut (val_cut says so).
 *
 * The path: frames 0..depth-1, one per open container. frame[i].key is the key (objects) or
 * frame[i].index (arrays) of the item being parsed inside container i. Containers nest up to
 * JSON_NEST deep; past JSON_DEPTH levels they are parsed but nothing inside them is reported. */
#ifndef COMP_JSON_H
#define COMP_JSON_H

#include <stdbool.h>
#include <stddef.h>

#define JSON_DEPTH 16
#define JSON_NEST 64
#define JSON_KEY_MAX 96
#define JSON_VAL_MAX 1100

typedef enum { JSON_STRING, JSON_NUMBER, JSON_TRUE, JSON_FALSE, JSON_NULL } json_type_t;

typedef struct json json_t;
struct json {
    /* called for each scalar (val / val_len, NUL-terminated) */
    void (*on_value)(json_t *j, json_type_t type, const char *val, size_t len);
    /* a container opened (its frame is frame[depth-1]) / is about to close */
    void (*on_open)(json_t *j, bool array);
    void (*on_close)(json_t *j, bool array);
    void *ctx;

    int depth;                     /* open containers (frames kept for the first JSON_DEPTH) */
    struct {
        bool array;
        int index;
        char key[JSON_KEY_MAX];
    } frame[JSON_DEPTH];
    char *val;                     /* set by the caller before json_init: val_cap bytes, >= JSON_KEY_MAX */
    size_t val_cap;
    size_t vlen;
    bool val_cut;
    bool error;

    /* private */
    int st, after;
    bool in_key, esc;
    int uni_left;
    unsigned uni, hi_surrogate;
    unsigned long long arrays;     /* bit i: container i is an array */
};

void json_init(json_t *j);
bool json_feed(json_t *j, const char *data, size_t n);   /* false once the text is not JSON */
bool json_done(const json_t *j);                          /* a whole top-level value has been read */

/* the key at level i of the path ("" for array items or out of range) */
const char *json_key(const json_t *j, int i);
/* does the path match? A pattern like "rooms.join.*.timeline.events.#.content.body": "*" any key,
 * "#" any array index */
bool json_path_is(const json_t *j, const char *pattern);

/* s (UTF-8) as a JSON string, quotes included, escaped as Matrix canonical JSON wants (short escapes,
 * \u00xx for other control characters, UTF-8 as is); false if it does not fit */
bool json_quote(const char *s, char *out, size_t n);

#endif
