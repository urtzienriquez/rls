// What a document's R code defines (assignments, functions, parameters, loop variables) and uses
// (identifiers), by scope; library()/require() and source() calls; section comments.
#define _GNU_SOURCE
#include "rls.h"

#include <stdio.h>

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const Doc *d;
  Analysis *a;
  int depth;
} Walk;

const char *node_text(const Doc *d, TSNode n, char *buf, size_t nbuf) {
  uint32_t s = ts_node_start_byte(n), e = ts_node_end_byte(n);
  size_t len = e - s < nbuf - 1 ? e - s : nbuf - 1;
  memcpy(buf, d->rtext + s, len);
  buf[len] = 0;
  return buf;
}

static bool is(TSNode n, const char *type) { return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0; }

static TSNode field(TSNode n, const char *name) { return ts_node_child_by_field_name(n, name, (uint32_t)strlen(name)); }

// an identifier's name, or a string's contents ("x" <- 1, `x` <- 1)
static bool name_of(const Doc *d, TSNode n, char *buf, size_t nbuf) {
  if (is(n, "identifier")) {
    node_text(d, n, buf, nbuf);
    size_t len = strlen(buf);
    if (len >= 2 && buf[0] == '`' && buf[len - 1] == '`') {
      memmove(buf, buf + 1, len - 2);
      buf[len - 2] = 0;
    }
    return buf[0] != 0;
  }
  if (is(n, "string")) {
    TSNode c = field(n, "content");
    if (ts_node_is_null(c)) return false;
    node_text(d, c, buf, nbuf);
    return buf[0] != 0;
  }
  return false;
}

static char *collapse(const char *s, size_t max) {
  Str b = {0};
  bool space = false;
  for (; *s && b.len < max; s++) {
    if (isspace((unsigned char)*s)) {
      space = true;
      continue;
    }
    if (space && b.len) str_ch(&b, ' ');
    space = false;
    str_ch(&b, *s);
  }
  if (*s) { // cut: close what's left open (a string, parentheses), so it still splits as one unit
    str_cat(&b, "…");
    char stack[64];
    int depth = 0;
    char q = 0;
    for (size_t i = 0; i < b.len; i++) {
      char c = b.s[i];
      if (q) {
        if (c == '\\' && i + 1 < b.len) i++;
        else if (c == q) q = 0;
      } else if (c == '"' || c == '\'' || c == '`') {
        q = c;
      } else if ((c == '(' || c == '[' || c == '{') && depth < 64) {
        stack[depth++] = c;
      } else if ((c == ')' || c == ']' || c == '}') && depth > 0) {
        depth--;
      }
    }
    if (q) str_ch(&b, q);
    while (depth > 0) {
      char o = stack[--depth];
      str_ch(&b, o == '(' ? ')' : o == '[' ? ']' : '}');
    }
  }
  return str_take(&b);
}

// "x, y = 2, ..." from a function's parameters
static char *signature(const Doc *d, TSNode fn) {
  TSNode params = field(fn, "parameters");
  Str b = {0};
  char name[256], def[1024];
  uint32_t n = ts_node_named_child_count(params);
  for (uint32_t i = 0; i < n; i++) {
    TSNode p = ts_node_named_child(params, i);
    if (!is(p, "parameter")) continue;
    TSNode nm = field(p, "name");
    if (ts_node_is_null(nm)) continue;
    if (b.len) str_cat(&b, ", ");
    str_cat(&b, node_text(d, nm, name, sizeof name));
    TSNode dv = field(p, "default");
    if (!ts_node_is_null(dv)) {
      char *c = collapse(node_text(d, dv, def, sizeof def), 40);
      str_cat(&b, " = ");
      str_cat(&b, c);
      free(c);
    }
  }
  return str_take(&b);
}

static int add_def(Walk *w, const char *name, SymKind kind, TSNode name_node, TSNode full, int scope) {
  Analysis *a = w->a;
  GROW(a->defs, a->ndefs, a->cdefs);
  Def *df = &a->defs[a->ndefs];
  memset(df, 0, sizeof *df);
  df->name = strdup(name);
  df->kind = kind;
  df->start = ts_node_start_byte(name_node);
  df->end = ts_node_end_byte(name_node);
  df->full_start = ts_node_start_byte(full);
  df->full_end = ts_node_end_byte(full);
  df->scope = scope;
  return a->ndefs++;
}

