// Diagnostics from the analysis: unused variables and parameters in functions, calls to functions
// that exist nowhere, library() of packages that aren't installed, and (in a package) pkg::
// uses of packages the DESCRIPTION doesn't declare.
#define _GNU_SOURCE
#include "rls.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is(TSNode n, const char *type) { return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0; }
static TSNode field(TSNode n, const char *name) { return ts_node_child_by_field_name(n, name, (uint32_t)strlen(name)); }

static const Json *g_lints; // lintr's diagnostics for the document, if any

// lintr's object_usage_linter reports this name on this line already
static bool lintr_says(Doc *d, uint32_t s, uint32_t e) {
  if (!g_lints) return false;
  int line = doc_line_of(d, s);
  char name[260];
  snprintf(name, sizeof name, "'%.*s'", (int)(e - s < 250 ? e - s : 250), d->text + s);
  for (const Json *l = g_lints->child; l; l = l->next)
    if (!strcmp(json_get_str(l, "code", ""), "object_usage_linter") &&
        json_get_num(json_get(json_get(l, "range"), "start"), "line", -1) == line &&
        strstr(json_get_str(l, "message", ""), name))
      return true;
  return false;
}

static Json *diag(Doc *d, Json *out, uint32_t s, uint32_t e, int severity, const char *code, const char *msg) {
  Json *dg = json_push(out, json_obj());
  json_set(dg, "range", doc_range(d, s, e));
  json_set(dg, "severity", json_num(severity));
  json_set(dg, "source", json_str("rls"));
  json_set(dg, "code", json_str(code));
  json_set(dg, "message", json_str(msg));
  return dg;
}

// ---------------------------------------------------------------------------------------------
// unused variables and parameters (in functions only: a script's top level is for the console)

// a function's body uses its variables in ways the analysis can't see (get("x"), glue("{x}"), ...)
static bool dynamic_body(const char *t, size_t n) {
  static const char *marks[] = {"get(", "mget(", "exists(", "environment(", "sys.function", "match.call",
                                "sys.call", "parent.frame", "eval(", "evalq(", "local(", "ls(", "as.list(environment",
                                "UseMethod(", "NextMethod(", "standardGeneric(", "substitute(", "list2env", "rlang::",
                                "env_", "new.env", NULL};
  for (int i = 0; marks[i]; i++)
    if (memmem(t, n, marks[i], strlen(marks[i]))) return true;
  return false;
}

// "{name}" in a string of the body: glue, cli
static bool in_braces(const char *t, size_t n, const char *name) {
  size_t nl = strlen(name);
  for (const char *p = t; (p = memmem(p, n - (size_t)(p - t), "{", 1)) != NULL; p++) {
    const char *q = p + 1;
    while (q < t + n && *q == ' ') q++;
    if ((size_t)(t + n - q) > nl && !strncmp(q, name, nl) && !is_ident_char((unsigned char)q[nl])) return true;
  }
  return false;
}

static void unused(Doc *d, Json *out, bool params) {
  Analysis *a = d->an;
  if (a->ndefs == 0) return;
  // "x is read in scope s": any reference that resolves to a def of x in s
  bool *read = calloc((size_t)a->ndefs, 1);
  for (int i = 0; i < a->nrefs; i++) {
    const Def *df = resolve_in(a, a->refs[i].name, a->refs[i].start, a->refs[i].scope);
    if (!df) continue;
    for (int k = first_def_in(a, df->scope, df->name); k >= 0; k = a->next_in_scope[k]) read[k] = true;
  }
  signed char *dyn = calloc((size_t)a->nscopes, 1); // per scope: 0 unknown, 1 static, 2 dynamic
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (read[i] || df->scope <= 0 || df->global_assign || df->name[0] == '.' || !strcmp(df->name, "...")) continue;
    if (df->kind == SYM_FOR || df->kind == SYM_FUNC) continue;
    const Scope *sc = &a->scopes[df->scope];
    if (df->kind == SYM_PARAM) {
      if (!params || sc->def < 0) continue; // (anonymous functions: their arguments are given)
      const char *fname = a->defs[sc->def].name;
      if (strchr(fname, '.')) continue; // (an S3 method: the generic's parameters)
    }
    if (!dyn[df->scope]) {
      bool dy = false;
      for (int s = df->scope; s > 0 && !dy; s = a->scopes[s].parent)
        dy = dynamic_body(d->text + a->scopes[s].start, a->scopes[s].end - a->scopes[s].start);
      dyn[df->scope] = dy ? 2 : 1;
    }
    if (dyn[df->scope] == 2 || in_braces(d->text + sc->start, sc->end - sc->start, df->name)) continue;
    if (lintr_says(d, df->start, df->end)) continue;
    char msg[400];
    if (df->kind == SYM_PARAM) snprintf(msg, sizeof msg, "parameter `%s` is never used", df->name);
    else snprintf(msg, sizeof msg, "`%s` is assigned but never used", df->name);
    // (a warning, faded: as clangd's unused variables and parameters)
    Json *dg = diag(d, out, df->start, df->end, 2, df->kind == SYM_PARAM ? "unused-parameter" : "unused-variable", msg);
    json_push(json_set(dg, "tags", json_arr()), json_num(1)); // (Unnecessary: shown faded)
  }
  free(read);
  free(dyn);
}

