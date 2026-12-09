// Diagnostics, symbols, definitions, references, highlights, rename, hover, signature help.
#define _GNU_SOURCE
#include "rls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

Json *g_init_options;
int g_doc_width = 80;

// ---------------------------------------------------------------------------------------------
// cancelled requests (for those that wait for the worker)

static Map cancelled;

static const char *id_key(const Json *id, char *buf, size_t n) {
  if (!id) return "";
  if (id->type == J_STR) snprintf(buf, n, "s%s", id->s);
  else snprintf(buf, n, "n%.0f", id->n);
  return buf;
}
bool request_cancelled(const Json *id) {
  char k[128];
  return map_get(&cancelled, id_key(id, k, sizeof k)) != NULL;
}
void request_cancel(const Json *id) {
  char k[128];
  // (cancels of requests already answered stay in the map: keep it bounded; losing one just means
  // answering that request in full)
  if (cancelled.n > 4096) map_clear(&cancelled, NULL);
  map_put(&cancelled, id_key(id, k, sizeof k), (void *)1);
}
// a cancelled request, answered as cancelled (LSP: every request gets a response)
void request_forget(const Json *id) {
  char k[128];
  if (map_has(&cancelled, id_key(id, k, sizeof k))) map_put(&cancelled, k, NULL);
  lsp_error((Json *)id, -32800, "cancelled");
}

// ---------------------------------------------------------------------------------------------
// diagnostics: syntax errors (and lintr's, when enabled: lint.c)

extern Json *lint_diagnostics(Doc *d); // lint.c (NULL if none)

static void report_node(Doc *d, TSNode n, Json *out) {
  Json *dg = json_push(out, json_obj());
  json_set(dg, "severity", json_num(1));
  json_set(dg, "source", json_str("rls"));
  char msg[128];
  uint32_t s = ts_node_start_byte(n), e = ts_node_end_byte(n);
  if (ts_node_is_missing(n)) {
    snprintf(msg, sizeof msg, "Syntax error: missing \"%s\"", ts_node_type(n));
    json_set(dg, "range", doc_range(d, s, s));
  } else {
    int line = doc_line_of(d, s);
    uint32_t eol = line + 1 < d->nlines ? d->lines[line + 1] - 1 : d->len;
    if (e > eol) e = eol; // (just its first line)
    if (e <= s) e = s + 1 <= d->len ? s + 1 : s;
    json_set(dg, "range", doc_range(d, s, e));
    char frag[48];
    size_t k = 0;
    for (uint32_t i = s; i < e && k < sizeof frag - 4; i++) frag[k++] = d->rtext[i];
    frag[k] = 0;
    snprintf(msg, sizeof msg, "Syntax error: unexpected \"%s\"", frag);
  }
  json_set(dg, "message", json_str(msg));
}

// ERROR and MISSING nodes (at most 100); iterative: any depth of nesting
static void syntax_errors(Doc *d, TSNode root, Json *out, int *count) {
  TSTreeCursor c = ts_tree_cursor_new(root);
  while (*count < 100) {
    TSNode n = ts_tree_cursor_current_node(&c);
    bool descend = false;
    if (ts_node_is_missing(n) || ts_node_is_error(n)) {
      report_node(d, n, out);
      (*count)++;
    } else {
      descend = ts_node_has_error(n);
    }
    if (descend && ts_tree_cursor_goto_first_child(&c)) continue;
    bool more = false;
    do {
      if (ts_tree_cursor_goto_next_sibling(&c)) {
        more = true;
        break;
      }
    } while (ts_tree_cursor_goto_parent(&c));
    if (!more) break;
  }
  ts_tree_cursor_delete(&c);
}

void publish_diagnostics(Doc *d) {
  Json *list = json_arr();
  int count = 0;
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) syntax_errors(d, doc_root(d, i), list, &count);
  Json *lints = lint_diagnostics(d);
  analysis_diagnostics(d, list, lints);
  if (lints) {
    for (Json *c = lints->child; c; c = c->next) json_push(list, json_clone(c));
    json_free(lints);
  }
  Json *p = json_obj();
  json_set(p, "uri", json_str(d->uri));
  json_set(p, "version", json_num(d->version));
  json_set(p, "diagnostics", list);
  lsp_notify("textDocument/publishDiagnostics", p);
}

// ---------------------------------------------------------------------------------------------
// the identifier at an offset


static bool strip_backticks(char *s) {
  size_t n = strlen(s);
  if (n >= 2 && s[0] == '`' && s[n - 1] == '`') {
    memmove(s, s + 1, n - 2);
    s[n - 2] = 0;
  }
  return *s != 0;
}

