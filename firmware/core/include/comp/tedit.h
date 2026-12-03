/* Text editing engine: a gap buffer with soft word wrap, selection, clipboard, undo and find.
 * Used by Write, Notes and the mail composer. The caller provides the memory (no malloc). */
#ifndef COMP_TEDIT_H
#define COMP_TEDIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TE_UNDO 128

typedef struct {
    uint8_t kind;      /* 1 insert, 2 delete */
    uint8_t group;     /* consecutive typing is undone together */
    uint32_t pos;
    uint32_t len;
    uint32_t data;     /* offset of deleted text in the undo text ring */
} te_op_t;

typedef struct {
    char *buf;         /* [0, gap) text, [gap_end, cap) text */
    size_t cap, gap, gap_end;
    size_t cur;        /* cursor (logical index) */
    size_t anchor;     /* selection anchor; == cur means no selection */
    bool selecting;
    size_t top;        /* first visible character (start of a visual line) */
    int want_col;      /* column kept while moving up/down */
    int width;         /* wrap width of the last draw */
    int height;
    int hscroll;       /* first visible column when wrap is off */
    bool wrap;
    bool overwrite;
    bool modified;
    bool readonly;
    /* undo */
    te_op_t ops[TE_UNDO];
    int nops, op_head;
    char utext[8192];
    uint32_t utext_head;
    uint8_t group;
    bool last_was_typing;
} tedit_t;

void te_init(tedit_t *t, char *mem, size_t cap);
void te_set_text(tedit_t *t, const char *text, size_t len);   /* resets undo, cursor at start */
long te_load(tedit_t *t, const char *path);   /* reads a file into the buffer: length, or -1; a file
                                                 of cap - 1 bytes or more was cut short */
size_t te_len(const tedit_t *t);
char te_at(const tedit_t *t, size_t i);
size_t te_copy(const tedit_t *t, size_t start, size_t n, char *out);  /* returns bytes copied */
const char *te_text(tedit_t *t);     /* moves the gap to the end and returns the whole text (NUL added) */

bool te_insert(tedit_t *t, const char *s, size_t n);   /* at the cursor, replacing a selection */
void te_delete(tedit_t *t, size_t pos, size_t n);
bool te_key(tedit_t *t, int key);    /* editing and movement keys; false if not handled */
void te_draw(tedit_t *t, int x, int y, int w, int h, bool focus);
void te_goto(tedit_t *t, size_t pos);
void te_goto_line(tedit_t *t, int line);    /* 1-based hard line */
void te_line_col(const tedit_t *t, int *line, int *col);
bool te_has_selection(const tedit_t *t);
void te_selection(const tedit_t *t, size_t *start, size_t *end);
void te_select_all(tedit_t *t);
bool te_find(tedit_t *t, const char *needle, bool from_start);   /* case-insensitive, selects the match */
int te_replace_all(tedit_t *t, const char *needle, const char *with);
bool te_undo(tedit_t *t);
int te_words(const tedit_t *t);
int te_lines(const tedit_t *t);

#endif
