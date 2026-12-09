// Console snapshots: what the user's own R sessions have (written by R/console.R after each
// command, to $XDG_RUNTIME_DIR/rls/$RLS_ID/console-<pid>.snap). Read when they change; the
// newest console wins.
#define _GNU_SOURCE
#include "rls.h"

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
  char **v;
  int n;
} Names;

typedef struct {
  int pid;
  long long mtime;
  CObj *objs;
  int nobjs;
  Map by_name; // -> CObj*
  Map names;   // path -> Names*
  char **search;
  int nsearch;
  bool seen;
} Console;

static char dir[4096];
static Console **consoles; // newest first
static int nconsoles, cconsoles;
static double last_refresh = -1e9;

void console_init(void) {
  const char *id = getenv("RLS_ID");
  if (!id || !*id) {
    dir[0] = 0;
    return;
  }
  const char *base = getenv("XDG_RUNTIME_DIR");
  if (base && *base) snprintf(dir, sizeof dir, "%s/rls/%s", base, id);
  else snprintf(dir, sizeof dir, "/tmp/rls-%s/rls/%s", getenv("USER") ? getenv("USER") : "user", id);
  rlog("console snapshots: %s", dir);
}

static void free_names(void *v) {
  Names *n = v;
  for (int i = 0; i < n->n; i++) free(n->v[i]);
  free(n->v);
  free(n);
}

static void console_clear(Console *c) {
  for (int i = 0; i < c->nobjs; i++) {
    free(c->objs[i].name);
    free(c->objs[i].cls);
    free(c->objs[i].summary);
    free(c->objs[i].sig);
  }
  free(c->objs);
  c->objs = NULL;
  c->nobjs = 0;
  map_clear(&c->by_name, NULL);
  map_clear(&c->names, free_names);
  for (int i = 0; i < c->nsearch; i++) free(c->search[i]);
  free(c->search);
  c->search = NULL;
  c->nsearch = 0;
}

// splits a line on tabs (in place)
static int fields(char *line, char **f, int max) {
  int n = 0;
  while (n < max) {
    f[n++] = line;
    char *t = strchr(line, '\t');
    if (!t) break;
    *t = 0;
    line = t + 1;
  }
  return n;
}

static void load(Console *c, const char *path) {
  char *text = file_read(path, NULL);
  if (!text) return;
  if (!starts_with(text, "rls-snapshot 1")) {
    free(text);
    return;
  }
  console_clear(c);
  int cobjs = 0;
  for (char *save, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    if (starts_with(line, "obj\t")) {
      char *f[6] = {0};
      int n = fields(line, f, 6);
      if (n < 4) continue;
      GROW(c->objs, c->nobjs, cobjs);
      CObj *o = &c->objs[c->nobjs++];
      o->name = strdup(f[1]);
      o->cls = strdup(f[2]);
      o->summary = strdup(f[3]);
      o->is_fun = n > 4 && f[4][0] == '1';
      o->sig = n > 5 && *f[5] ? strdup(f[5]) : NULL;
    } else if (starts_with(line, "names\t") || starts_with(line, "search\t")) {
      bool search = line[0] == 's';
      char *rest = strchr(line, '\t') + 1;
      int cap = 0;
      Names *nm = calloc(1, sizeof *nm);
      char *path_name = NULL;
      for (char *s2, *f = strtok_r(rest, "\t", &s2); f; f = strtok_r(NULL, "\t", &s2)) {
        if (!search && !path_name) {
          path_name = f;
          continue;
        }
        GROW(nm->v, nm->n, cap);
        nm->v[nm->n++] = strdup(f);
      }
      if (search) { // (a repeated line: the last one counts)
        for (int k = 0; k < c->nsearch; k++) free(c->search[k]);
        free(c->search);
        c->search = nm->v;
        c->nsearch = nm->n;
        free(nm);
      } else if (path_name) {
        Names *was = map_get(&c->names, path_name);
        if (was) free_names(was);
        map_put(&c->names, path_name, nm);
      } else {
        free_names(nm);
      }
    }
  }
  for (int i = 0; i < c->nobjs; i++) map_put(&c->by_name, c->objs[i].name, &c->objs[i]);
  free(text);
}

static int by_mtime(const void *a, const void *b) {
  const Console *x = *(Console *const *)a, *y = *(Console *const *)b;
  return x->mtime < y->mtime ? 1 : x->mtime > y->mtime ? -1 : 0;
}

void console_refresh(void) {
  if (!dir[0]) return;
  double now = now_ms();
  if (now - last_refresh < 150) return;
  last_refresh = now;
  for (int i = 0; i < nconsoles; i++) consoles[i]->seen = false;
  DIR *dp = opendir(dir);
  if (dp) {
    struct dirent *e;
    while ((e = readdir(dp))) {
      int pid;
      char tail[16] = "";
      if (sscanf(e->d_name, "console-%d.%15s", &pid, tail) != 2 || strcmp(tail, "snap") != 0) continue;
      char path[4400];
      snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
      if (kill(pid, 0) != 0 && errno == ESRCH) { // (that R is gone)
        unlink(path);
        continue;
      }
      long long m = file_mtime_ns(path);
      Console *c = NULL;
      for (int i = 0; i < nconsoles; i++)
        if (consoles[i]->pid == pid) c = consoles[i];
      if (!c) {
        c = calloc(1, sizeof *c);
        c->pid = pid;
        c->mtime = -1;
        GROW(consoles, nconsoles, cconsoles);
        consoles[nconsoles++] = c;
      }
      c->seen = true;
      if (m != c->mtime) {
        load(c, path);
        c->mtime = m;
      }
    }
    closedir(dp);
  }
  for (int i = 0; i < nconsoles;) {
    if (consoles[i]->seen) {
      i++;
      continue;
    }
    console_clear(consoles[i]);
    free(consoles[i]);
    consoles[i] = consoles[--nconsoles];
  }
  if (nconsoles > 1) qsort(consoles, (size_t)nconsoles, sizeof *consoles, by_mtime);
}

const CObj *console_find(const char *name) {
  for (int i = 0; i < nconsoles; i++) {
    CObj *o = map_get(&consoles[i]->by_name, name);
    if (o) return o;
  }
  return NULL;
}

void console_foreach(void (*fn)(const CObj *, void *), void *ud) {
  for (int i = 0; i < nconsoles; i++)
    for (int k = 0; k < consoles[i]->nobjs; k++) {
      const CObj *o = &consoles[i]->objs[k];
      if (i > 0 && console_find(o->name) != o) continue; // (shadowed by a newer console)
      fn(o, ud);
    }
}

int console_names(const char *path, char ***out) {
  for (int i = 0; i < nconsoles; i++) {
    Names *n = map_get(&consoles[i]->names, path);
    if (n) {
      *out = n->v;
      return n->n;
    }
  }
  *out = NULL;
  return 0;
}

int console_search(char ***out) {
  for (int i = 0; i < nconsoles; i++)
    if (consoles[i]->nsearch) {
      *out = consoles[i]->search;
      return consoles[i]->nsearch;
    }
  *out = NULL;
  return 0;
}