bool ident_at(const Doc *d, uint32_t off, Ident *id) {
  memset(id, 0, sizeof *id);
  if (!d->ntrees || !doc_in_r(d, off)) return false;
  TSNode root = doc_root_at(d, off);
  if (ts_node_is_null(root)) return false;
  for (int k = 0; k < 2; k++) {
    uint32_t o = k == 0 ? off : off - 1;
    if (k == 1 && off == 0) break;
    TSNode n = ts_node_descendant_for_byte_range(root, o, o);
    if (strcmp(ts_node_type(n), "identifier") != 0) continue;
    node_text(d, n, id->name, sizeof id->name);
    if (!strip_backticks(id->name)) return false;
    id->start = ts_node_start_byte(n);
    id->end = ts_node_end_byte(n);
    id->node = n;
    TSNode parent = ts_node_parent(n);
    if (!ts_node_is_null(parent)) {
      const char *pt = ts_node_type(parent);
      if (!strcmp(pt, "namespace_operator")) {
        TSNode lhs = ts_node_child_by_field_name(parent, "lhs", 3);
        if (!ts_node_eq(lhs, n)) node_text(d, lhs, id->pkg, sizeof id->pkg);
        else return false; // (on the package's name)
      } else if (!strcmp(pt, "extract_operator")) {
        TSNode rhs = ts_node_child_by_field_name(parent, "rhs", 3);
        id->member = ts_node_eq(rhs, n);
      }
    }
    return true;
  }
  return false;
}

Json *location(const Doc *d, uint32_t s, uint32_t e) {
  Json *l = json_obj();
  json_set(l, "uri", json_str(d->uri));
  json_set(l, "range", doc_range(d, s, e));
  return l;
}

// the def `name` at `off` in `d` refers to: here, else elsewhere in the workspace
const Def *find_def(Doc *d, const char *name, uint32_t off, Doc **where) {
  const Def *df = resolve(d->an, name, off);
  if (df) {
    *where = d;
    return df;
  }
  return workspace_find(name, d, where);
}

Json *definition(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member || id.pkg[0]) return NULL;
  Doc *where;
  const Def *df = find_def(d, id.name, id.start, &where);
  if (!df) return NULL;
  return location(where, df->start, df->end);
}

// a package function: its source, as the worker writes it (~/.cache/rls/src/<pkg>_<ver>/<fn>.R)
typedef struct {
  Json *id;
  char path[4096];
} SrcReq;

static void respond_file(Json *id, const char *path) {
  char *uri = path_to_uri(path);
  Json *l = json_obj();
  json_set(l, "uri", json_str(uri));
  Json *r = json_set(l, "range", json_obj());
  json_set(r, "start", json_obj());
  json_set(json_get(r, "start"), "line", json_num(1));
  json_set(json_get(r, "start"), "character", json_num(0));
  json_set(r, "end", json_clone(json_get(r, "start")));
  free(uri);
  lsp_respond(id, l);
}

static void on_source(void *ud, bool ok, const char *result) {
  SrcReq *r = ud;
  if (request_cancelled(r->id)) request_forget(r->id);
  else if (ok && file_mtime_ns(r->path) >= 0) respond_file(r->id, r->path);
  else lsp_respond(r->id, NULL);
  json_free(r->id);
  free(r);
}

// responds with the source of the package function `name` (pkg_hint: pkg::name); false (no
// response) if it isn't one
bool package_source_request(Doc *d, const char *pkg_hint, const char *name, Json *id) {
  char pkg[128] = "";
  const Export *x = package_export(d, pkg_hint, name, pkg, sizeof pkg);
  Package *p = x && x->kind == EXP_FUNCTION ? index_package(pkg) : NULL;
  if (!p) return false;
  SrcReq *r = calloc(1, sizeof *r);
  const char *xdg = getenv("XDG_CACHE_HOME");
  char safe[256];
  size_t k = 0;
  for (const char *s = name; *s && k < sizeof safe - 1; s++)
    safe[k++] = (*s == '/' || *s == '\\' || (unsigned char)*s < 0x20) ? '_' : *s;
  safe[k] = 0;
  if (safe[0] == '.') safe[0] = '_'; // (no hidden files, no ..)
  if (xdg && *xdg) snprintf(r->path, sizeof r->path, "%s/rls/src/%s_%s/%s.R", xdg, p->name, p->version, safe);
  else snprintf(r->path, sizeof r->path, "%s/.cache/rls/src/%s_%s/%s.R", getenv("HOME") ? getenv("HOME") : "/tmp", p->name, p->version, safe);
  if (file_mtime_ns(r->path) >= 0) {
    respond_file(id, r->path);
    free(r);
    return true;
  }
  if (!worker_alive()) {
    free(r);
    return false;
  }
  r->id = json_clone(id);
  const char *args[] = {p->name, name, r->path};
  worker_call("source", args, 3, 5000, on_source, r);
  return true;
}