// ---------------------------------------------------------------------------------------------
// calls to functions that exist nowhere; library() of missing packages; undeclared pkg::

typedef struct {
  Doc *d;
  Json *out;
  Package *att[128];
  int natt;
  bool check_calls;
  const Project *proj;
  Map known; // name -> 1 known, 2 unknown
  uint32_t (*scope_starts)[2];
  int nscopes;
  int reported;
} Und;

static bool exists_anywhere(Und *u, const char *name, uint32_t off, int scope) {
  if (resolve_in(u->d->an, name, off, scope)) return true;
  intptr_t k = (intptr_t)map_get(&u->known, name);
  if (k) return k == 1;
  bool found = console_find(name) != NULL;
  for (int i = 0; i < u->natt && !found; i++) found = map_get(&u->att[i]->by_name, name) != NULL;
  Doc *w;
  if (!found) found = workspace_find(name, u->d, &w) != NULL; // (the slowest: last)
  static const char *always[] = {".", "J", "function", "return", "invisible", "quote", "Recall", NULL};
  for (int i = 0; always[i] && !found; i++) found = !strcmp(always[i], name);
  map_put(&u->known, name, (void *)(intptr_t)(found ? 1 : 2));
  return found;
}

static int scope_of_function(Und *u, uint32_t start) {
  int lo = 0, hi = u->nscopes - 1;
  while (lo <= hi) {
    int m = (lo + hi) / 2;
    if (u->scope_starts[m][0] == start) return (int)u->scope_starts[m][1];
    if (u->scope_starts[m][0] < start) lo = m + 1;
    else hi = m - 1;
  }
  return -1;
}

static void und_walk(Und *u, TSNode n, int scope, int depth) {
  if (depth > 2000 || u->reported > 200) return;
  Doc *d = u->d;
  const char *t = ts_node_type(n);
  if (!strcmp(t, "string") || !strcmp(t, "comment") || !strcmp(t, "identifier")) return;
  if (!strcmp(t, "function_definition")) {
    int fs = scope_of_function(u, ts_node_start_byte(n));
    if (fs >= 0) scope = fs;
  }
  if (!strcmp(t, "binary_operator") || !strcmp(t, "unary_operator")) { // (formulas: their own language)
    TSNode op = field(n, "operator");
    char o[4] = "";
    if (!ts_node_is_null(op)) node_text(d, op, o, sizeof o);
    if (!strcmp(o, "~")) return;
  }
  if (!strcmp(t, "namespace_operator") && u->proj) { // pkg:: in a package: declared?
    TSNode lhs = field(n, "lhs");
    char pkg[128];
    if (is(lhs, "identifier") && !project_declares(u->proj, node_text(d, lhs, pkg, sizeof pkg))) {
      char msg[300];
      snprintf(msg, sizeof msg, "package '%s' is not declared in DESCRIPTION (Imports)", pkg);
      Json *dg = diag(d, u->out, ts_node_start_byte(lhs), ts_node_end_byte(lhs), 2, "missing-import", msg);
      json_set(json_set(dg, "data", json_obj()), "package", json_str(pkg));
      u->reported++;
    }
    return;
  }
  if (!strcmp(t, "call")) {
    TSNode f = field(n, "function");
    char fn[256] = "";
    if (is(f, "identifier")) node_text(d, f, fn, sizeof fn);
    // (quoted code: not run here)
    if (!strcmp(fn, "quote") || !strcmp(fn, "bquote") || !strcmp(fn, "substitute") || !strcmp(fn, "expression") ||
        !strcmp(fn, "alist") || !strcmp(fn, "deparse"))
      return;
    if (!strcmp(fn, "library") || !strcmp(fn, "require") || !strcmp(fn, "requireNamespace")) {
      TSNode a0 = ts_node_named_child(field(n, "arguments"), 0);
      TSNode v = is(a0, "argument") && ts_node_is_null(field(a0, "name")) ? field(a0, "value") : (TSNode){0};
      char pkg[128] = "";
      if (is(v, "identifier")) node_text(d, v, pkg, sizeof pkg);
      else if (is(v, "string")) {
        TSNode c = ts_node_named_child(v, 0);
        for (uint32_t i = 0; i < ts_node_named_child_count(v); i++)
          if (is(ts_node_named_child(v, i), "string_content")) c = ts_node_named_child(v, i);
        if (is(c, "string_content")) node_text(d, c, pkg, sizeof pkg);
      }
      // (library(p, character.only = TRUE): p is a variable)
      bool char_only = false;
      TSNode args = field(n, "arguments");
      for (uint32_t i = 0; i < ts_node_named_child_count(args); i++) {
        TSNode nm = field(ts_node_named_child(args, i), "name");
        char an[32] = "";
        if (!ts_node_is_null(nm)) node_text(d, nm, an, sizeof an);
        char_only |= !strcmp(an, "character.only");
      }
      // (no libraries known, no worker to tell them: nothing to say)
      if (pkg[0] && !char_only && index_libraries_known() && !index_package(pkg) && strcmp(fn, "requireNamespace") != 0) {
        char msg[300];
        snprintf(msg, sizeof msg, "there is no package called '%s'", pkg);
        diag(d, u->out, ts_node_start_byte(v), ts_node_end_byte(v), 2, "package-not-installed", msg);
        u->reported++;
      }
    } else if (fn[0] && fn[0] != '`' && u->check_calls && !exists_anywhere(u, fn, ts_node_start_byte(f), scope) &&
               !lintr_says(d, ts_node_start_byte(f), ts_node_end_byte(f))) {
      char msg[400];
      snprintf(msg, sizeof msg, "could not find function \"%s\"", fn);
      diag(d, u->out, ts_node_start_byte(f), ts_node_end_byte(f), 2, "undefined-function", msg);
      u->reported++;
    }
  }
  uint32_t c = ts_node_named_child_count(n);
  for (uint32_t i = 0; i < c; i++) und_walk(u, ts_node_named_child(n, i), scope, depth + 1);
}

