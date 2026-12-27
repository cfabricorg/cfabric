#ifndef CFPKG_GRAPH_H
#define CFPKG_GRAPH_H

#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

/* The native build planner owns one command-lifetime graph. Lists are
 * NULL-terminated so that an argument list can go straight to execvp. */
typedef struct {
    char **v;
    size_t n, cap;
} Words;

typedef struct Action Action;
struct Action {
    char *name;
    Words args, inputs, outputs, deps;
    Action **edges;
    size_t count;
    int visiting, selected, done, changed;
    pid_t pid;
    int exit_status; /* Windows sequential launch result (see graph.c) */
    char *depfile, *stamp;
    int archive;
    int shared; /* outputs after the real library are relative aliases */
};

typedef struct {
    Action **nodes;
    size_t count, capacity;
    char *out;
    int dry, explain, jobs;
} Plan;

void write_json_string(FILE *f, const char *s);
void die(const char *fmt, ...);
char *fmt(const char *format, ...);
void push(Words *list, char *s);
void extend(Words *list, Words other);
int contains(Words list, const char *s);
Action *lookup(Plan *plan, const char *name);
Action *producer(Plan *plan, const char *output);
Action *action(Plan *plan, char *name);
void select_action(Plan *plan, char *name);
int execute(Plan *plan);
void parent_dir(char *path);
int link_alias(char *target, char *path);

#endif