static void add_ref_call(Walk *w, TSNode n, int scope, bool call) {
  char name[256];
  if (!name_of(w->d, n, name, sizeof name)) return;
  Analysis *a = w->a;
  GROW(a->refs, a->nrefs, a->crefs);
  a->refs[a->nrefs++] = (Ref){strdup(name), ts_node_start_byte(n), ts_node_end_byte(n), scope, call};
}

static void add_ref(Walk *w, TSNode n, int scope) { add_ref_call(w, n, scope, false); }

// a string literal's content node (NULL node if none)
static TSNode string_content_node(TSNode s) {
  uint32_t c = ts_node_named_child_count(s);
  for (uint32_t i = 0; i < c; i++)
    if (is(ts_node_named_child(s, i), "string_content")) return ts_node_named_child(s, i);
  return (TSNode){0};
}

// an argument by name, else the n-th positional one (NULL node if none)
static TSNode call_arg(const Doc *d, TSNode args, const char *name, int pos) {
  uint32_t na = ts_node_named_child_count(args);
  int k = 0;
  TSNode found = {0};
  for (uint32_t i = 0; i < na; i++) {
    TSNode arg = ts_node_named_child(args, i);
    if (!is(arg, "argument")) continue;
    TSNode nm = field(arg, "name");
    char an[64] = "";
    if (!ts_node_is_null(nm)) {
      node_text(d, nm, an, sizeof an);
      if (name && !strcmp(an, name)) return field(arg, "value");
      continue;
    }
    if (k++ == pos && ts_node_is_null(found)) found = field(arg, "value");
  }
  return pos >= 0 ? found : (TSNode){0};
}

// strings in a value: "a" or c("a", "b"); appended to *out
static void strings_in(const Doc *d, TSNode v, char ***out, int *n) {
  int cap = *n;
  char buf[256];
  if (is(v, "string")) {
    TSNode c = string_content_node(v);
    if (ts_node_is_null(c)) return;
    GROW(*out, *n, cap);
    (*out)[(*n)++] = strdup(node_text(d, c, buf, sizeof buf));
  } else if (is(v, "call")) {
    TSNode args = field(v, "arguments");
    uint32_t na = ts_node_named_child_count(args);
    for (uint32_t i = 0; i < na; i++) {
      TSNode arg = ts_node_named_child(args, i);
      if (is(arg, "argument")) strings_in(d, field(arg, "value"), out, n);
    }
  } else if (is(v, "identifier")) { // R6Class(inherit = Parent)
    GROW(*out, *n, cap);
    (*out)[(*n)++] = strdup(node_text(d, v, buf, sizeof buf));
  }
}

// setClass("A", contains = "B"), setRefClass(...), R6Class("A", inherit = B), setMethod("f", "A", ...),
// setGeneric("f", function(x) ...)
static void walk_oop(Walk *w, TSNode n, const char *fn, TSNode args, int scope) {
  const Doc *d = w->d;
  Analysis *a = w->a;
  bool s4 = !strcmp(fn, "setClass"), ref = !strcmp(fn, "setRefClass"), r6 = !strcmp(fn, "R6Class");
  char buf[256];
  if (s4 || ref || r6) {
    TSNode nm = call_arg(d, args, r6 ? "classname" : "Class", 0);
    TSNode c = is(nm, "string") ? string_content_node(nm) : (TSNode){0};
    if (ts_node_is_null(c)) return;
    GROW(a->classes, a->nclasses, a->cclasses);
    ClassDef *cd = &a->classes[a->nclasses++];
    memset(cd, 0, sizeof *cd);
    cd->name = strdup(node_text(d, c, buf, sizeof buf));
    cd->start = ts_node_start_byte(c);
    cd->end = ts_node_end_byte(c);
    cd->full_start = ts_node_start_byte(n);
    cd->full_end = ts_node_end_byte(n);
    cd->kind = s4 ? CLS_S4 : ref ? CLS_REF : CLS_R6;
    TSNode parents = call_arg(d, args, r6 ? "inherit" : "contains", -1);
    if (!ts_node_is_null(parents)) strings_in(d, parents, &cd->parents, &cd->nparents);
    return;
  }
  if (!strcmp(fn, "setMethod")) {
    TSNode g = call_arg(d, args, "f", 0), sg = call_arg(d, args, "signature", 1);
    TSNode c = is(g, "string") ? string_content_node(g) : (TSNode){0};
    if (ts_node_is_null(c)) return;
    GROW(a->methods, a->nmethods, a->cmethods);
    MethodDef *m = &a->methods[a->nmethods++];
    m->generic = strdup(node_text(d, c, buf, sizeof buf));
    char sig[256] = "";
    if (!ts_node_is_null(sg)) {
      char **s = NULL;
      int ns = 0;
      strings_in(d, sg, &s, &ns);
      size_t k = 0;
      for (int i = 0; i < ns; i++) {
        k += (size_t)snprintf(sig + k, k < sizeof sig ? sizeof sig - k : 0, "%s%s", i ? ", " : "", s[i]);
        if (k >= sizeof sig) k = sizeof sig - 1;
        free(s[i]);
      }
      free(s);
    }
    m->sig = strdup(sig);
    m->start = ts_node_start_byte(c);
    m->end = ts_node_end_byte(c);
    m->full_start = ts_node_start_byte(n);
    m->full_end = ts_node_end_byte(n);
    return;
  }
  if (!strcmp(fn, "setGeneric")) { // a function named by a string
    TSNode g = call_arg(d, args, "name", 0);
    TSNode c = is(g, "string") ? string_content_node(g) : (TSNode){0};
    if (ts_node_is_null(c)) return;
    int def = add_def(w, node_text(d, c, buf, sizeof buf), SYM_FUNC, c, n, scope);
    TSNode f = call_arg(d, args, "def", 1);
    if (is(f, "function_definition")) a->defs[def].sig = signature(d, f);
  }
}

