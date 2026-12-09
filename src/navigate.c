// Navigation across a project: implementations (S3/S4 methods),
// call and type hierarchies, code lenses, and edits for renamed files.
#define _GNU_SOURCE
#include "rls.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is(TSNode n, const char *type) { return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0; }
static TSNode field(TSNode n, const char *name) { return ts_node_child_by_field_name(n, name, (uint32_t)strlen(name)); }

static const char *basename_of(const char *p) {
  const char *s = strrchr(p, '/');
  return s ? s + 1 : p;
}

// ---------------------------------------------------------------------------------------------
// implementations: a generic's S3 methods (print -> print.foo) and S4 methods (setMethod); on
// a method, its generic

typedef struct {
  const char *name;
  size_t nlen;
  Doc *from;
  Json *out;
} Impl;

static void impl_in(Doc *x, void *ud) {
  Impl *im = ud;
  if (!same_project(im->from, x)) return;
  Analysis *a = x->an;
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (df->scope != 0 || (df->kind != SYM_FUNC && df->kind != SYM_VAR)) continue;
    if (!strncmp(df->name, im->name, im->nlen) && df->name[im->nlen] == '.' && df->name[im->nlen + 1])
      json_push(im->out, location(x, df->start, df->end));
  }
  for (int i = 0; i < a->nmethods; i++)
    if (!strcmp(a->methods[i].generic, im->name))
      json_push(im->out, location(x, a->methods[i].full_start, a->methods[i].start > a->methods[i].full_start ? a->methods[i].end : a->methods[i].full_end));
}

Json *implementation(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member) return NULL;
  Json *out = json_arr();
  Impl im = {id.name, strlen(id.name), d, out};
  doc_foreach(impl_in, &im);
  if (json_len(out) == 0) { // print.foo: its generic (print), if it's the project's
    for (char *dot = strchr(id.name, '.'); dot; dot = strchr(dot + 1, '.')) {
      char generic[256];
      snprintf(generic, sizeof generic, "%.*s", (int)(dot - id.name), id.name);
      Doc *where;
      const Def *g = generic[0] ? find_def(d, generic, id.start, &where) : NULL;
      if (g && g->kind == SYM_FUNC) json_push(out, location(where, g->start, g->end));
    }
  }
  return out;
}

void implementation_request(Doc *d, uint32_t off, Json *id) {
  Json *r = implementation(d, off);
  Ident ident;
  if (r && json_len(r) == 0 && ident_at(d, off, &ident) && !ident.member) { // print.foo: a package's print
    for (char *dot = strchr(ident.name, '.'); dot; dot = strchr(dot + 1, '.')) {
      char generic[256];
      snprintf(generic, sizeof generic, "%.*s", (int)(dot - ident.name), ident.name);
      if (generic[0] && package_source_request(d, NULL, generic, id)) {
        json_free(r);
        return;
      }
    }
  }
  lsp_respond(id, r);
}

// ---------------------------------------------------------------------------------------------
// call hierarchy

static Json *fn_item(const Doc *d, const Def *df) {
  Json *it = json_obj();
  json_set(it, "name", json_str(df->name));
  json_set(it, "kind", json_num(12));
  char detail[300];
  snprintf(detail, sizeof detail, "function(%.250s)  %s", df->sig ? df->sig : "", basename_of(d->path));
  json_set(it, "detail", json_str(detail));
  json_set(it, "uri", json_str(d->uri));
  json_set(it, "range", doc_range(d, df->full_start, df->full_end));
  json_set(it, "selectionRange", doc_range(d, df->start, df->end));
  Json *data = json_set(it, "data", json_obj());
  json_set(data, "uri", json_str(d->uri));
  json_set(data, "start", json_num(df->start));
  return it;
}

static Json *file_item(const Doc *d) {
  Json *it = json_obj();
  json_set(it, "name", json_str(basename_of(d->path)));
  json_set(it, "kind", json_num(1));
  json_set(it, "uri", json_str(d->uri));
  json_set(it, "range", doc_range(d, 0, d->len));
  json_set(it, "selectionRange", doc_range(d, 0, 0));
  Json *data = json_set(it, "data", json_obj());
  json_set(data, "uri", json_str(d->uri));
  json_set(data, "start", json_num(-1));
  return it;
}