void definition_request(Doc *d, uint32_t off, Json *id) {
  Json *loc = definition(d, off);
  if (loc) {
    lsp_respond(id, loc);
    return;
  }
  Ident ident;
  if (!ident_at(d, off, &ident) || ident.member || !package_source_request(d, ident.pkg, ident.name, id))
    lsp_respond(id, NULL);
}

// ---------------------------------------------------------------------------------------------
// references, highlights, rename

typedef struct {
  const char *name;
  int local;        // the scope of a binding in a function (only in `doc`), else -1: a global one
  Doc *doc;
  Json *out;
  bool include_decl;
  bool highlight;
} RefQuery;

static void push_occurrence(RefQuery *q, Doc *d, uint32_t s, uint32_t e, bool write) {
  if (q->highlight) {
    Json *h = json_push(q->out, json_obj());
    json_set(h, "range", doc_range(d, s, e));
    json_set(h, "kind", json_num(write ? 3 : 2));
  } else {
    json_push(q->out, location(d, s, e));
  }
}

static void refs_in(Doc *d, void *ud) {
  RefQuery *q = ud;
  if (q->local >= 0 && d != q->doc) return;
  if (!same_project(q->doc, d)) return; // (files changed on disk: the rescan re-reads them)
  Analysis *a = d->an;
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (strcmp(df->name, q->name) != 0) continue;
    bool match = q->local >= 0 ? df->scope == q->local : df->scope == 0;
    if (match && (q->include_decl || q->highlight)) push_occurrence(q, d, df->start, df->end, true);
  }
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (strcmp(r->name, q->name) != 0) continue;
    const Def *df = resolve_in(a, r->name, r->start, r->scope);
    bool match = q->local >= 0 ? df && df->scope == q->local : !df || df->scope == 0;
    if (match) push_occurrence(q, d, r->start, r->end, false);
  }
}

static bool ref_query(Doc *d, uint32_t off, RefQuery *q, Ident *id) {
  if (!d->open) doc_refresh_file(d); // (first: refreshing replaces its analysis)
  if (!ident_at(d, off, id) || id->member || id->pkg[0]) return false;
  const Def *df = resolve(d->an, id->name, id->start);
  q->name = id->name;
  // (a `<<-` in a function that sets an enclosing function's variable: that function's)
  q->local = df && df->scope != 0 ? df->scope : -1;
  q->doc = d;
  return true;
}

Json *references(Doc *d, uint32_t off, bool include_decl) {
  RefQuery q = {0};
  Ident id;
  if (!ref_query(d, off, &q, &id)) return NULL;
  q.out = json_arr();
  q.include_decl = include_decl;
  if (q.local >= 0) refs_in(d, &q);
  else doc_foreach(refs_in, &q);
  return q.out;
}

Json *highlights(Doc *d, uint32_t off) {
  RefQuery q = {0};
  Ident id;
  if (!ref_query(d, off, &q, &id)) return NULL;
  q.out = json_arr();
  q.highlight = true;
  refs_in(d, &q);
  return q.out;
}

Json *prepare_rename(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member || id.pkg[0]) return NULL;
  Doc *where;
  if (!find_def(d, id.name, id.start, &where)) return NULL; // (a package's: not ours to rename)
  Json *r = json_obj();
  json_set(r, "range", doc_range(d, id.start, id.end));
  json_set(r, "placeholder", json_str(id.name));
  return r;
}

// renaming a function's parameter: its name where it's an argument of that function, f(a = 3)
typedef struct {
  const Doc *home;  // where the function is defined
  const Def *fn;    // the function
  const char *param;
  Json *out;        // locations
} ArgQuery;

