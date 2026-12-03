/* Streaming JSON parser (RFC 8259); see json.h. */
#include "comp/json.h"

#include <stdio.h>
#include <string.h>

enum { S_VALUE, S_AFTER, S_STRING, S_SCALAR, S_DONE };
/* what S_AFTER expects next */
enum { A_KEY_OR_END, A_KEY, A_COLON, A_COMMA_OR_END, A_VALUE_OR_END };

void json_init(json_t *j)
{
    json_t keep = *j;
    memset(j, 0, sizeof *j);
    j->on_value = keep.on_value;
    j->on_open = keep.on_open;
    j->on_close = keep.on_close;
    j->ctx = keep.ctx;
    j->val = keep.val;
    j->val_cap = keep.val_cap;
    j->st = S_VALUE;
}

bool json_done(const json_t *j) { return j->st == S_DONE && !j->error; }

static bool reported(const json_t *j) { return j->depth <= JSON_DEPTH; }
static bool top_is_array(const json_t *j) { return j->depth && (j->arrays >> (j->depth - 1) & 1); }

const char *json_key(const json_t *j, int i)
{
    if (i < 0 || i >= j->depth || i >= JSON_DEPTH || j->frame[i].array)
        return "";
    return j->frame[i].key;
}

bool json_path_is(const json_t *j, const char *pat)
{
    if (!reported(j))
        return false;
    int i = 0;
    while (*pat) {
        const char *e = strchr(pat, '.');
        size_t n = e ? (size_t)(e - pat) : strlen(pat);
        if (i >= j->depth)
            return false;
        if (n == 1 && *pat == '#') {
            if (!j->frame[i].array)
                return false;
        } else if (j->frame[i].array)
            return false;
        else if (!(n == 1 && *pat == '*') && (strlen(j->frame[i].key) != n || memcmp(j->frame[i].key, pat, n)))
            return false;
        i++;
        pat += n;
        if (*pat == '.')
            pat++;
    }
    return i == j->depth;
}

static void put(json_t *j, char c)
{
    size_t cap = j->in_key ? JSON_KEY_MAX : j->val_cap;
    if (j->vlen + 1 < cap)
        j->val[j->vlen++] = c;
    else
        j->val_cut = true;
}