// an item's def again (NULL if gone)
static const Def *item_def(const Json *item, Doc **where) {
  const Json *data = json_get(item, "data");
  Doc *d = doc_get(json_get_str(data, "uri", ""));
  int start = json_get_int(data, "start", -1);
  *where = d;
  if (!d || start < 0) return NULL;
  for (int i = 0; i < d->an->ndefs; i++)
    if (d->an->defs[i].start == (uint32_t)start) return &d->an->defs[i];
  return NULL;
}

Json *call_hierarchy_prepare(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member || id.pkg[0]) return NULL;
  Doc *where;
  const Def *df = find_def(d, id.name, id.start, &where);
  if (!df || df->kind != SYM_FUNC) return NULL;
  Json *out = json_arr();
  json_push(out, fn_item(where, df));
  return out;
}

typedef struct {
  Doc *doc;
  const Def *def; // NULL: the file's top level
  Json *ranges;
} Group;

typedef struct {
  Group *g;
  int n, cap;
} Groups;

static Json *group_ranges(Groups *gs, Doc *doc, const Def *def) {
  for (int i = 0; i < gs->n; i++)
    if (gs->g[i].doc == doc && gs->g[i].def == def) return gs->g[i].ranges;
  GROW(gs->g, gs->n, gs->cap);
  gs->g[gs->n] = (Group){doc, def, json_arr()};
  return gs->g[gs->n++].ranges;
}

// the named function a scope belongs to (NULL: the top level)
static const Def *enclosing_function(const Analysis *a, int s) {
  while (s > 0 && a->scopes[s].def < 0) s = a->scopes[s].parent;
  return s > 0 ? &a->defs[a->scopes[s].def] : NULL;
}

typedef struct {
  Doc *target_doc;
  const Def *target;
  Groups gs;
} Incoming;

static void incoming_in(Doc *x, void *ud) {
  Incoming *in = ud;
  if (!same_project(in->target_doc, x)) return;
  Analysis *a = x->an;
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (!r->call || strcmp(r->name, in->target->name) != 0) continue;
    const Def *df = resolve_in(a, r->name, r->start, r->scope);
    bool match;
    if (df) {
      match = x == in->target_doc && df == in->target;
    } else {
      Doc *w;
      match = in->target->scope == 0 && workspace_find(r->name, x, &w) == in->target;
    }
    if (!match) continue;
    json_push(group_ranges(&in->gs, x, enclosing_function(a, r->scope)), doc_range(x, r->start, r->end));
  }
}

Json *call_hierarchy_incoming(const Json *item) {
  Incoming in = {0};
  in.target = item_def(item, &in.target_doc);
  if (!in.target) return NULL;
  doc_foreach(incoming_in, &in);
  Json *out = json_arr();
  for (int i = 0; i < in.gs.n; i++) {
    Group *g = &in.gs.g[i];
    Json *c = json_push(out, json_obj());
    json_set(c, "from", g->def ? fn_item(g->doc, g->def) : file_item(g->doc));
    json_set(c, "fromRanges", g->ranges);
  }
  free(in.gs.g);
  return out;
}

static bool scope_within(const Analysis *a, int s, int outer) {
  for (; s >= 0; s = a->scopes[s].parent)
    if (s == outer) return true;
  return false;
}

Json *call_hierarchy_outgoing(const Json *item) {
  Doc *d;
  const Def *df = item_def(item, &d);
  if (!df) return NULL;
  Analysis *a = d->an;
  int idx = (int)(df - a->defs), fs = -1;
  for (int i = 1; i < a->nscopes && fs < 0; i++)
    if (a->scopes[i].def == idx) fs = i;
  Json *out = json_arr();
  if (fs < 0) return out;
  Groups gs = {0};
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (!r->call || !scope_within(a, r->scope, fs)) continue;
    Doc *where = d;
    const Def *callee = resolve_in(a, r->name, r->start, r->scope);
    if (!callee) callee = workspace_find(r->name, d, &where);
    if (!callee || (callee->kind != SYM_FUNC && callee->kind != SYM_VAR)) continue;
    json_push(group_ranges(&gs, where, callee), doc_range(d, r->start, r->end));
  }
  for (int i = 0; i < gs.n; i++) {
    Json *c = json_push(out, json_obj());
    json_set(c, "to", fn_item(gs.g[i].doc, gs.g[i].def));
    json_set(c, "fromRanges", gs.g[i].ranges);
  }
  free(gs.g);
  return out;
}

// ---------------------------------------------------------------------------------------------
// type hierarchy: setClass(contains =), setRefClass(contains =), R6Class(inherit =)