static void arg_names_in(Doc *d, void *ud) {
  ArgQuery *q = ud;
  if (!same_project(q->home, d)) return;
  if (d != q->home && q->fn->scope != 0) return; // (a local function: called only in its file)
  Analysis *a = d->an;
  bool any = false;
  for (int i = 0; i < a->nrefs && !any; i++)
    any = a->refs[i].call && !strcmp(a->refs[i].name, q->fn->name);
  if (!any) return;
  bool had = d->ntrees > 0;
  doc_ensure_trees(d);
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (!r->call || strcmp(r->name, q->fn->name) != 0) continue;
    // the call is this function's: its def here, or (another file) no def of the name there
    const Def *df = resolve_in(a, r->name, r->start, r->scope);
    if (d == q->home ? df != q->fn : df != NULL) continue;
    TSNode root = doc_root_at(d, r->start);
    if (ts_node_is_null(root)) continue;
    TSNode n = ts_node_descendant_for_byte_range(root, r->start, r->end);
    TSNode call = ts_node_parent(n);
    if (ts_node_is_null(call) || strcmp(ts_node_type(call), "call") != 0) continue;
    TSNode fn = ts_node_child_by_field_name(call, "function", 8);
    if (ts_node_start_byte(fn) != r->start || ts_node_end_byte(fn) != r->end) continue;
    TSNode args = ts_node_child_by_field_name(call, "arguments", 9);
    uint32_t na = ts_node_named_child_count(args);
    for (uint32_t k = 0; k < na; k++) {
      TSNode arg = ts_node_named_child(args, k);
      TSNode name = ts_node_child_by_field_name(arg, "name", 4);
      if (ts_node_is_null(name) || strcmp(ts_node_type(name), "identifier") != 0) continue;
      char nm[256];
      node_text(d, name, nm, sizeof nm);
      size_t l = strlen(nm);
      if (l >= 2 && nm[0] == '`' && nm[l - 1] == '`') {
        memmove(nm, nm + 1, l - 2);
        nm[l - 2] = 0;
      }
      if (!strcmp(nm, q->param)) json_push(q->out, location(d, ts_node_start_byte(name), ts_node_end_byte(name)));
    }
  }
  if (!had) doc_release_trees(d);
}

Json *rename_symbol(Doc *d, uint32_t off, const char *new_name, const char **why) {
  RefQuery q = {0};
  Ident id;
  *why = "nothing to rename here";
  if (!*new_name || strchr(new_name, '`') || strchr(new_name, '\n') || strlen(new_name) > 400) {
    *why = "not a name";
    return NULL;
  }
  if (r_reserved(new_name)) { // (`if` <- 1 would do, but nobody wants it)
    *why = "a reserved word in R";
    return NULL;
  }
  if (!ref_query(d, off, &q, &id)) return NULL;
  Doc *where;
  if (!find_def(d, id.name, id.start, &where)) return NULL; // (a package's: not ours to rename)
  q.out = json_arr();
  q.include_decl = true;
  if (q.local >= 0) refs_in(d, &q);
  else doc_foreach(refs_in, &q);
  // a parameter: also where it's named in calls of its function
  const Def *df = resolve(d->an, id.name, id.start);
  if (df && df->kind == SYM_PARAM && df->scope > 0 && d->an->scopes[df->scope].def >= 0) {
    ArgQuery aq = {d, &d->an->defs[d->an->scopes[df->scope].def], id.name, q.out};
    if (aq.fn->kind == SYM_FUNC) doc_foreach(arg_names_in, &aq);
  }
  // locations -> {changes: {uri: [edits]}}
  Json *changes = json_obj();
  char text[512];
  snprintf(text, sizeof text, r_syntactic(new_name) ? "%s" : "`%s`", new_name);
  for (Json *l = q.out->child; l; l = l->next) {
    const char *uri = json_get_str(l, "uri", "");
    Json *list = json_get(changes, uri);
    if (!list) list = json_set(changes, uri, json_arr());
    Json *e = json_push(list, json_obj());
    json_set(e, "range", json_clone(json_get(l, "range")));
    json_set(e, "newText", json_str(text));
  }
  json_free(q.out);
  Json *we = json_obj();
  json_set(we, "changes", changes);
  return we;
}

// ---------------------------------------------------------------------------------------------
// symbols

typedef struct Sym {
  Json *j;        // the DocumentSymbol
  uint32_t start, end;
  bool container; // a section: later symbols nest in it
} Sym;

static Json *doc_symbol(Doc *d, const char *name, int kind, const char *detail, uint32_t fs, uint32_t fe,
                        uint32_t ss, uint32_t se) {
  Json *s = json_obj();
  json_set(s, "name", json_str(name));
  if (detail) json_set(s, "detail", json_str(detail));
  json_set(s, "kind", json_num(kind));
  json_set(s, "range", doc_range(d, fs, fe));
  json_set(s, "selectionRange", doc_range(d, ss, se));
  return s;
}