static void add_str(char ***arr, int *n, int *cap, const char *s) {
  for (int i = 0; i < *n; i++)
    if (!strcmp((*arr)[i], s)) return;
  GROW(*arr, *n, *cap);
  (*arr)[(*n)++] = strdup(s);
}

// the names of a call's named arguments: data.frame(a = 1, b = 2) -> a, b
static void static_names(Walk *w, Def *df, TSNode value) {
  if (!is(value, "call")) return;
  char fn[64];
  TSNode f = field(value, "function");
  if (is(f, "namespace_operator")) f = field(f, "rhs");
  if (!is(f, "identifier")) return;
  node_text(w->d, f, fn, sizeof fn);
  static const char *makers[] = {"data.frame", "tibble", "data.table", "list", "tibble_row", "setNames", NULL};
  bool ok = false;
  for (int i = 0; makers[i]; i++) ok |= !strcmp(fn, makers[i]);
  if (!ok || !strcmp(fn, "setNames")) return;
  TSNode args = field(value, "arguments");
  uint32_t n = ts_node_named_child_count(args);
  int cap = 0;
  char name[256];
  for (uint32_t i = 0; i < n; i++) {
    TSNode arg = ts_node_named_child(args, i);
    if (!is(arg, "argument")) continue;
    TSNode nm = field(arg, "name");
    if (ts_node_is_null(nm) || !name_of(w->d, nm, name, sizeof name)) continue;
    if (!strcmp(name, "stringsAsFactors") || !strcmp(name, "check.names") || !strcmp(name, ".name_repair") ||
        !strcmp(name, "row.names"))
      continue;
    GROW(df->cols, df->ncols, cap);
    df->cols[df->ncols++] = strdup(name);
  }
}

static void walk(Walk *w, TSNode n, int scope);

static void walk_children(Walk *w, TSNode n, int scope) {
  uint32_t c = ts_node_named_child_count(n);
  for (uint32_t i = 0; i < c; i++) walk(w, ts_node_named_child(n, i), scope);
}

// a function_definition: a new scope (`def`: the def that names it, or -1)
static void walk_function(Walk *w, TSNode n, int scope, int def) {
  Analysis *a = w->a;
  GROW(a->scopes, a->nscopes, a->cscopes);
  int s = a->nscopes++;
  a->scopes[s] = (Scope){ts_node_start_byte(n), ts_node_end_byte(n), scope, def};
  TSNode params = field(n, "parameters");
  uint32_t np = ts_node_named_child_count(params);
  char name[256];
  for (uint32_t i = 0; i < np; i++) {
    TSNode p = ts_node_named_child(params, i);
    if (!is(p, "parameter")) continue;
    TSNode nm = field(p, "name");
    if (!ts_node_is_null(nm) && name_of(w->d, nm, name, sizeof name)) add_def(w, name, SYM_PARAM, nm, p, s);
    TSNode dv = field(p, "default");
    if (!ts_node_is_null(dv)) walk(w, dv, s);
  }
  TSNode body = field(n, "body");
  if (!ts_node_is_null(body)) walk(w, body, s);
}

