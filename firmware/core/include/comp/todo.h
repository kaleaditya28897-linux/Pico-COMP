/* To-do items (todo.txt format), shared by To-do and Calendar. */
#ifndef COMP_TODO_H
#define COMP_TODO_H

#include <stdbool.h>
#include <stddef.h>

#define TODO_MAX 300

typedef struct {
    bool done;
    char pri;              /* 'A'..'Z' or 0 */
    char done_date[11];
    char created[11];
    char due[11];          /* from due:YYYY-MM-DD in the text */
    char text[220];
} todo_t;

bool todo_parse(const char *line, todo_t *t);
void todo_format(const todo_t *t, char *out, size_t n);
int todo_load_all(todo_t *out, int max);

#endif