// the defs of scope `scope` (first of each name), with functions' own defs as children
static void scope_symbols(Doc *d, int scope, Json *out, int depth) {
  Analysis *a = d->an;
  Map seen = {0};
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (df->scope != scope || df->kind == SYM_PARAM || map_has(&seen, df->name)) continue;
    if (df->kind == SYM_FOR && depth > 0) continue;
    map_put(&seen, df->name, (void *)1);
    char detail[300] = "";
    if (df->sig) snprintf(detail, sizeof detail, "function(%s)", df->sig);
    Json *s = doc_symbol(d, df->name, df->kind == SYM_FUNC ? 12 : 13, detail[0] ? detail : NULL, df->full_start,
                         df->full_end, df->start, df->end);
    if (df->kind == SYM_FUNC && depth < 4) {
      for (int k = 1; k < a->nscopes; k++)
        if (a->scopes[k].def == i) {
          Json *kids = json_arr();
          scope_symbols(d, k, kids, depth + 1);
          if (kids->child) json_set(s, "children", kids);
          else json_free(kids);
        }
    }
    json_push(out, s);
  }
  map_clear(&seen, NULL);
}

static int by_start(const void *a, const void *b) {
  const Sym *x = a, *y = b;
  return x->start < y->start ? -1 : x->start > y->start ? 1 : 0;
}

Json *document_symbols(Doc *d) {
  Json *flat = json_arr();
  scope_symbols(d, 0, flat, 0);
  Analysis *a = d->an;
  int n = (int)json_len(flat) + a->nsections + d->nchunks, k = 0;
  Sym *syms = calloc((size_t)n + 1, sizeof *syms);
  for (Json *s = flat->child, *next; s; s = next) {
    next = s->next;
    s->next = NULL;
    uint32_t st = doc_offset(d, json_get(json_get(s, "range"), "start"));
    uint32_t en = doc_offset(d, json_get(json_get(s, "range"), "end"));
    syms[k++] = (Sym){s, st, en, false};
  }
  flat->child = flat->last = NULL;
  json_free(flat);
  // sections (# Title ----): each holds what follows, up to the next of its level or higher
  for (int i = 0; i < a->nsections; i++) {
    uint32_t end = d->len;
    for (int j = i + 1; j < a->nsections; j++)
      if (a->sections[j].level <= a->sections[i].level) {
        end = a->sections[j].start;
        break;
      }
    while (end > a->sections[i].end && (d->text[end - 1] == '\n' || d->text[end - 1] == ' ')) end--;
    Json *s = doc_symbol(d, a->sections[i].name, 15, NULL, a->sections[i].start, end, a->sections[i].start,
                         a->sections[i].end);
    syms[k++] = (Sym){s, a->sections[i].start, end, true};
  }
  // chunks with labels
  for (int i = 0; i < d->nchunks; i++) {
    if (!d->chunks[i].label) continue;
    uint32_t s = d->lines[d->chunks[i].header];
    int el = d->chunks[i].end < d->nlines ? d->chunks[i].end : d->nlines - 1;
    uint32_t e = d->lines[el];
    uint32_t he = d->chunks[i].header + 1 < d->nlines ? d->lines[d->chunks[i].header + 1] - 1 : d->len;
    syms[k++] = (Sym){doc_symbol(d, d->chunks[i].label, 2, "chunk", s, e > s ? e : s, s, he), s, e, true};
  }
  qsort(syms, (size_t)k, sizeof *syms, by_start);
  Json *root = json_arr();
  Sym *stack[64];
  int depth = 0;
  for (int i = 0; i < k; i++) {
    while (depth > 0 && syms[i].start >= stack[depth - 1]->end) depth--;
    if (depth > 0) {
      Json *kids = json_get(stack[depth - 1]->j, "children");
      if (!kids) kids = json_set(stack[depth - 1]->j, "children", json_arr());
      json_push(kids, syms[i].j);
    } else {
      json_push(root, syms[i].j);
    }
    if (syms[i].container && depth < 64) stack[depth++] = &syms[i];
  }
  free(syms);
  return root;
}

typedef struct {
  const char *query;
  Json *out;
  int n;
} WsQuery;

static bool fuzzy(const char *name, const char *q) {
  for (; *q; q++) {
    while (*name && tolower((unsigned char)*name) != tolower((unsigned char)*q)) name++;
    if (!*name) return false;
    name++;
  }
  return true;
}

