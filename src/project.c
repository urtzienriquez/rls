// R package projects: the DESCRIPTION's dependencies and the NAMESPACE's imports (re-read when
// either file changes).
#define _GNU_SOURCE
#include "rls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Map projects; // root -> Project*

// a DCF field's value (continuation lines joined); NULL if absent
static char *dcf_get(const char *text, const char *name) {
  size_t n = strlen(name);
  for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
    if (strncmp(l, name, n) != 0 || l[n] != ':') continue;
    Str b = {0};
    const char *p = l + n + 1;
    for (;;) {
      const char *e = strchr(p, '\n');
      str_add(&b, p, e ? (size_t)(e - p) : strlen(p));
      str_ch(&b, ' ');
      if (!e || (e[1] != ' ' && e[1] != '\t')) break;
      p = e + 1;
    }
    return str_take(&b);
  }
  return NULL;
}

static void add_name(char ***arr, int *n, const char *s, size_t len) {
  while (len && isspace((unsigned char)*s)) s++, len--;
  size_t k = 0;
  while (k < len && !isspace((unsigned char)s[k]) && s[k] != '(' && s[k] != '"' && s[k] != '\'') k++;
  if (!k || (k == 1 && s[0] == 'R')) return;
  for (int i = 0; i < *n; i++)
    if (strlen((*arr)[i]) == k && !strncmp((*arr)[i], s, k)) return;
  *arr = xrealloc(*arr, sizeof **arr * (size_t)(*n + 1));
  (*arr)[(*n)++] = xstrndup(s, k);
}

// "a (>= 1), b" -> a, b
static void add_list(char ***arr, int *n, const char *v) {
  if (!v) return;
  for (const char *p = v;;) {
    const char *c = strchr(p, ',');
    add_name(arr, n, p, c ? (size_t)(c - p) : strlen(p));
    if (!c) break;
    p = c + 1;
  }
}

static void free_list(char **a, int n) {
  for (int i = 0; i < n; i++) free(a[i]);
  free(a);
}

static void project_clear(Project *p) {
  free(p->name);
  free_list(p->declared, p->ndeclared);
  free_list(p->attached, p->nattached);
  p->name = NULL;
  p->declared = p->attached = NULL;
  p->ndeclared = p->nattached = 0;
}

static void load(Project *p) {
  project_clear(p);
  char *desc = file_read(p->desc_path, NULL);
  if (!desc) return;
  char *name = dcf_get(desc, "Package");
  if (name) {
    char **one = NULL;
    int k = 0;
    add_list(&one, &k, name);
    p->name = k ? strdup(one[0]) : NULL;
    free_list(one, k);
    free(name);
  }
  static const char *fields[] = {"Depends", "Imports", "LinkingTo", "Suggests", "Enhances", NULL};
  for (int i = 0; fields[i]; i++) {
    char *v = dcf_get(desc, fields[i]);
    add_list(&p->declared, &p->ndeclared, v);
    if (i < 2) add_list(&p->attached, &p->nattached, v);
    free(v);
  }
  free(desc);
  // NAMESPACE: import(pkg), importFrom(pkg, ...)
  char *ns = file_read(p->ns_path, NULL);
  for (const char *l = ns; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
    const char *q = NULL;
    if (starts_with(l, "import(")) q = l + 7;
    else if (starts_with(l, "importFrom(")) q = l + 11;
    if (!q) continue;
    while (*q == ' ' || *q == '"' || *q == '\'') q++;
    size_t k = 0;
    while (q[k] && q[k] != ',' && q[k] != ')' && q[k] != '"' && q[k] != '\'' && q[k] != '\n') k++;
    add_name(&p->attached, &p->nattached, q, k);
  }
  free(ns);
}

const Project *project_of(const Doc *d) {
  const char *root = d ? workspace_root_of(d->path) : NULL;
  if (!root) return NULL;
  Project *p = map_get(&projects, root);
  if (!p) {
    p = calloc(1, sizeof *p);
    snprintf(p->desc_path, sizeof p->desc_path, "%s/DESCRIPTION", root);
    snprintf(p->ns_path, sizeof p->ns_path, "%s/NAMESPACE", root);
    p->desc_mtime = p->ns_mtime = -2;
    map_put(&projects, root, p);
  }
  long long dm = file_mtime_ns(p->desc_path), nm = file_mtime_ns(p->ns_path);
  if (dm != p->desc_mtime || nm != p->ns_mtime) {
    p->desc_mtime = dm;
    p->ns_mtime = nm;
    load(p);
  }
  return p->name ? p : NULL;
}

bool project_declares(const Project *p, const char *pkg) {
  if (!strcmp(pkg, p->name) || !strcmp(pkg, "base")) return true;
  for (int i = 0; i < p->ndeclared; i++)
    if (!strcmp(p->declared[i], pkg)) return true;
  return false;
}

// the edit that adds `pkg` to the DESCRIPTION's Imports (a WorkspaceEdit's changes); NULL on error
Json *project_add_import(const Project *p, const char *pkg) {
  size_t len;
  char *t = file_read(p->desc_path, &len);
  if (!t) return NULL;
  // where: the end of the Imports field (its last continuation line), else a new field after
  // Depends (else at the end)
  int line = 0, insert_line = -1, insert_col = 0;
  char before = 0; // what's before that place (':' in an empty "Imports:"; ',' after "a,")
  bool in_imports = false, imports_found = false, in_depends = false;
  int depends_end = -1, last_line = 0;
  const char *text = NULL;
  for (const char *l = t; *l; line++) {
    const char *e = strchr(l, '\n');
    size_t n = e ? (size_t)(e - l) : strlen(l);
    bool cont = n && (l[0] == ' ' || l[0] == '\t');
    if (!cont) {
      in_imports = !strncmp(l, "Imports:", 8);
      in_depends = !strncmp(l, "Depends:", 8);
      imports_found |= in_imports;
    }
    if (in_imports) {
      insert_line = line;
      insert_col = (int)n;
      while (insert_col > 0 && isspace((unsigned char)l[insert_col - 1])) insert_col--;
      if (insert_col > 0) before = l[insert_col - 1];
    }
    if (in_depends) depends_end = line;
    if (n) last_line = line;
    if (!e) break;
    l = e + 1;
  }
  char buf[300];
  int at_line, at_col;
  if (imports_found) {
    snprintf(buf, sizeof buf, "%s\n    %s", before == ':' || before == ',' ? "" : ",", pkg);
    at_line = insert_line;
    at_col = insert_col;
  } else {
    snprintf(buf, sizeof buf, "Imports:\n    %s\n", pkg);
    at_line = (depends_end >= 0 ? depends_end : last_line) + 1;
    at_col = 0;
  }
  text = buf;
  free(t);
  char *uri = path_to_uri(p->desc_path);
  Json *changes = json_obj();
  Json *edits = json_set(changes, uri, json_arr());
  Json *ed = json_push(edits, json_obj());
  Json *r = json_set(ed, "range", json_obj());
  Json *s = json_set(r, "start", json_obj());
  json_set(s, "line", json_num(at_line));
  json_set(s, "character", json_num(at_col)); // (DESCRIPTION is ASCII in practice)
  json_set(r, "end", json_clone(s));
  json_set(ed, "newText", json_str(text));
  free(uri);
  return changes;
}