static int by_start(const void *a, const void *b) {
  const uint32_t *x = a, *y = b;
  return x[0] < y[0] ? -1 : x[0] > y[0];
}

// every source()d file is known (else what it defines can't be)
static bool sources_known(Doc *d) {
  const char *slash = strrchr(d->path, '/');
  const char *root = workspace_root_of(d->path);
  for (int i = 0; i < d->an->nsources; i++) {
    const char *s = d->an->sources[i];
    bool found = false;
    for (int k = 0; k < 3 && !found; k++) {
      char p[PATH_MAX + 2048];
      if (k == 0 && s[0] != '/') continue;
      if (k == 0) snprintf(p, sizeof p, "%s", s);
      else if (k == 1) snprintf(p, sizeof p, "%.*s/%s", slash ? (int)(slash - d->path) : 0, d->path, s);
      else if (root) snprintf(p, sizeof p, "%s/%s", root, s);
      else continue;
      // as the workspace's files are known (through links, as the editor spells them); then as
      // the file really is
      char clean[sizeof p];
      memcpy(clean, p, sizeof p);
      path_clean(clean);
      char *u0 = path_to_uri(clean);
      found = doc_get(u0) != NULL;
      free(u0);
      char *real = found ? NULL : realpath(p, NULL);
      if (real) {
        char *uri = path_to_uri(real);
        found = doc_get(uri) != NULL;
        free(uri);
        free(real);
      }
    }
    if (!found) return false;
  }
  return true;
}

void analysis_diagnostics(Doc *d, Json *out, const Json *lints) {
  if (!d->ntrees) return;
  g_lints = lints;
  Json *opt = json_get(g_init_options, "diagnostics");
  if (json_get_bool(opt, "unused", true)) unused(d, out, json_get_bool(opt, "unusedParameters", true));
  Und u = {.d = d, .out = out};
  u.proj = project_of(d);
  // undefined functions: only when everything the document can see is known
  u.check_calls = json_get_bool(opt, "undefined", true) && !doc_has_error(d);
  if (u.check_calls) {
    u.natt = index_attached(d, u.att, 128);
    // (base among them: else the libraries aren't known yet, and nothing would be found)
    bool base = false;
    for (int i = 0; i < u.natt; i++) base |= !strcmp(u.att[i]->name, "base");
    u.check_calls &= base;
    for (int i = 0; i < d->an->nlibs; i++) u.check_calls &= index_package(d->an->libs[i]) != NULL;
    for (int i = 0; i < u.natt; i++) u.check_calls &= index_ensure(u.att[i]);
    u.check_calls = u.check_calls && worker_alive() && sources_known(d);
  }
  Analysis *a = d->an;
  u.nscopes = a->nscopes;
  u.scope_starts = malloc(sizeof *u.scope_starts * (size_t)(a->nscopes ? a->nscopes : 1));
  for (int i = 0; i < a->nscopes; i++) {
    u.scope_starts[i][0] = i ? a->scopes[i].start : UINT32_MAX;
    u.scope_starts[i][1] = (uint32_t)i;
  }
  qsort(u.scope_starts, (size_t)u.nscopes, sizeof *u.scope_starts, by_start);
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) und_walk(&u, doc_root(d, i), 0, 0);
  free(u.scope_starts);
  map_clear(&u.known, NULL);
  g_lints = NULL;
}

// a package's index arrived: what was unknown may be known now
static void republish(Doc *d, void *ud) {
  if (d->open) publish_diagnostics(d);
}

bool g_refresh_semantic; // the client takes refresh requests

static void refresh_request(const char *method) {
  static unsigned n;
  char id[48];
  snprintf(id, sizeof id, "rls-refresh-%u", ++n);
  Json *m = json_obj();
  json_set(m, "id", json_str(id));
  json_set(m, "method", json_str(method));
  lsp_send(m);
}

void diagnostics_refresh_open(void) {
  doc_foreach(republish, NULL);
  // (what packages' indexes change: which names are functions)
  if (g_refresh_semantic) refresh_request("workspace/semanticTokens/refresh");
}