static void ws_symbols_in(Doc *d, void *ud) {
  WsQuery *w = ud;
  Analysis *a = d->an;
  for (int i = 0; i < a->ndefs && w->n < 500; i++) {
    const Def *df = &a->defs[i];
    if (df->scope != 0 || df->kind == SYM_FOR || !fuzzy(df->name, w->query)) continue;
    Json *s = json_push(w->out, json_obj());
    json_set(s, "name", json_str(df->name));
    json_set(s, "kind", json_num(df->kind == SYM_FUNC ? 12 : 13));
    json_set(s, "location", location(d, df->start, df->end));
    w->n++;
  }
}

Json *workspace_symbols(const char *query) {
  WsQuery w = {query ? query : "", json_arr(), 0};
  doc_foreach(ws_symbols_in, &w);
  return w.out;
}

// ---------------------------------------------------------------------------------------------
// help pages (from the worker, cached)

static Map help_cache; // "pkg::topic" -> char* (Markdown; "" if none)

typedef struct {
  Json *id;
  char *head; // what's known without R (Markdown)
  char key[300];
  void (*finish)(void *, const char *); // completion resolve
  void *ud;
} HelpReq;

const char *help_cached(const char *pkg, const char *topic, const char *mode) {
  char key[300];
  snprintf(key, sizeof key, "%s::%s::%s", pkg, topic, mode);
  return map_get(&help_cache, key);
}

static void hover_respond(Json *id, const char *md) {
  if (request_cancelled(id)) {
    request_forget(id);
    return;
  }
  if (!md || !*md) {
    lsp_respond(id, NULL);
    return;
  }
  Json *h = json_obj();
  Json *c = json_set(h, "contents", json_obj());
  json_set(c, "kind", json_str("markdown"));
  json_set(c, "value", json_str(md));
  lsp_respond(id, h);
}

static void on_help(void *ud, bool ok, const char *result) {
  HelpReq *r = ud;
  if (ok) map_put(&help_cache, r->key, strdup(result));
  const char *doc = ok ? result : "";
  if (r->finish) {
    r->finish(r->ud, doc);
  } else {
    Str b = {0};
    str_cat(&b, r->head);
    if (*doc) {
      str_cat(&b, "\n\n---\n");
      str_cat(&b, doc);
    }
    hover_respond(r->id, b.s);
    free(b.s);
    json_free(r->id);
  }
  free(r->head);
  free(r);
}

// fetches a help page, then calls finish(ud, markdown) (on the main thread; "" if none)
void help_fetch(const char *pkg, const char *topic, const char *mode, void (*finish)(void *, const char *), void *ud) {
  const char *c = help_cached(pkg, topic, mode);
  if (c) {
    finish(ud, c);
    return;
  }
  HelpReq *r = calloc(1, sizeof *r);
  snprintf(r->key, sizeof r->key, "%s::%s::%s", pkg, topic, mode);
  r->finish = finish;
  r->ud = ud;
  char width[16];
  snprintf(width, sizeof width, "%d", g_doc_width);
  const char *args[] = {pkg, topic, width, mode};
  worker_call("help", args, 4, 4000, on_help, r);
}

// the package that `name` comes from, as the document sees it ("" if none)
const Export *package_export(const Doc *d, const char *pkg_hint, const char *name, char *pkg_out, size_t n) {
  if (pkg_hint && *pkg_hint) {
    snprintf(pkg_out, n, "%s", pkg_hint);
    return index_find(pkg_hint, name);
  }
  Package *att[128];
  int na = index_attached(d, att, 128);
  for (int i = 0; i < na; i++) {
    if (!index_ensure(att[i])) continue;
    const Export *x = map_get(&att[i]->by_name, name);
    if (x) {
      snprintf(pkg_out, n, "%s", att[i]->name);
      return x;
    }
  }
  return NULL;
}

static void append_names(Str *b, char **names, int n) {
  if (n <= 0) return;
  str_cat(b, "\n\n");
  for (int i = 0; i < n && i < 40; i++) str_fmt(b, "%s`%s`", i ? ", " : "", names[i]);
  if (n > 40) str_fmt(b, ", … (%d)", n);
}

