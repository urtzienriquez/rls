// Installed packages and what they export, cached on disk per package version
// (~/.cache/rls/pkgs/<pkg>_<version>_<build hash>.v2.idx). The worker R builds a missing index once; after
// that, no R is needed.
#define _GNU_SOURCE
#include "rls.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static Map installed; // name -> Package*
static char cache_dir[4096];
static char *libpaths;      // one per line
static double scanned_at;

static const char *defaults[] = {"stats", "graphics", "grDevices", "utils", "datasets", "methods", "base", NULL};

void index_init(void) {
  const char *xdg = getenv("XDG_CACHE_HOME");
  if (xdg && *xdg) snprintf(cache_dir, sizeof cache_dir, "%s/rls/pkgs", xdg);
  else snprintf(cache_dir, sizeof cache_dir, "%s/.cache/rls/pkgs", getenv("HOME") ? getenv("HOME") : "/tmp");
  mkdirs(cache_dir);
  // the libraries the worker found last time: packages are known before it starts
  char path[4200];
  snprintf(path, sizeof path, "%s/libpaths", cache_dir);
  char *text = file_read(path, NULL);
  if (text) {
    index_set_libpaths(text);
    free(text);
  }
}

// "Field: value" of a DESCRIPTION (continuation lines joined); malloc'd or NULL
static char *dcf_field(const char *text, const char *fieldname) {
  size_t fl = strlen(fieldname);
  for (const char *p = text; p && *p;) {
    if (!strncmp(p, fieldname, fl) && p[fl] == ':') {
      p += fl + 1;
      Str b = {0};
      for (;;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        while (n && (*p == ' ' || *p == '\t')) {
          p++;
          n--;
        }
        if (b.len) str_ch(&b, ' ');
        str_add(&b, p, n);
        if (!e || (e[1] != ' ' && e[1] != '\t')) break;
        p = e + 1;
      }
      while (b.len && (b.s[b.len - 1] == ' ' || b.s[b.len - 1] == '\r')) b.s[--b.len] = 0;
      return str_take(&b);
    }
    p = strchr(p, '\n');
    if (p) p++;
  }
  return NULL;
}

// Packages are never freed (callers hold them while a rescan may happen): a rescan updates them
// in place, and marks the ones gone as removed.

static void scan_lib(Map *found, const char *lib) {
  DIR *dp = opendir(lib);
  if (!dp) return;
  struct dirent *e;
  while ((e = readdir(dp))) {
    if (e->d_name[0] == '.' || map_get(found, e->d_name)) continue; // (the first library wins)
    char path[4600];
    snprintf(path, sizeof path, "%s/%s/DESCRIPTION", lib, e->d_name);
    char *text = file_read(path, NULL);
    if (!text) continue;
    char *built = dcf_field(text, "Built");
    if (!built) { // (not an installed package: a source directory)
      free(text);
      continue;
    }
    Package *p = calloc(1, sizeof *p);
    p->name = strdup(e->d_name);
    p->lib = strdup(lib);
    p->built = built;
    p->version = dcf_field(text, "Version");
    if (!p->version) p->version = strdup("0");
    p->title = dcf_field(text, "Title");
    free(text);
    map_put(found, p->name, p);
  }
  closedir(dp);
}

static void free_exports(Package *p) {
  for (int i = 0; i < p->nexports; i++) {
    free(p->exports[i].name);
    free(p->exports[i].sig);
    free(p->exports[i].cls);
  }
  free(p->exports);
  p->exports = NULL;
  p->nexports = 0;
  map_clear(&p->by_name, NULL);
  p->loaded = false;
}

static void free_package(void *v) {
  Package *p = v;
  if (!p) return;
  free_exports(p);
  free(p->name);
  free(p->lib);
  free(p->version);
  free(p->title);
  free(p->built);
  free(p);
}

static void take(char **dst, char **src) {
  free(*dst);
  *dst = *src;
  *src = NULL;
}