static void walk_assignment(Walk *w, TSNode n, int scope, const char *op) {
  bool right = op[0] == '-';
  bool super = !strcmp(op, "<<-") || !strcmp(op, "->>");
  TSNode target = field(n, right ? "rhs" : "lhs");
  TSNode value = field(n, right ? "lhs" : "rhs");
  char name[256];
  int def = -1;
  if (name_of(w->d, target, name, sizeof name)) {
    int s = scope;
    if (super) { // the binding it changes: the nearest enclosing one that has it, else the file's
      s = 0;
      for (int p = scope >= 0 ? w->a->scopes[scope].parent : -1; p > 0; p = w->a->scopes[p].parent) {
        bool found = false;
        for (int i = 0; i < w->a->ndefs && !found; i++)
          found = w->a->defs[i].scope == p && !strcmp(w->a->defs[i].name, name);
        if (found) {
          s = p;
          break;
        }
      }
    }
    bool fn = is(value, "function_definition");
    def = add_def(w, name, fn ? SYM_FUNC : SYM_VAR, target, n, s);
    w->a->defs[def].global_assign = super;
    if (fn) w->a->defs[def].sig = signature(w->d, value);
    else static_names(w, &w->a->defs[def], value);
  } else if (!ts_node_is_null(target)) {
    walk(w, target, scope); // x$a <- , names(x) <- , x[i] <- : uses of x
  }
  if (ts_node_is_null(value)) return;
  if (is(value, "function_definition")) walk_function(w, value, scope, def);
  else walk(w, value, scope);
}

static void walk_call(Walk *w, TSNode n, int scope) {
  TSNode f = field(n, "function");
  char fn[64] = "";
  if (is(f, "identifier")) {
    node_text(w->d, f, fn, sizeof fn);
    add_ref_call(w, f, scope, true);
  } else if (is(f, "namespace_operator")) {
    TSNode r = field(f, "rhs");
    if (is(r, "identifier")) node_text(w->d, r, fn, sizeof fn);
  } else if (!ts_node_is_null(f)) {
    walk(w, f, scope);
  }
  TSNode args = field(n, "arguments");
  if (ts_node_is_null(args)) return;
  if (fn[0] == 's' || fn[0] == 'R') walk_oop(w, n, fn, args, scope);
  bool lib = !strcmp(fn, "library") || !strcmp(fn, "require") || !strcmp(fn, "requireNamespace") ||
             !strcmp(fn, "loadNamespace");
  bool src = !strcmp(fn, "source") || !strcmp(fn, "sys.source");
  uint32_t na = ts_node_named_child_count(args);
  bool first = true;
  bool char_only = false; // library(p, character.only = TRUE): p is a variable holding the name
  if (lib)
    for (uint32_t i = 0; i < na; i++) {
      TSNode arg = ts_node_named_child(args, i), nm = field(arg, "name");
      char an[32] = "";
      if (is(arg, "argument") && !ts_node_is_null(nm)) node_text(w->d, nm, an, sizeof an);
      char_only |= !strcmp(an, "character.only");
    }
  for (uint32_t i = 0; i < na; i++) {
    TSNode arg = ts_node_named_child(args, i);
    if (!is(arg, "argument")) {
      walk(w, arg, scope);
      continue;
    }
    TSNode nm = field(arg, "name"), v = field(arg, "value");
    char aname[64] = "";
    if (!ts_node_is_null(nm)) node_text(w->d, nm, aname, sizeof aname);
    if (first && (lib || src) && !ts_node_is_null(v) && (!aname[0] || !strcmp(aname, "package") || !strcmp(aname, "file")) &&
        !(char_only && !is(v, "string"))) {
      char val[512];
      if (name_of(w->d, v, val, sizeof val)) {
        if (lib) add_str(&w->a->libs, &w->a->nlibs, &w->a->clibs, val);
        else if (is(v, "string")) add_str(&w->a->sources, &w->a->nsources, &w->a->csources, val);
        if (lib) {
          first = false;
          continue; // (library(dplyr): not a use of a variable dplyr)
        }
      }
    }
    if (!ts_node_is_null(nm) || !ts_node_is_null(v)) first = false;
    if (!ts_node_is_null(v)) {
      if (is(v, "function_definition")) walk_function(w, v, scope, -1);
      else walk(w, v, scope);
    }
  }
}