void hover(Doc *d, uint32_t off, Json *id) {
  Ident ident;
  if (!ident_at(d, off, &ident)) {
    lsp_respond(id, NULL);
    return;
  }
  console_refresh();
  Str b = {0};
  if (ident.member) { // x$col: what the console knows of x
    lsp_respond(id, NULL);
    return;
  }
  if (!ident.pkg[0]) {
    Doc *where;
    const Def *df = find_def(d, ident.name, ident.start, &where);
    const CObj *co = console_find(ident.name);
    if (df) {
      // (a function: no signature, its documentation has it; just what and where)
      if (df->kind == SYM_FUNC) str_cat(&b, "function");
      else if (df->kind == SYM_PARAM) str_fmt(&b, "```r\n%s\n```\nparameter", df->name);
      else str_fmt(&b, "```r\n%s\n```", df->name);
      if (where != d) {
        const char *base = strrchr(where->path, '/');
        str_fmt(&b, "%s`%s`, line %d", df->kind == SYM_FUNC ? " in " : "\n\ndefined in ", base ? base + 1 : where->path,
                doc_line_of(where, df->start) + 1);
      }
      if (df->ncols) append_names(&b, df->cols, df->ncols);
      char *rd = df->kind == SYM_FUNC || df->kind == SYM_VAR ? roxygen_doc(where, df) : NULL;
      if (rd) {
        str_cat(&b, "\n\n---\n");
        str_cat(&b, rd);
        free(rd);
      }
    }
    if (co && (!df || df->scope == 0)) {
      str_fmt(&b, "%s`%s`: %s", b.len ? "\n\n---\n" : "", co->name, co->summary);
      char **names;
      int nn = console_names(co->name, &names);
      append_names(&b, names, nn);
    }
    if (b.len) {
      hover_respond(id, b.s);
      free(b.s);
      return;
    }
  }
  char pkg[128] = "";
  const Export *x = package_export(d, ident.pkg, ident.name, pkg, sizeof pkg);
  if (!x && !ident.pkg[0]) {
    lsp_respond(id, NULL);
    return;
  }
  // (no signature: the help page's Usage has it)
  str_fmt(&b, "`%s`%s%s", pkg, x && x->cls ? ", " : "", x && x->cls ? x->cls : "");
  const char *cached = help_cached(pkg, ident.name, "full");
  if (cached || !worker_alive()) {
    if (cached && *cached) {
      str_cat(&b, "\n\n---\n");
      str_cat(&b, cached);
    }
    hover_respond(id, b.s);
    free(b.s);
    return;
  }
  HelpReq *r = calloc(1, sizeof *r);
  r->id = json_clone(id);
  r->head = str_take(&b);
  snprintf(r->key, sizeof r->key, "%s::%s::full", pkg, ident.name);
  char width[16];
  snprintf(width, sizeof width, "%d", g_doc_width);
  const char *args[] = {pkg, ident.name, width, "full"};
  worker_call("help", args, 4, 3000, on_help, r);
}

// ---------------------------------------------------------------------------------------------
// signature help

// the parameters of `fn` as the document sees it: "x, y = 2"; NULL if unknown
const char *function_signature(Doc *d, const char *pkg, const char *fn, uint32_t off, char *src, size_t nsrc) {
  if (!pkg || !*pkg) {
    Doc *where;
    const Def *df = find_def(d, fn, off, &where);
    if (df && df->kind == SYM_FUNC) {
      snprintf(src, nsrc, "%s", where == d ? "" : "workspace");
      return df->sig ? df->sig : "";
    }
    const CObj *co = console_find(fn);
    if (co && co->is_fun) {
      snprintf(src, nsrc, "console");
      return co->sig ? co->sig : "";
    }
  }
  char p[128] = "";
  const Export *x = package_export(d, pkg, fn, p, sizeof p);
  if (x && x->kind == EXP_FUNCTION) {
    snprintf(src, nsrc, "%s", p);
    return x->sig ? x->sig : "";
  }
  return NULL;
}

// splits "x, y = f(a, b), ..." at top-level commas; returns the count; starts/ends in `sig`
int split_params(const char *sig, int *starts, int *ends, int max) {
  int n = 0, depth = 0;
  const char *p = sig;
  char quote = 0;
  int s = 0;
  for (int i = 0;; i++) {
    char c = p[i];
    if (quote) {
      if (c == '\\' && p[i + 1]) i++;
      else if (c == quote) quote = 0;
      if (c) continue;
    }
    if (c == '"' || c == '\'' || c == '`') quote = c;
    else if (c == '(' || c == '[' || c == '{') depth++;
    else if (c == ')' || c == ']' || c == '}') depth--;
    if ((c == ',' && depth == 0) || !c) {
      int a = s, b = i;
      while (a < b && p[a] == ' ') a++;
      while (b > a && p[b - 1] == ' ') b--;
      if (b > a && n < max) {
        starts[n] = a;
        ends[n] = b;
        n++;
      }
      s = i + 1;
      if (!c) break;
    }
  }
  return n;
}

