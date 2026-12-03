/* The streaming JSON parser: values with their paths, any split of the input, escapes and surrogate
 * pairs, long values cut, nesting deeper than the kept path, and malformed input refused. */
#include <stdio.h>
#include <string.h>

#include "comp/json.h"
#include "test.h"

static char seen[4096];

static void path(json_t *j, char *out, size_t n)
{
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < j->depth && i < JSON_DEPTH; i++)
        o += (size_t)snprintf(out + o, n - o, i ? ".%s" : "%s", j->frame[i].array ? "#" : j->frame[i].key);
    if (j->depth && j->frame[j->depth - 1].array)
        snprintf(out + o, n - o, "%d", j->frame[j->depth - 1].index);
}

static void on_value(json_t *j, json_type_t t, const char *v, size_t len)
{
    char p[200];
    path(j, p, sizeof p);
    size_t o = strlen(seen);
    snprintf(seen + o, sizeof seen - o, "%s=%d:%s%s|", p, (int)t, v, j->val_cut ? "+" : "");
    (void)len;
}

static int opens, closes;
static void on_open(json_t *j, bool a) { (void)j; (void)a; opens++; }
static void on_close(json_t *j, bool a) { (void)j; (void)a; closes++; }

static bool parse(const char *text, size_t step)
{
    static json_t j;
    static char val[JSON_VAL_MAX];
    j.val = val;
    j.val_cap = sizeof val;
    j.on_value = on_value;
    j.on_open = on_open;
    j.on_close = on_close;
    json_init(&j);
    seen[0] = 0;
    opens = closes = 0;
    size_t n = strlen(text);
    for (size_t i = 0; i < n; i += step)
        json_feed(&j, text + i, i + step > n ? n - i : step);
    return json_done(&j);
}

TEST(json_stream)
{
    const char *doc = "{\"a\": 1, \"b\": [true, false, null, -2.5e3, \"x\"], \"c\": {\"d\": \"caf\\u00e9 \\ud83d\\ude00 \\\"q\\\" \\n/\"},"
                      " \"e\": [], \"f\": {}, \"g\": [[1], {\"h\": 2}]}";
    const char *want = "a=1:1|b.#0=2:true|b.#1=3:false|b.#2=4:null|b.#3=1:-2.5e3|b.#4=0:x|c.d=0:caf\xc3\xa9 \xf0\x9f\x98\x80 \"q\" \n/|"
                       "g.#.#0=1:1|g.#.h=1:2|";
    for (size_t step = 1; step <= 7; step++) {
        CHECK(parse(doc, step));
        CHECK(!strcmp(seen, want));
        if (strcmp(seen, want))
            printf("    step %zu: %s\n", step, seen);
    }
    CHECK(opens == 8 && closes == 8);
    /* a bare top-level value, and whitespace after it */
    CHECK(parse(" 42 ", 1) && !strcmp(seen, "=1:42|"));
    CHECK(parse("\"s\"\n", 2) && !strcmp(seen, "=0:s|"));
}

TEST(json_limits_and_errors)
{
    /* a value longer than JSON_VAL_MAX is cut and says so */
    static char big[JSON_VAL_MAX + 200];
    strcpy(big, "{\"k\":\"");
    size_t o = strlen(big);
    memset(big + o, 'y', JSON_VAL_MAX + 50);
    strcpy(big + o + JSON_VAL_MAX + 50, "\",\"n\":1}");
    CHECK(parse(big, 13));
    CHECK(strstr(seen, "y+|n=1:1|") != NULL);
    /* deeper than the kept path: parsed, nothing inside reported, the rest still right */
    char deep[400] = "{\"x\":";
    for (int i = 0; i < JSON_DEPTH + 4; i++)
        strcat(deep, "{\"k\":");
    strcat(deep, "1");
    for (int i = 0; i < JSON_DEPTH + 4; i++)
        strcat(deep, "}");
    strcat(deep, ",\"after\":[{\"a\":{\"b\":2}}, 3]}");
    CHECK(parse(deep, 3));
    CHECK(!strcmp(seen, "after.#.a.b=1:2|after.#1=1:3|"));
    if (strcmp(seen, "after.#.a.b=1:2|after.#1=1:3|"))
        printf("    %s\n", seen);
    /* deeper than JSON_NEST: refused */
    char *nest = big;
    nest[0] = 0;
    for (int i = 0; i < JSON_NEST + 1; i++)
        strcat(nest, "[");
    CHECK(!parse(nest, 5));
    /* malformed */
    const char *bad[] = {"{\"a\" 1}", "{\"a\":1,}", "[1 2]", "{\"a\":tru}", "[\"\\x\"]", "{\"a\":1]", "[1]]", "{1:2}",
                         "[\"a\nb\"]", "", "{\"a\":"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(!parse(bad[i], 1));
        if (parse(bad[i], 1))
            printf("    accepted: %s\n", bad[i]);
    }
}

TEST(json_paths_and_quote)
{
    static json_t j;
    static char val[JSON_VAL_MAX];
    j.val = val;
    j.val_cap = sizeof val;
    json_init(&j);
    const char *doc = "{\"rooms\":{\"join\":{\"!r:s\":{\"timeline\":{\"events\":[{\"content\":{\"body\":\"hi\"";
    json_feed(&j, doc, strlen(doc));
    CHECK(json_path_is(&j, "rooms.join.*.timeline.events.#.content.body"));
    CHECK(!json_path_is(&j, "rooms.join.*.timeline.events.#.content"));
    CHECK(!json_path_is(&j, "rooms.leave.*.timeline.events.#.content.body"));
    CHECK(!strcmp(json_key(&j, 2), "!r:s") && !strcmp(json_key(&j, 5), ""));
    char out[64];
    CHECK(json_quote("a\"b\\c\n\x01\xc3\xa9", out, sizeof out) && !strcmp(out, "\"a\\\"b\\\\c\\n\\u0001\xc3\xa9\""));
    CHECK(!json_quote("too long for this", out, 10));
}