static void section_comment(Walk *w, TSNode n) {
  char text[512];
  node_text(w->d, n, text, sizeof text);
  // # Title ----, ## Title ====, # Title ####  (four or more of the same, at the end)
  size_t len = strlen(text);
  while (len && isspace((unsigned char)text[len - 1])) len--;
  if (len < 6) return;
  char m = text[len - 1];
  if (m != '-' && m != '=' && m != '#') return;
  size_t k = len;
  while (k && text[k - 1] == m) k--;
  if (len - k < 4) return;
  int level = 0;
  size_t p = 0;
  while (text[p] == '#') {
    level++;
    p++;
  }
  if (level == 0 || p >= k) return;
  while (p < k && (isspace((unsigned char)text[p]) || text[p] == '#')) p++;
  size_t e = k;
  while (e > p && isspace((unsigned char)text[e - 1])) e--;
  if (e <= p) return;
  Analysis *a = w->a;
  GROW(a->sections, a->nsections, a->csections);
  a->sections[a->nsections++] =
      (Section){xstrndup(text + p, e - p), ts_node_start_byte(n), ts_node_end_byte(n), level};
}

static void walk(Walk *w, TSNode n, int scope) {
  if (ts_node_is_null(n) || ++w->depth > 3000) {
    w->depth--;
    return;
  }
  const char *t = ts_node_type(n);
  if (!strcmp(t, "identifier")) {
    add_ref(w, n, scope);
  } else if (!strcmp(t, "binary_operator")) {
    TSNode op = field(n, "operator");
    char o[8] = "";
    if (!ts_node_is_null(op)) node_text(w->d, op, o, sizeof o);
    if (!strcmp(o, "<-") || !strcmp(o, "=") || !strcmp(o, "<<-") || !strcmp(o, "->") || !strcmp(o, "->>"))
      walk_assignment(w, n, scope, o);
    else
      walk_children(w, n, scope);
  } else if (!strcmp(t, "function_definition")) {
    walk_function(w, n, scope, -1);
  } else if (!strcmp(t, "for_statement")) {
    TSNode v = field(n, "variable");
    char name[256];
    if (name_of(w->d, v, name, sizeof name)) add_def(w, name, SYM_FOR, v, n, scope);
    walk(w, field(n, "sequence"), scope);
    walk(w, field(n, "body"), scope);
  } else if (!strcmp(t, "call")) {
    walk_call(w, n, scope);
  } else if (!strcmp(t, "extract_operator")) {
    walk(w, field(n, "lhs"), scope); // (x$name: name isn't a variable)
  } else if (!strcmp(t, "namespace_operator")) {
    // pkg::name: neither is a variable
  } else if (!strcmp(t, "argument")) {
    walk(w, field(n, "value"), scope);
  } else if (!strcmp(t, "comment")) {
    section_comment(w, n);
  } else if (!strcmp(t, "string")) {
    // nothing
  } else {
    walk_children(w, n, scope);
  }
  w->depth--;
}

// defs by (name, scope, position): lookups by name, and by name in a scope (a binary search)
static const Analysis *sort_an;
static int by_name_scope(const void *x, const void *y) {
  const Def *a = &sort_an->defs[*(const int *)x], *b = &sort_an->defs[*(const int *)y];
  int c = strcmp(a->name, b->name);
  if (c) return c;
  if (a->scope != b->scope) return a->scope < b->scope ? -1 : 1;
  return *(const int *)x - *(const int *)y;
}

static void index_defs(Analysis *a) {
  size_t n = (size_t)(a->ndefs ? a->ndefs : 1);
  a->order = malloc(sizeof(int) * n);
  a->run_len = malloc(sizeof(int) * n);
  a->next_def = malloc(sizeof(int) * n);
  a->next_in_scope = malloc(sizeof(int) * n);
  for (int i = 0; i < a->ndefs; i++) a->order[i] = i;
  sort_an = a;
  if (a->ndefs > 1) qsort(a->order, (size_t)a->ndefs, sizeof(int), by_name_scope);
  sort_an = NULL;
  for (int k = 0; k < a->ndefs;) {
    int e = k + 1;
    const char *name = a->defs[a->order[k]].name;
    while (e < a->ndefs && !strcmp(a->defs[a->order[e]].name, name)) e++;
    map_put(&a->by_name, name, (void *)(intptr_t)(k + 1));
    a->run_len[k] = e - k;
    for (int j = k; j < e; j++) {
      const Def *df = &a->defs[a->order[j]];
      a->next_def[a->order[j]] = j + 1 < e ? a->order[j + 1] : -1;
      a->next_in_scope[a->order[j]] = j + 1 < e && a->defs[a->order[j + 1]].scope == df->scope ? a->order[j + 1] : -1;
    }
    k = e;
  }
}