static Json *class_item(const Doc *d, const ClassDef *c) {
  static const char *kinds[] = {"S4 class", "Reference class", "R6 class"};
  Json *it = json_obj();
  json_set(it, "name", json_str(c->name));
  json_set(it, "kind", json_num(5));
  char detail[200];
  snprintf(detail, sizeof detail, "%s  %s", kinds[c->kind], basename_of(d->path));
  json_set(it, "detail", json_str(detail));
  json_set(it, "uri", json_str(d->uri));
  json_set(it, "range", doc_range(d, c->full_start, c->full_end));
  json_set(it, "selectionRange", doc_range(d, c->start, c->end));
  Json *data = json_set(it, "data", json_obj());
  json_set(data, "uri", json_str(d->uri));
  json_set(data, "name", json_str(c->name));
  return it;
}

typedef struct {
  Doc *from;
  const char *name;   // find this class
  const char *parent; // or its subclasses
  Json *out;
} ClassQuery;

static void classes_in(Doc *x, void *ud) {
  ClassQuery *q = ud;
  if (!same_project(q->from, x)) return;
  for (int i = 0; i < x->an->nclasses; i++) {
    const ClassDef *c = &x->an->classes[i];
    bool match = false;
    if (q->name) match = !strcmp(c->name, q->name);
    else
      for (int k = 0; k < c->nparents && !match; k++) match = !strcmp(c->parents[k], q->parent);
    if (match) json_push(q->out, class_item(x, c));
  }
}

Json *type_hierarchy_prepare(Doc *d, uint32_t off) {
  char name[256] = "";
  Ident id;
  if (ident_at(d, off, &id) && !id.member) {
    snprintf(name, sizeof name, "%s", id.name);
  } else if (!ts_node_is_null(doc_root_at(d, off))) { // a string: "Person"
    TSNode n = ts_node_descendant_for_byte_range(doc_root_at(d, off), off, off);
    if (is(n, "string_content")) node_text(d, n, name, sizeof name);
  }
  if (!name[0]) return NULL;
  ClassQuery q = {d, name, NULL, json_arr()};
  doc_foreach(classes_in, &q);
  if (json_len(q.out) == 0) {
    json_free(q.out);
    return NULL;
  }
  return q.out;
}

static void item_class(const Json *item, Doc **d, const ClassDef **c) {
  const Json *data = json_get(item, "data");
  *d = doc_get(json_get_str(data, "uri", ""));
  *c = NULL;
  const char *name = json_get_str(data, "name", "");
  for (int i = 0; *d && i < (*d)->an->nclasses; i++)
    if (!strcmp((*d)->an->classes[i].name, name)) *c = &(*d)->an->classes[i];
}

Json *type_hierarchy_supertypes(const Json *item) {
  Doc *d;
  const ClassDef *c;
  item_class(item, &d, &c);
  if (!c) return NULL;
  Json *out = json_arr();
  for (int k = 0; k < c->nparents; k++) {
    ClassQuery q = {d, c->parents[k], NULL, out};
    doc_foreach(classes_in, &q);
  }
  return out;
}

Json *type_hierarchy_subtypes(const Json *item) {
  Doc *d;
  const ClassDef *c;
  item_class(item, &d, &c);
  if (!c) return NULL;
  ClassQuery q = {d, NULL, c->name, json_arr()};
  doc_foreach(classes_in, &q);
  return q.out;
}

// ---------------------------------------------------------------------------------------------
// code lenses: "Run test" on test_that()

static void put_utf8(Str *b, unsigned long cp) {
  if (cp == 0 || cp > 0x10FFFF) return; // (R refuses these: "nul character not allowed")
  if (cp < 0x80) str_ch(b, (char)cp);
  else if (cp < 0x800) str_fmt(b, "%c%c", (char)(0xC0 | cp >> 6), (char)(0x80 | (cp & 0x3F)));
  else if (cp < 0x10000)
    str_fmt(b, "%c%c%c", (char)(0xE0 | cp >> 12), (char)(0x80 | (cp >> 6 & 0x3F)), (char)(0x80 | (cp & 0x3F)));
  else
    str_fmt(b, "%c%c%c%c", (char)(0xF0 | cp >> 18), (char)(0x80 | (cp >> 12 & 0x3F)), (char)(0x80 | (cp >> 6 & 0x3F)),
            (char)(0x80 | (cp & 0x3F)));
}