static void put_cp(json_t *j, unsigned cp)
{
    if (cp < 0x80)
        put(j, (char)cp);
    else if (cp < 0x800) {
        put(j, (char)(0xC0 | cp >> 6));
        put(j, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        put(j, (char)(0xE0 | cp >> 12));
        put(j, (char)(0x80 | (cp >> 6 & 0x3F)));
        put(j, (char)(0x80 | (cp & 0x3F)));
    } else {
        put(j, (char)(0xF0 | cp >> 18));
        put(j, (char)(0x80 | (cp >> 12 & 0x3F)));
        put(j, (char)(0x80 | (cp >> 6 & 0x3F)));
        put(j, (char)(0x80 | (cp & 0x3F)));
    }
}

/* a value is complete: the container wants a comma or its end; at the top level, the end */
static void value_done(json_t *j)
{
    j->st = j->depth ? S_AFTER : S_DONE;
    j->after = A_COMMA_OR_END;
}

static void emit(json_t *j, json_type_t t)
{
    j->val[j->vlen] = 0;
    if (j->on_value && reported(j))
        j->on_value(j, t, j->val, j->vlen);
    value_done(j);
}

static bool open_container(json_t *j, bool array)
{
    if (j->depth >= JSON_NEST)
        return false;
    if (array)
        j->arrays |= 1ULL << j->depth;
    else
        j->arrays &= ~(1ULL << j->depth);
    if (j->depth < JSON_DEPTH) {
        j->frame[j->depth].array = array;
        j->frame[j->depth].index = 0;
        j->frame[j->depth].key[0] = 0;
    }
    j->depth++;
    if (j->on_open && reported(j))
        j->on_open(j, array);
    j->st = S_AFTER;
    j->after = array ? A_VALUE_OR_END : A_KEY_OR_END;
    return true;
}

static bool close_container(json_t *j, bool array)
{
    if (!j->depth || top_is_array(j) != array)
        return false;
    if (j->on_close && reported(j))
        j->on_close(j, array);
    j->depth--;
    value_done(j);
    return true;
}

static void start_token(json_t *j, int st, bool key)
{
    j->vlen = 0;
    j->val_cut = false;
    j->in_key = key;
    j->esc = false;
    j->uni_left = 0;
    j->hi_surrogate = 0;
    j->st = st;
}

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static bool feed1(json_t *j, char c)
{
    switch (j->st) {
    case S_DONE:
        return is_space(c);
    case S_STRING:
        if (j->uni_left) {
            int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (v < 0)
                return false;
            j->uni = j->uni << 4 | (unsigned)v;
            if (--j->uni_left == 0) {
                if (j->uni >= 0xD800 && j->uni < 0xDC00)
                    j->hi_surrogate = j->uni;
                else if (j->uni >= 0xDC00 && j->uni < 0xE000) {
                    if (j->hi_surrogate)
                        put_cp(j, 0x10000 + ((j->hi_surrogate - 0xD800) << 10) + (j->uni - 0xDC00));
                    else
                        put_cp(j, 0xFFFD);
                    j->hi_surrogate = 0;
                } else
                    put_cp(j, j->uni);
            }
            return true;
        }
        if (j->esc) {
            j->esc = false;
            switch (c) {
            case 'n': put(j, '\n'); break;
            case 't': put(j, '\t'); break;
            case 'r': put(j, '\r'); break;
            case 'b': put(j, '\b'); break;
            case 'f': put(j, '\f'); break;
            case 'u': j->uni_left = 4; j->uni = 0; break;
            case '"': case '\\': case '/': put(j, c); break;
            default: return false;
            }
            return true;
        }
        if (c == '\\') {
            j->esc = true;
            return true;
        }
        if (c == '"') {
            if (j->in_key) {
                j->val[j->vlen] = 0;
                if (reported(j))
                    memcpy(j->frame[j->depth - 1].key, j->val, j->vlen + 1);
                j->in_key = false;
                j->st = S_AFTER;
                j->after = A_COLON;
            } else
                emit(j, JSON_STRING);
            return true;
        }
        if ((unsigned char)c < 0x20)
            return false;
        put(j, c);
        return true;
    case S_SCALAR:
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '-' || c == '+' || c == '.' || c == 'E') {
            put(j, c);
            return true;
        }
        j->val[j->vlen] = 0;
        if (!strcmp(j->val, "true"))
            emit(j, JSON_TRUE);
        else if (!strcmp(j->val, "false"))
            emit(j, JSON_FALSE);
        else if (!strcmp(j->val, "null"))
            emit(j, JSON_NULL);
        else if (j->val[0] == '-' || (j->val[0] >= '0' && j->val[0] <= '9'))
            emit(j, JSON_NUMBER);
        else
            return false;
        return feed1(j, c);                     /* the character after the scalar */
    case S_AFTER:
        if (is_space(c))
            return true;
        switch (j->after) {
        case A_COLON:
            if (c != ':')
                return false;
            j->st = S_VALUE;
            return true;
        case A_KEY_OR_END:
            if (c == '}')
                return close_container(j, false);
            /* fall through */
        case A_KEY:
            if (c != '"')
                return false;
            start_token(j, S_STRING, true);
            return true;
        case A_VALUE_OR_END:
            if (c == ']')
                return close_container(j, true);
            j->st = S_VALUE;
            return feed1(j, c);
        case A_COMMA_OR_END:
            if (c == '}' || c == ']')
                return close_container(j, c == ']');
            if (c != ',')
                return false;
            if (top_is_array(j)) {
                if (reported(j))
                    j->frame[j->depth - 1].index++;
                j->st = S_VALUE;
            } else
                j->after = A_KEY;
            return true;
        }
        return false;
    }
    /* S_VALUE */
    if (is_space(c))
        return true;
    if (c == '{' || c == '[')
        return open_container(j, c == '[');
    if (c == '"') {
        start_token(j, S_STRING, false);
        return true;
    }
    if (c == '-' || (c >= '0' && c <= '9') || c == 't' || c == 'f' || c == 'n') {
        start_token(j, S_SCALAR, false);
        put(j, c);
        return true;
    }
    return false;
}

bool json_feed(json_t *j, const char *data, size_t n)
{
    for (size_t i = 0; i < n && !j->error; i++)
        if (!feed1(j, data[i]))
            j->error = true;
    return !j->error;
}

bool json_quote(const char *s, char *out, size_t n)
{
    size_t o = 0;
    if (n < 3)
        return false;
    out[o++] = '"';
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        char e[8];
        const char *add = e;
        if (c == '"')
            add = "\\\"";
        else if (c == '\\')
            add = "\\\\";
        else if (c == '\n')
            add = "\\n";
        else if (c == '\r')
            add = "\\r";
        else if (c == '\t')
            add = "\\t";
        else if (c == '\b')
            add = "\\b";
        else if (c == '\f')
            add = "\\f";
        else if (c < 0x20)
            snprintf(e, sizeof e, "\\u%04x", c);
        else {
            e[0] = (char)c;
            e[1] = 0;
        }
        size_t l = strlen(add);
        if (o + l + 2 > n)
            return false;
        memcpy(out + o, add, l);
        o += l;
    }
    out[o++] = '"';
    out[o] = 0;
    return true;
}