Analysis *analyze(const Doc *d) {
  Analysis *a = calloc(1, sizeof *a);
  GROW(a->scopes, a->nscopes, a->cscopes);
  a->scopes[a->nscopes++] = (Scope){0, d->len, -1, -1};
  if (!d->ntrees) return a;
  Walk w = {d, a, 0};
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) walk(&w, doc_root(d, i), 0);
  index_defs(a);
  return a;
}

void analysis_free(Analysis *a) {
  if (!a) return;
  for (int i = 0; i < a->ndefs; i++) {
    free(a->defs[i].name);
    free(a->defs[i].sig);
    for (int k = 0; k < a->defs[i].ncols; k++) free(a->defs[i].cols[k]);
    free(a->defs[i].cols);
  }
  for (int i = 0; i < a->nrefs; i++) free(a->refs[i].name);
  for (int i = 0; i < a->nsections; i++) free(a->sections[i].name);
  for (int i = 0; i < a->nlibs; i++) free(a->libs[i]);
  for (int i = 0; i < a->nsources; i++) free(a->sources[i]);
  free(a->defs);
  free(a->scopes);
  free(a->refs);
  free(a->sections);
  free(a->libs);
  free(a->sources);
  for (int i = 0; i < a->nclasses; i++) {
    free(a->classes[i].name);
    for (int k = 0; k < a->classes[i].nparents; k++) free(a->classes[i].parents[k]);
    free(a->classes[i].parents);
  }
  free(a->classes);
  for (int i = 0; i < a->nmethods; i++) {
    free(a->methods[i].generic);
    free(a->methods[i].sig);
  }
  free(a->methods);
  map_clear(&a->by_name, NULL);
  free(a->order);
  free(a->run_len);
  free(a->next_def);
  free(a->next_in_scope);
  free(a);
}

int scope_at(const Analysis *a, uint32_t off) {
  int best = 0;
  for (int i = 1; i < a->nscopes; i++)
    if (a->scopes[i].start <= off && off <= a->scopes[i].end) best = i; // (pre-order: later is deeper)
  return best;
}

// an assignment binds once it's done (in `x <- f(x)`, the right side's x is the one before);
// parameters and for variables from their name on
static bool bound_at(const Def *df, uint32_t off) {
  if (df->kind == SYM_PARAM || df->kind == SYM_FOR || df->full_end <= df->start) return df->start <= off;
  return off == df->start || off >= df->full_end;
}

int first_def(const Analysis *a, const char *name) {
  if (!a->order) return -1;
  int pos = (int)(intptr_t)map_get(&a->by_name, name) - 1;
  return pos < 0 ? -1 : a->order[pos];
}

const Def *resolve(const Analysis *a, const char *name, uint32_t off) { return resolve_in(a, name, off, scope_at(a, off)); }

int first_def_in(const Analysis *a, int scope, const char *name) {
  if (!a->order) return -1;
  int pos = (int)(intptr_t)map_get(&a->by_name, name) - 1;
  if (pos < 0) return -1;
  int lo = pos, hi = pos + a->run_len[pos]; // the first with a scope >= `scope`
  while (lo < hi) {
    int m = (lo + hi) / 2;
    if (a->defs[a->order[m]].scope < scope) lo = m + 1;
    else hi = m;
  }
  return lo < pos + a->run_len[pos] && a->defs[a->order[lo]].scope == scope ? a->order[lo] : -1;
}

const Def *resolve_in(const Analysis *a, const char *name, uint32_t off, int scope) {
  if (first_def(a, name) < 0) return NULL;
  for (int s = scope; s >= 0; s = a->scopes[s].parent) {
    const Def *before = NULL, *after = NULL;
    for (int i = first_def_in(a, s, name); i >= 0; i = a->next_in_scope[i]) {
      const Def *df = &a->defs[i];
      if (bound_at(df, off)) before = df; // (the last one before)
      else if (!after && df->start > off) after = df;
    }
    if (before) return before;
    if (after) return after;
  }
  return NULL;
}