// one of R's escapes (\n, \", \x41, \u{e9}, \101, ...) -> what it stands for
static void put_escape(Str *b, const char *s, size_t n) {
  if (n < 2) {
    str_add(b, s, n);
    return;
  }
  const char *simple = "n\nt\tr\ra\ab\bf\fv\v\\\\\"\"''``  ";
  for (const char *k = simple; *k; k += 2)
    if (s[1] == *k && n == 2) {
      str_ch(b, k[1]);
      return;
    }
  char digits[16];
  size_t m = 0;
  int base = 16;
  const char *p = s + 2;
  if (s[1] >= '0' && s[1] <= '7') { // \ooo
    base = 8;
    p = s + 1;
  } else if (s[1] != 'x' && s[1] != 'u' && s[1] != 'U') {
    str_add(b, s, n);
    return;
  }
  for (const char *e = s + n; p < e && m < sizeof digits - 1; p++)
    if (*p != '{' && *p != '}') digits[m++] = *p;
  digits[m] = 0;
  if (!m) {
    str_add(b, s, n);
    return;
  }
  put_utf8(b, strtoul(digits, NULL, base));
}

// a string literal's value (its escapes, in its string_content, decoded)
static char *string_value(const Doc *d, TSNode v) {
  Str b = {0};
  uint32_t c = ts_node_named_child_count(v);
  for (uint32_t i = 0; i < c; i++) {
    TSNode k = ts_node_named_child(v, i);
    if (!is(k, "string_content")) continue;
    uint32_t at = ts_node_start_byte(k);
    uint32_t ne = ts_node_named_child_count(k);
    for (uint32_t j = 0; j < ne; j++) {
      TSNode x = ts_node_named_child(k, j);
      if (!is(x, "escape_sequence")) continue;
      uint32_t s = ts_node_start_byte(x), e = ts_node_end_byte(x);
      str_add(&b, d->text + at, s - at);
      put_escape(&b, d->text + s, e - s);
      at = e;
    }
    str_add(&b, d->text + at, ts_node_end_byte(k) - at);
  }
  return b.s ? str_take(&b) : strdup("");
}

static void test_lenses(Doc *d, TSNode n, Json *out, int depth) {
  if (depth > 50) return;
  if (is(n, "call")) {
    TSNode f = field(n, "function");
    char fn[32] = "";
    if (is(f, "namespace_operator")) f = field(f, "rhs");
    if (is(f, "identifier")) node_text(d, f, fn, sizeof fn);
    if (!strcmp(fn, "test_that") || !strcmp(fn, "it") || !strcmp(fn, "describe")) {
      TSNode args = field(n, "arguments");
      TSNode a0 = ts_node_named_child(args, 0);
      TSNode v = is(a0, "argument") ? field(a0, "value") : (TSNode){0};
      if (is(v, "string")) {
        // the description's value, not its source: "adds \"q\"" -> adds "q"
        char *desc = string_value(d, v);
        Json *l = json_push(out, json_obj());
        json_set(l, "range", doc_range(d, ts_node_start_byte(n), ts_node_start_byte(n)));
        Json *cmd = json_set(l, "command", json_obj());
        json_set(cmd, "title", json_str(!strcmp(fn, "describe") ? "▶ Run tests" : "▶ Run test"));
        json_set(cmd, "command", json_str("rls.runTest"));
        Json *args2 = json_set(cmd, "arguments", json_arr());
        json_push(args2, json_str(d->uri));
        json_push(args2, json_str(desc));
        free(desc);
        json_push(args2, json_num(doc_line_of(d, ts_node_start_byte(n))));
      }
      if (strcmp(fn, "describe") != 0) return;
    }
  }
  uint32_t c = ts_node_named_child_count(n);
  for (uint32_t i = 0; i < c; i++) {
    TSNode k = ts_node_named_child(n, i);
    if (is(k, "call") || is(k, "arguments") || is(k, "argument") || is(k, "braced_expression") || is(k, "program"))
      test_lenses(d, k, out, depth + 1);
  }
}

Json *code_lenses(Doc *d) {
  Json *out = json_arr();
  if (!json_get_bool(g_init_options, "codeLens", true)) return out;
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) test_lenses(d, doc_root(d, i), out, 0);
  return out;
}

// ---------------------------------------------------------------------------------------------
// renamed files: source("old.R") -> source("new.R"), wherever the project sources them