// the libraries, scanned again: packages updated in place (their index dropped if reinstalled)
static void refresh(void) {
  Map found = {0};
  char *copy = strdup(libpaths ? libpaths : "");
  for (char *save, *l = strtok_r(copy, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) scan_lib(&found, l);
  free(copy);
  for (size_t i = 0; i < installed.cap; i++) { // (gone)
    if (!installed.keys[i]) continue;
    Package *p = installed.vals[i];
    if (!p->removed && !map_get(&found, p->name)) {
      p->removed = true;
      free_exports(p);
    }
  }
  for (size_t i = 0; i < found.cap; i++) {
    if (!found.keys[i]) continue;
    Package *now = found.vals[i], *was = map_get(&installed, now->name);
    if (!was) {
      map_put(&installed, now->name, now);
      found.vals[i] = NULL;
      continue;
    }
    bool same = !was->removed && !strcmp(was->version, now->version) && !strcmp(was->built, now->built);
    if (!same) {
      free_exports(was);
      was->requested = false;
      was->failed_at = 0;
    }
    was->removed = false;
    take(&was->version, &now->version);
    take(&was->built, &now->built);
    take(&was->lib, &now->lib);
    take(&was->title, &now->title);
  }
  map_clear(&found, free_package);
  scanned_at = now_ms();
}

void index_set_libpaths(const char *lines) {
  char path[4200];
  snprintf(path, sizeof path, "%s/libpaths", cache_dir);
  char *old = file_read(path, NULL);
  if (!old || strcmp(old, lines) != 0) file_write_atomic(path, lines, strlen(lines));
  bool same = old && !strcmp(old, lines) && installed.n > 0;
  free(old);
  if (same) return; // (already scanned, at startup)
  free(libpaths);
  libpaths = strdup(lines);
  refresh();
  rlog("%zu installed packages", installed.n);
}

// packages installed or updated meanwhile: look again (cheap: a DESCRIPTION per package)
static void rescan(void) {
  if (!libpaths || now_ms() - scanned_at < 10000) return;
  refresh();
}

bool index_libraries_known(void) { return installed.n > 0; }

Package *index_package(const char *name) {
  Package *p = map_get(&installed, name);
  if (!p || p->removed) {
    rescan();
    p = map_get(&installed, name);
  }
  return p && !p->removed ? p : NULL;
}

static void cache_path(const Package *p, char *buf, size_t n) {
  // (v2: balanced signatures; the build stamp: a reinstall at the same version is indexed again)
  unsigned h = 5381;
  for (const char *c = p->built ? p->built : ""; *c; c++) h = h * 33 + (unsigned char)*c;
  snprintf(buf, n, "%s/%s_%s_%08x.v2.idx", cache_dir, p->name, p->version, h);
}

// lines: name \t kind (f/d/o) \t signature \t class
static void load_text(Package *p, const char *text) {
  free_exports(p);
  int cap = 0;
  for (const char *l = text; *l;) {
    const char *e = strchr(l, '\n');
    size_t n = e ? (size_t)(e - l) : strlen(l);
    char *line = xstrndup(l, n);
    char *f[4] = {0};
    char *s = line;
    for (int i = 0; i < 4; i++) {
      f[i] = s;
      char *t = s ? strchr(s, '\t') : NULL;
      if (t) {
        *t = 0;
        s = t + 1;
      } else {
        s = NULL;
      }
    }
    if (f[0] && *f[0]) {
      GROW(p->exports, p->nexports, cap);
      Export *x = &p->exports[p->nexports++];
      x->name = strdup(f[0]);
      x->kind = f[1] && f[1][0] == 'f' ? EXP_FUNCTION : f[1] && f[1][0] == 'd' ? EXP_DATA : EXP_OTHER;
      x->sig = f[2] && *f[2] ? strdup(f[2]) : NULL;
      x->cls = f[3] && *f[3] ? strdup(f[3]) : NULL;
    }
    free(line);
    if (!e) break;
    l = e + 1;
  }
  for (int i = 0; i < p->nexports; i++) map_put(&p->by_name, p->exports[i].name, &p->exports[i]);
  p->loaded = true;
}

static void on_index(void *ud, bool ok, const char *result) {
  char *name = ud;
  if (ok) index_received(name, result);
  else {
    rlog("indexing %s failed: %s", name, result ? result : "");
    Package *p = index_package(name);
    if (p) { // (try again, but not before a minute)
      p->requested = false;
      p->failed_at = now_ms();
    }
  }
  free(name);
}

// the open documents' diagnostics, once the indexes asked for have arrived
static bool refresh_due;
static void refresh_later(void) { refresh_due = true; }
void index_tick(void) {
  if (!refresh_due) return;
  bool waiting = false;
  for (size_t i = 0; i < installed.cap && !waiting; i++)
    if (installed.keys && installed.keys[i]) {
      Package *p = installed.vals[i];
      waiting = p && p->requested && !p->loaded && !p->removed;
    }
  if (waiting) return;
  refresh_due = false;
  diagnostics_refresh_open();
}

bool index_ensure(Package *p) {
  if (!p) return false;
  if (p->loaded) return true;
  char path[4600];
  cache_path(p, path, sizeof path);
  char *text = file_read(path, NULL);
  if (text) {
    load_text(p, text);
    free(text);
    return true;
  }
  if (!p->requested && worker_alive() && (p->failed_at == 0 || now_ms() - p->failed_at > 60000)) {
    p->requested = true;
    const char *args[] = {p->name};
    worker_call("pkg_index", args, 1, 120000, on_index, strdup(p->name));
  }
  return false;
}

static void refresh_later(void);
void index_received(const char *name, const char *data) {
  refresh_later();
  Package *p = index_package(name);
  if (!p) return;
  char path[4600];
  cache_path(p, path, sizeof path);
  file_write_atomic(path, data, strlen(data));
  load_text(p, data);
  rlog("indexed %s %s: %d exports", p->name, p->version, p->nexports);
}

const Export *index_find(const char *pkg, const char *name) {
  Package *p = index_package(pkg);
  if (!p || !index_ensure(p)) return NULL;
  return map_get(&p->by_name, name);
}

void index_foreach_installed(void (*fn)(Package *, void *), void *ud) {
  for (size_t i = 0; i < installed.cap; i++)
    if (installed.keys[i] && !((Package *)installed.vals[i])->removed) fn(installed.vals[i], ud);
}

static int add_pkg(Package **out, int n, int max, const char *name) {
  if (n >= max) return n;
  Package *p = index_package(name);
  if (!p) return n;
  for (int i = 0; i < n; i++)
    if (out[i] == p) return n;
  out[n++] = p;
  return n;
}

typedef struct {
  Package **out;
  int n, max;
} Att;

static void open_doc_libs(Doc *d, void *ud) {
  Att *a = ud;
  if (!d->open) return;
  for (int i = d->an->nlibs - 1; i >= 0; i--) a->n = add_pkg(a->out, a->n, a->max, d->an->libs[i]);
}

int index_attached(const Doc *d, Package **out, int max) {
  int n = 0;
  if (now_ms() - scanned_at > 60000) rescan();
  // what this document attaches (the last library() call first), then the console's search(),
  // then the other open documents', then R's defaults
  if (d)
    for (int i = d->an->nlibs - 1; i >= 0; i--) n = add_pkg(out, n, max, d->an->libs[i]);
  const Project *proj = project_of(d); // (a package's own code: what it imports)
  for (int i = 0; proj && i < proj->nattached; i++) n = add_pkg(out, n, max, proj->attached[i]);
  char **search;
  int ns = console_search(&search);
  for (int i = 0; i < ns; i++) n = add_pkg(out, n, max, search[i]);
  Att a = {out, n, max};
  doc_foreach(open_doc_libs, &a);
  n = a.n;
  for (int i = 0; defaults[i]; i++) n = add_pkg(out, n, max, defaults[i]);
  return n;
}