// a parameter's name (up to " =")
void param_name(const char *sig, int s, int e, char *out, size_t n) {
  int k = s;
  while (k < e && sig[k] != ' ' && sig[k] != '=') k++;
  size_t len = (size_t)(k - s) < n - 1 ? (size_t)(k - s) : n - 1;
  memcpy(out, sig + s, len);
  out[len] = 0;
}

static int utf16_len(const char *s, int bytes) {
  int u = 0;
  for (int i = 0; i < bytes;) {
    unsigned char c = (unsigned char)s[i];
    int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    u += n == 4 ? 2 : 1;
    i += n;
  }
  return u;
}

void signature_help(Doc *d, uint32_t off, Json *id) {
  CallCtx c;
  console_refresh();
  if (!call_context(d, off, &c) || !c.fn[0]) {
    lsp_respond(id, NULL);
    return;
  }
  char src[128];
  const char *sig = function_signature(d, c.pkg, c.fn, off, src, sizeof src);
  if (!sig) {
    lsp_respond(id, NULL);
    return;
  }
  Str label = {0};
  str_fmt(&label, "%s(", c.fn);
  int base = (int)label.len;
  str_cat(&label, sig);
  str_ch(&label, ')');
  int st[128], en[128];
  int np = split_params(sig, st, en, 128);
  Json *params = json_arr();
  int active = -1;
  // the argument the cursor is in: by name, else the next unused positional parameter
  bool used[128] = {0};
  for (int i = 0; i < np; i++) {
    char nm[64];
    param_name(sig, st[i], en[i], nm, sizeof nm);
    for (int k = 0; k < c.nused; k++)
      if (!strcmp(c.used[k], nm)) used[i] = true;
  }
  if (c.current[0]) {
    for (int i = 0; i < np && active < 0; i++) {
      char nm[64];
      param_name(sig, st[i], en[i], nm, sizeof nm);
      if (!strcmp(nm, c.current)) active = i;
    }
  }
  if (active < 0) {
    int positional = c.arg_index - c.named_before; // (named arguments don't take positions)
    for (int i = 0; i < np; i++) {
      char nm[64];
      param_name(sig, st[i], en[i], nm, sizeof nm);
      if (!strcmp(nm, "...")) {
        active = i;
        break;
      }
      if (used[i]) continue;
      if (positional-- == 0) {
        active = i;
        break;
      }
    }
  }
  // the user's own function: its roxygen documentation
  Roxy rx = {0};
  bool have_rx = false;
  if (!c.pkg[0] && (!src[0] || !strcmp(src, "workspace"))) {
    Doc *where;
    const Def *df = find_def(d, c.fn, off, &where);
    if (df && df->kind == SYM_FUNC) have_rx = roxygen_parse(where, df, &rx);
  }
  for (int i = 0; i < np; i++) {
    Json *p = json_push(params, json_obj());
    Json *l = json_set(p, "label", json_arr());
    json_push(l, json_num(utf16_len(label.s, base + st[i])));
    json_push(l, json_num(utf16_len(label.s, base + en[i])));
    char nm[64];
    param_name(sig, st[i], en[i], nm, sizeof nm);
    const char *pd = have_rx ? roxygen_param(&rx, nm) : NULL;
    if (pd && *pd) {
      Json *doc = json_set(p, "documentation", json_obj());
      json_set(doc, "kind", json_str("markdown"));
      json_set(doc, "value", json_str(pd));
    }
  }
  Json *res = json_obj();
  Json *sigs = json_set(res, "signatures", json_arr());
  Json *si = json_push(sigs, json_obj());
  json_set(si, "label", json_str(label.s));
  if (src[0] || (have_rx && rx.title)) {
    Json *doc = json_set(si, "documentation", json_obj());
    json_set(doc, "kind", json_str("markdown"));
    Str buf = {0};
    if (have_rx && rx.title) str_cat(&buf, rx.title);
    if (src[0]) str_fmt(&buf, "%s`%s`", buf.len ? "\n\n" : "", src);
    json_set(doc, "value", json_str(buf.s));
    free(buf.s);
  }
  roxygen_free(&rx);
  json_set(si, "parameters", params);
  if (active >= 0) json_set(si, "activeParameter", json_num(active));
  json_set(res, "activeSignature", json_num(0));
  if (active >= 0) json_set(res, "activeParameter", json_num(active));
  free(label.s);
  lsp_respond(id, res);
}