// `to` relative to the directory `from` (both absolute)
static void relative_path(const char *from, const char *to, char *out, size_t n) {
  size_t common = 0, i = 0;
  for (; from[i] && to[i] && from[i] == to[i]; i++)
    if (from[i] == '/') common = i;
  if (!from[i] && to[i] == '/') common = i;
  else if (!from[i] && !to[i]) common = i;
  size_t k = 0;
  out[0] = 0;
  for (const char *p = from + common; *p; p++)
    if (*p == '/' && k + 4 < n) k += (size_t)snprintf(out + k, n - k, "../");
  const char *rest = to + common;
  if (*rest == '/') rest++;
  snprintf(out + k, n > k ? n - k : 0, "%s", rest);
}

typedef struct {
  const char *old_path, *new_path;
  size_t old_len;
  const char *root;
  Json *changes;
} Renamed;

static void renamed_in(Doc *x, void *ud) {
  Renamed *r = ud;
  const char *root = workspace_root_of(x->path);
  if (!root || !r->root || strcmp(root, r->root) != 0) return;
  char dir[PATH_MAX];
  snprintf(dir, sizeof dir, "%.*s", (int)(basename_of(x->path) - x->path - 1), x->path);
  const char *t = x->text;
  Json *edits = NULL;
  for (const char *p = t; (p = strstr(p, "source(")) != NULL; p += 7) {
    if (p > t && (is_ident_char((unsigned char)p[-1]) && !(p - t >= 4 && !strncmp(p - 4, "sys.", 4)))) continue;
    const char *q = p + 7;
    while (*q == ' ') q++;
    if (!strncmp(q, "file", 4)) {
      const char *e = q + 4;
      while (*e == ' ') e++;
      if (*e == '=') q = e + 1;
      while (*q == ' ') q++;
    }
    if (*q != '"' && *q != '\'') continue;
    char quote = *q++;
    const char *e = q;
    while (*e && *e != quote && *e != '\n' && *e != '\\') e++;
    if (*e != quote || e - q >= 2000) continue;
    char lit[2048], full[PATH_MAX + 2048];
    snprintf(lit, sizeof lit, "%.*s", (int)(e - q), q);
    for (int base = 0; base < 3; base++) { // absolute, relative to the file, relative to the project
      if (base == 0 && lit[0] != '/') continue;
      if (base > 0 && lit[0] == '/') break;
      if (base == 0) snprintf(full, sizeof full, "%s", lit);
      else snprintf(full, sizeof full, "%s/%s", base == 1 ? dir : root, lit);
      char *real = realpath(full, NULL);
      const char *cmp = real ? real : full;
      bool hit = !strncmp(cmp, r->old_path, r->old_len) && (cmp[r->old_len] == 0 || cmp[r->old_len] == '/');
      if (hit) {
        char moved[PATH_MAX + 2048], text[PATH_MAX + 2048];
        snprintf(moved, sizeof moved, "%s%s", r->new_path, cmp + r->old_len);
        if (base == 0) snprintf(text, sizeof text, "%s", moved);
        else relative_path(base == 1 ? dir : root, moved, text, sizeof text);
        if (!edits) edits = json_set(r->changes, x->uri, json_arr());
        Json *ed = json_push(edits, json_obj());
        json_set(ed, "range", doc_range(x, (uint32_t)(q - t), (uint32_t)(e - t)));
        json_set(ed, "newText", json_str(text));
      }
      free(real);
      if (hit) break;
    }
  }
}

Json *will_rename_files(const Json *params) {
  Json *changes = json_obj();
  for (const Json *f = json_get(params, "files") ? json_get(params, "files")->child : NULL; f; f = f->next) {
    char *o = uri_to_path(json_get_str(f, "oldUri", "")), *n = uri_to_path(json_get_str(f, "newUri", ""));
    if (o && n) {
      char *real = realpath(o, NULL);
      // (the project: by the path as the editor spells it, links and all, as its roots are)
      const char *root = workspace_root_of(o);
      if (!root) root = workspace_root_of(real ? real : o);
      Renamed r = {real ? real : o, n, strlen(real ? real : o), root, changes};
      if (r.root) doc_foreach(renamed_in, &r);
      free(real);
    }
    free(o);
    free(n);
  }
  if (!changes->child) {
    json_free(changes);
    return NULL;
  }
  Json *edit = json_obj();
  json_set(edit, "changes", changes);
  return edit;
}
