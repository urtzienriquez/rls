// Completion: the context at the cursor (a call's arguments, x$, pkg::, a string), and the
// candidates: arguments, columns, local and global variables, the console's objects, packages'
// exports.
#define _GNU_SOURCE
#include "rls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// ---------------------------------------------------------------------------------------------
// text scanning (the tree is often broken while typing: this works on the text)

static uint32_t line_end_of(const Doc *d, int line) {
  return line + 1 < d->nlines ? d->lines[line + 1] - 1 : d->len;
}

// where a line's comment starts (or its end), skipping strings on the line
static uint32_t comment_start(const Doc *d, int line) {
  uint32_t s = d->lines[line], e = line_end_of(d, line);
  char q = 0;
  for (uint32_t i = s; i < e; i++) {
    char c = d->rtext[i];
    if (q) {
      if (c == '\\') i++;
      else if (c == q) q = 0;
    } else if (c == '"' || c == '\'' || c == '`') {
      q = c;
    } else if (c == '#') {
      return i;
    }
  }
  return e;
}

// is `off` inside a string (on its line)? its opening quote's offset in *start
static bool in_string(const Doc *d, uint32_t off, uint32_t *start) {
  int line = doc_line_of(d, off);
  char q = 0;
  uint32_t qs = 0;
  for (uint32_t i = d->lines[line]; i < off; i++) {
    char c = d->rtext[i];
    if (q) {
      if (c == '\\') i++;
      else if (c == q) q = 0;
    } else if (c == '"' || c == '\'') {
      q = c;
      qs = i;
    } else if (c == '#') {
      return false;
    }
  }
  if (q) *start = qs;
  return q != 0;
}

static uint32_t skip_ws_back(const Doc *d, uint32_t p) {
  while (p > 0 && isspace((unsigned char)d->rtext[p - 1])) p--;
  return p;
}

// the identifier ending at p (backticks allowed); its start in *s
static bool ident_before(const Doc *d, uint32_t p, uint32_t *s, char *out, size_t n) {
  uint32_t e = p;
  if (p > 0 && d->rtext[p - 1] == '`') {
    uint32_t k = p - 1;
    while (k > 0 && d->rtext[k - 1] != '`' && d->rtext[k - 1] != '\n') k--;
    if (k == 0 || d->rtext[k - 1] != '`') return false;
    *s = k - 1;
    size_t len = (p - 1 - k) < n - 1 ? (p - 1 - k) : n - 1;
    memcpy(out, d->rtext + k, len);
    out[len] = 0;
    return len > 0;
  }
  while (p > 0 && is_ident_char((unsigned char)d->rtext[p - 1])) p--;
  if (p == e || isdigit((unsigned char)d->rtext[p])) return false;
  if (d->rtext[p] == '.' && p + 1 < e && isdigit((unsigned char)d->rtext[p + 1])) return false;
  *s = p;
  size_t len = e - p < n - 1 ? e - p : n - 1;
  memcpy(out, d->rtext + p, len);
  out[len] = 0;
  return true;
}

static bool ends_with_at(const Doc *d, uint32_t p, const char *s) {
  size_t n = strlen(s);
  return p >= n && memcmp(d->rtext + p - n, s, n) == 0;
}

// skips back over a balanced (...) ending at p (rtext[p-1] == ')'); returns the "(" offset
static bool skip_parens_back(const Doc *d, uint32_t p, uint32_t *open) {
  int depth = 0;
  for (uint32_t i = p; i > 0; i--) {
    char c = d->rtext[i - 1];
    if (c == ')' || c == ']' || c == '}') depth++;
    else if (c == '(' || c == '[' || c == '{') {
      if (--depth == 0) {
        *open = i - 1;
        return true;
      }
    } else if (c == '"' || c == '\'') {
      uint32_t k = i - 1;
      while (k > 0 && !(d->rtext[k - 1] == c && (k < 2 || d->rtext[k - 2] != '\\'))) k--;
      if (k == 0) return false;
      i = k;
    }
  }
  return false;
}

static bool in_list(const char *s, const char **list);

// the names a call's arguments give: mutate(a = 1, `b c` = 2) -> a, `b c` (into c->created)
static void created_names(const Doc *d, const char *fn, uint32_t open, uint32_t close, CallCtx *c) {
  static const char *makers[] = {"mutate", "transmute", "summarise", "summarize", "reframe", "rename", "count",
                                 "add_count", "tally", "add_tally", "mutate_at", "group_by", NULL};
  if (!c || !in_list(fn, makers)) return;
  bool named_n = false;
  int depth = 0;
  uint32_t seg = open + 1;
  for (uint32_t j = open + 1; j <= close; j++) {
    char ch = d->rtext[j];
    if (ch == '"' || ch == '\'') { // (skip the string)
      for (j++; j < close && d->rtext[j] != ch; j++)
        if (d->rtext[j] == '\\') j++;
      continue;
    }
    if (ch == '(' || ch == '[' || ch == '{') depth++;
    else if ((ch == ')' || ch == ']' || ch == '}') && j < close) depth--;
    if (depth == 0 && (ch == ',' || j == close)) {
      // the segment [seg, j): name = ...?
      uint32_t a = seg;
      while (a < j && isspace((unsigned char)d->rtext[a])) a++;
      uint32_t b = a;
      if (b < j && d->rtext[b] == '`') {
        b++;
        while (b < j && d->rtext[b] != '`') b++;
        if (b < j) b++;
      } else {
        while (b < j && is_ident_char((unsigned char)d->rtext[b])) b++;
      }
      uint32_t k = b;
      while (k < j && isspace((unsigned char)d->rtext[k])) k++;
      if (b > a && k + 1 < j && d->rtext[k] == '=' && d->rtext[k + 1] != '=' && b - a < 64 && c->ncreated < 24) {
        uint32_t s = a, e = b;
        if (d->rtext[s] == '`') s++, e--;
        snprintf(c->created[c->ncreated++], 64, "%.*s", (int)(e - s), d->rtext + s);
        named_n |= e - s == 4 && !strncmp(d->rtext + s, "name", 4);
      }
      seg = j + 1;
    }
  }
  if ((!strcmp(fn, "count") || !strcmp(fn, "add_count") || !strcmp(fn, "tally") || !strcmp(fn, "add_tally")) &&
      !named_n && c->ncreated < 24)
    snprintf(c->created[c->ncreated++], 64, "n");
}

// a pipeline's first value: `df |> f() |> g(` -> "df"; p is right before the last pipe. The columns
// the steps between make: into c->created (if c)
static bool pipeline_head(const Doc *d, uint32_t p, char *out, size_t n, CallCtx *cc) {
  for (int guard = 0; guard < 50; guard++) {
    p = skip_ws_back(d, p);
    uint32_t s;
    char name[256];
    bool call = false;
    uint32_t open = 0, close = 0;
    if (p > 0 && d->rtext[p - 1] == ')') {
      close = p - 1;
      if (!skip_parens_back(d, p, &open)) return false;
      p = skip_ws_back(d, open);
      call = true;
    }
    if (!ident_before(d, p, &s, name, sizeof name)) return false;
    if (call) created_names(d, name, open, close, cc);
    if (s >= 2 && d->rtext[s - 1] == ':' && d->rtext[s - 2] == ':') { // pkg::f(
      uint32_t s2;
      char pkg[128];
      uint32_t q = s - 2;
      if (q > 0 && d->rtext[q - 1] == ':') q--;
      if (ident_before(d, q, &s2, pkg, sizeof pkg)) s = s2;
    }
    uint32_t before = skip_ws_back(d, s);
    if (ends_with_at(d, before, "|>")) p = before - 2;
    else if (ends_with_at(d, before, "%>%")) p = before - 3;
    else {
      if (call) return false; // (read.csv(...) |> ...: unknown)
      snprintf(out, n, "%s", name);
      return true;
    }
  }
  return false;
}

static const char *data_functions[] = {
    "select", "rename", "mutate", "filter", "arrange", "summarise", "summarize", "group_by", "ungroup",
    "transmute", "count", "tally", "distinct", "pull", "relocate", "reframe", "slice_max", "slice_min",
    "add_count", "rename_with", "across", "pivot_longer", "pivot_wider", "separate", "unite", "drop_na",
    "fill", "replace_na", "nest", "unnest", "with", "within", "subset", "transform", "aes", "vars",
    "facet_wrap", "facet_grid", "xtabs", "aggregate", NULL};
static const char *nested_functions[] = {"aes", "vars", "across", "c", "desc", NULL}; // data: the enclosing call's

static bool in_list(const char *s, const char **list) {
  for (int i = 0; list[i]; i++)
    if (!strcmp(s, list[i])) return true;
  return false;
}

static bool is_data_function(const char *fn) {
  if (in_list(fn, data_functions)) return true;
  Json *extra = json_get(g_init_options, "dataFunctions");
  for (Json *c = extra ? extra->child : NULL; c; c = c->next)
    if (c->type == J_STR && !strcmp(c->s, fn)) return true;
  return false;
}

static bool call_context_at(const Doc *d, uint32_t off, CallCtx *c, int depth_guard);

bool call_context(const Doc *d, uint32_t off, CallCtx *c) { return call_context_at(d, off, c, 0); }

static bool call_context_at(const Doc *d, uint32_t off, CallCtx *c, int depth_guard) {
  memset(c, 0, sizeof *c);
  if (!doc_in_r(d, off)) return false;
  int line = doc_line_of(d, off);
  if (comment_start(d, line) < off) return false;
  int depth = 0;
  uint32_t seg_end = off; // the end of the argument being scanned
  int first_line = line - 200 < 0 ? 0 : line - 200;
  for (int l = line; l >= first_line; l--) {
    uint32_t ls = d->lines[l];
    uint32_t le = l == line ? off : line_end_of(d, l);
    uint32_t cs = comment_start(d, l);
    if (cs < le) le = cs;
    for (uint32_t j = le; j > ls; j--) {
      char ch = d->rtext[j - 1];
      if (ch == '"' || ch == '\'' || ch == '`') {
        uint32_t m = j - 1; // the closing quote; find the opening one on this line
        bool found = false;
        while (m > ls) {
          m--;
          if (d->rtext[m] == ch && (m == 0 || d->rtext[m - 1] != '\\')) {
            found = true;
            break;
          }
        }
        if (!found) break; // (unbalanced on this line)
        j = m + 1;         // (the loop's j-- lands right before the opening quote)
        continue;
      }
      if (ch == ')' || ch == ']' || ch == '}') {
        depth++;
      } else if (ch == '(' || ch == '[' || ch == '{') {
        if (depth > 0) {
          depth--;
          continue;
        }
        if (ch != '(') return false;
        uint32_t o = j - 1;
        uint32_t p = skip_ws_back(d, o), s;
        if (!ident_before(d, p, &s, c->fn, sizeof c->fn)) return false;
        if (!strcmp(c->fn, "function") || !strcmp(c->fn, "if") || !strcmp(c->fn, "for") ||
            !strcmp(c->fn, "while") || !strcmp(c->fn, "switch")) {
          if (strcmp(c->fn, "switch") != 0) {
            c->fn[0] = 0;
            return false;
          }
        }
        c->open = o;
        uint32_t fs = s;
        if (s >= 2 && d->rtext[s - 1] == ':' && d->rtext[s - 2] == ':') {
          uint32_t q = s - 2, s2;
          if (q > 0 && d->rtext[q - 1] == ':') q--;
          if (ident_before(d, q, &s2, c->pkg, sizeof c->pkg)) fs = s2;
        }
        // the data: a pipe's left side, else data = , else the first argument
        uint32_t before = skip_ws_back(d, fs);
        bool piped = false;
        if (ends_with_at(d, before, "|>")) piped = pipeline_head(d, before - 2, c->data, sizeof c->data, c) || true;
        else if (ends_with_at(d, before, "%>%")) piped = pipeline_head(d, before - 3, c->data, sizeof c->data, c) || true;
        if (piped) c->arg_index++;
        if (!piped && !c->data[0] && c->arg_index > 0) { // f(df, ...: the first argument, if a name
          uint32_t a = o + 1;
          while (a < off && isspace((unsigned char)d->rtext[a])) a++;
          uint32_t b = a;
          while (b < off && is_ident_char((unsigned char)d->rtext[b])) b++;
          uint32_t k = b;
          while (k < off && isspace((unsigned char)d->rtext[k])) k++;
          if (b > a && k < off && d->rtext[k] == ',' && b - a < sizeof c->data) {
            memcpy(c->data, d->rtext + a, b - a);
            c->data[b - a] = 0;
          }
        }
        if (in_list(c->fn, nested_functions) && depth_guard < 5) { // aes( inside ggplot(df, ...
          CallCtx outer;
          if (call_context_at(d, o, &outer, depth_guard + 1) && outer.data[0]) snprintf(c->data, sizeof c->data, "%s", outer.data);
        }
        return true;
      } else if (depth == 0 && ch == ',') {
        c->arg_index++;
        seg_end = j - 1;
      } else if (depth == 0 && ch == '=' && j >= 2) {
        char prev = d->rtext[j - 2];
        char next = d->rtext[j];
        if (prev == '=' || prev == '<' || prev == '>' || prev == '!' || next == '=') continue;
        uint32_t s;
        char name[64];
        if (!ident_before(d, skip_ws_back(d, j - 1), &s, name, sizeof name)) continue;
        if (c->arg_index == 0) {
          snprintf(c->current, sizeof c->current, "%s", name);
        } else {
          if (c->nused < 32) snprintf(c->used[c->nused++], 64, "%s", name);
          c->named_before++;
          if (!strcmp(name, "data") && !c->data[0]) { // data = df
            uint32_t a = j;
            while (a < seg_end && isspace((unsigned char)d->rtext[a])) a++;
            uint32_t b = a;
            while (b < seg_end && is_ident_char((unsigned char)d->rtext[b])) b++;
            if (b > a && b - a < sizeof c->data) {
              memcpy(c->data, d->rtext + a, b - a);
              c->data[b - a] = 0;
            }
          }
        }
      }
    }
  }
  return false;
}

// ---------------------------------------------------------------------------------------------
// building the list

typedef struct {
  Json *items;
  Map seen;
  const char *prefix;
  size_t plen;
  int count;
  bool incomplete;
} Items;

enum { CK_TEXT = 1, CK_FUNCTION = 3, CK_FIELD = 5, CK_VARIABLE = 6, CK_MODULE = 9, CK_PROPERTY = 10,
       CK_KEYWORD = 14, CK_CONSTANT = 21 };

static bool matches(Items *it, const char *name) {
  return it->plen == 0 || strncasecmp(name, it->prefix, it->plen) == 0;
}

static Json *add_item(Items *it, const char *label, int kind, const char *detail, const char *sort,
                      const char *insert) {
  if (!matches(it, label) || map_has(&it->seen, label)) return NULL;
  if (it->count >= 1500) {
    it->incomplete = true;
    return NULL;
  }
  map_put(&it->seen, label, (void *)1);
  Json *x = json_push(it->items, json_obj());
  json_set(x, "label", json_str(label));
  json_set(x, "kind", json_num(kind));
  if (detail && *detail) json_set(x, "detail", json_str(detail));
  char st[300];
  snprintf(st, sizeof st, "%s%s", sort, label);
  json_set(x, "sortText", json_str(st));
  if (insert) json_set(x, "insertText", json_str(insert));
  it->count++;
  return x;
}

static bool syntactic(const char *s) {
  if (!*s || isdigit((unsigned char)*s) || *s == '_') return false;
  if (s[0] == '.' && isdigit((unsigned char)s[1])) return false;
  for (const char *p = s; *p; p++)
    if (!is_ident_char((unsigned char)*p)) return false;
  static const char *reserved[] = {"if", "else", "repeat", "while", "function", "for", "next", "break",
                                   "TRUE", "FALSE", "NULL", "Inf", "NaN", "NA", "in", NULL};
  return !in_list(s, reserved);
}

static void add_name(Items *it, const char *name, const char *detail, const char *sort, bool quoted) {
  if (quoted || syntactic(name)) {
    add_item(it, name, CK_FIELD, detail, sort, NULL);
  } else {
    char ins[600];
    snprintf(ins, sizeof ins, "`%s`", name);
    Json *x = add_item(it, name, CK_FIELD, detail, sort, ins);
    if (x) json_set(x, "filterText", json_str(name));
  }
}

static void add_pkg_item(Package *p, void *ud) {
  Items *it = ud;
  add_item(it, p->name, CK_MODULE, p->version, "5", NULL);
}

// help for completionItem/resolve
static void set_resolve(Json *item, const char *pkg, const char *topic) {
  if (!item) return;
  Json *data = json_set(item, "data", json_obj());
  json_set(data, "pkg", json_str(pkg));
  json_set(data, "topic", json_str(topic));
}

static void add_exports(Items *it, Package *p, const char *sort, bool pkg_detail) {
  if (!index_ensure(p)) {
    it->incomplete = true;
    return;
  }
  for (int i = 0; i < p->nexports; i++) {
    const Export *x = &p->exports[i];
    if (!matches(it, x->name)) continue;
    int kind = x->kind == EXP_FUNCTION ? CK_FUNCTION : x->kind == EXP_DATA ? CK_CONSTANT : CK_VARIABLE;
    const char *ins = NULL;
    char quoted[300];
    if (!syntactic(x->name)) {
      snprintf(quoted, sizeof quoted, "`%s`", x->name);
      ins = quoted;
    }
    Json *item = add_item(it, x->name, kind, pkg_detail ? p->name : NULL, sort, ins);
    if (!item) continue;
    if (x->kind == EXP_FUNCTION) { // (no signature: R has no overloads to tell apart)
      Json *ld = json_set(item, "labelDetails", json_obj());
      json_set(ld, "description", json_str(p->name));
    } else if (x->cls) {
      Json *ld = json_set(item, "labelDetails", json_obj());
      json_set(ld, "description", json_str(x->cls));
    }
    set_resolve(item, p->name, x->name);
  }
}

// the user's own function's documentation (roxygen), for completionItem/resolve
static void set_def_resolve(Json *item, const Doc *d, const Def *df, const char *arg) {
  if (!item) return;
  Json *data = json_set(item, "data", json_obj());
  json_set(data, "uri", json_str(d->uri));
  json_set(data, "def", json_num(df->start));
  if (arg) json_set(data, "arg", json_str(arg));
}

static void add_def(Items *it, const Doc *d, const Def *df, const char *sort, const char *detail) {
  int kind = df->kind == SYM_FUNC ? CK_FUNCTION : CK_VARIABLE;
  Json *x = add_item(it, df->name, kind, detail, sort, NULL);
  if (x && df->kind == SYM_FUNC && roxygen_block(d, doc_line_of(d, df->full_start)) >= 0) set_def_resolve(x, d, df, NULL);
}

typedef struct {
  Items *it;
  Doc *skip;
} WsItems;

static void ws_defs(Doc *d, void *ud) {
  WsItems *w = ud;
  if (d == w->skip || !same_project(w->skip, d)) return;
  const char *base = strrchr(d->path, '/');
  for (int i = 0; i < d->an->ndefs; i++) {
    const Def *df = &d->an->defs[i];
    if (df->scope == 0 && df->kind != SYM_PARAM && df->kind != SYM_FOR) add_def(w->it, d, df, "3", base ? base + 1 : NULL);
  }
}

static void console_item(const CObj *o, void *ud) {
  Items *it = ud;
  Json *item = add_item(it, o->name, o->is_fun ? CK_FUNCTION : CK_VARIABLE, o->summary, "4", NULL);
  if (item) {
    Json *ld = json_set(item, "labelDetails", json_obj());
    json_set(ld, "description", json_str(o->summary));
  }
}

// names under an object: the console's, else static ones (data.frame(a = ...)), else a package
// dataset's (from the worker, cached)
static Map dataset_names; // "pkg::name" -> char* ("\n"-separated; "" if none)

static void on_dataset_names(void *ud, bool ok, const char *result) {
  char *key = ud;
  map_put(&dataset_names, key, strdup(ok ? result : ""));
  free(key);
}

static void add_object_names(Items *it, Doc *d, const char *path, uint32_t off, const char *sort, bool quoted) {
  char **names;
  int n = console_names(path, &names);
  for (int i = 0; i < n; i++) add_name(it, names[i], path, sort, quoted);
  if (strchr(path, '$')) return;
  const Def *df = resolve(d->an, path, off);
  Doc *where = d;
  if (!df) df = workspace_find(path, d, &where);
  if (df) {
    for (int i = 0; i < df->ncols; i++) add_name(it, df->cols[i], path, sort, quoted);
    return;
  }
  if (n) return;
  // a package's dataset (iris, mtcars, penguins, ...)
  Package *att[128];
  int na = index_attached(d, att, 128);
  for (int i = 0; i < na; i++) {
    if (!index_ensure(att[i])) continue;
    const Export *x = map_get(&att[i]->by_name, path);
    if (!x || x->kind == EXP_FUNCTION) continue;
    char key[300];
    snprintf(key, sizeof key, "%s::%s", att[i]->name, path);
    const char *got = map_get(&dataset_names, key);
    if (!got) {
      if (worker_alive() && !map_has(&dataset_names, key)) {
        map_put(&dataset_names, key, NULL);
        const char *args[] = {att[i]->name, path};
        worker_call("names", args, 2, 5000, on_dataset_names, strdup(key));
      }
      it->incomplete = true;
      return;
    }
    char *copy = strdup(got);
    for (char *s, *l = strtok_r(copy, "\n", &s); l; l = strtok_r(NULL, "\n", &s)) add_name(it, l, path, sort, quoted);
    free(copy);
    return;
  }
}

// `a$b$` -> "a$b" (the object before a $ or @ at p)
static bool object_path(const Doc *d, uint32_t p, char *out, size_t n) {
  char parts[8][256];
  int np = 0;
  for (;;) {
    uint32_t s;
    if (np >= 8 || !ident_before(d, p, &s, parts[np], sizeof parts[0])) return false;
    np++;
    if (s > 0 && d->rtext[s - 1] == '$') {
      p = s - 1;
      continue;
    }
    break;
  }
  out[0] = 0;
  size_t len = 0;
  for (int i = np - 1; i >= 0; i--) {
    int k = snprintf(out + len, n - len, "%s%s", i == np - 1 ? "" : "$", parts[i]);
    if (k < 0 || (size_t)k >= n - len) return false; // (too long: no completion, not an overflow)
    len += (size_t)k;
  }
  return true;
}

static const char *keywords[] = {"if", "else", "for", "while", "repeat", "function", "return", "next",
                                 "break", "TRUE", "FALSE", "NULL", "NA", "NA_integer_", "NA_real_",
                                 "NA_character_", "Inf", "NaN", "in", NULL};

static void respond(Items *it, Json *id) {
  Json *r = json_obj();
  json_set(r, "isIncomplete", json_bool(it->incomplete));
  json_set(r, "items", it->items);
  map_clear(&it->seen, NULL);
  lsp_respond(id, r);
}

// ---------------------------------------------------------------------------------------------
// chunk options (#| key: value, ```{r key = value}, <<key = value>>=) and cross-references

static bool is_quarto(const Doc *d) {
  const char *e = strrchr(d->path, '.');
  return e && !strcasecmp(e, ".qmd");
}

static void set_text_edit(Json *x, const Doc *d, uint32_t s, uint32_t e, const char *text) {
  if (!x) return;
  Json *te = json_set(x, "textEdit", json_obj());
  json_set(te, "range", doc_range(d, s, e));
  json_set(te, "newText", json_str(text));
  json_set(x, "filterText", json_str(text));
}

static bool opt_char(char c) { return is_ident_char((unsigned char)c) || c == '-'; }

// option names (key mode) or one option's values (after "key:" / "key =")
static void option_items(Items *it, const Doc *d, uint32_t from, uint32_t off, bool quarto, bool header) {
  const ChunkOpt *opts;
  int n = chunk_options(quarto, &opts);
  const char *t = d->text;
  uint32_t sep = off;
  while (sep > from && t[sep - 1] != ':' && t[sep - 1] != '=') sep--;
  bool value = sep > from;
  uint32_t s = off;
  while (s > from && (opt_char(t[s - 1]) || (value && (t[s - 1] == '\'' || t[s - 1] == '"')))) s--;
  char prefix[128];
  snprintf(prefix, sizeof prefix, "%.*s", (int)(off - s < 120 ? off - s : 120), t + s);
  it->prefix = prefix;
  it->plen = strlen(prefix);
  if (value) { // key: |
    uint32_t ke = sep - 1;
    while (ke > from && t[ke - 1] == ' ') ke--;
    uint32_t ks = ke;
    while (ks > from && opt_char(t[ks - 1])) ks--;
    char key[128];
    snprintf(key, sizeof key, "%.*s", (int)(ke - ks < 120 ? ke - ks : 120), t + ks);
    for (int i = 0; i < n; i++) {
      if (strcmp(opts[i].name, key) != 0) continue;
      for (int k = 0; k < opts[i].nvalues; k++) {
        const char *v = opts[i].values[k];
        char sort[16];
        snprintf(sort, sizeof sort, "%03d", k % 1000);
        Json *x = add_item(it, v, CK_CONSTANT, NULL, sort, NULL);
        set_text_edit(x, d, s, off, v);
      }
    }
    return;
  }
  for (int i = 0; i < n; i++) {
    char ins[160];
    snprintf(ins, sizeof ins, "%s%s", opts[i].name, header ? " = " : ": ");
    Json *x = add_item(it, opts[i].name, CK_PROPERTY, NULL, "1", NULL);
    if (!x) continue;
    if (opts[i].desc && *opts[i].desc) {
      Json *doc = json_set(x, "documentation", json_obj());
      json_set(doc, "kind", json_str("markdown"));
      json_set(doc, "value", json_str(opts[i].desc));
    }
    set_text_edit(x, d, s, off, ins);
  }
}

// a chunk's #| option, else "" (quotes removed)
static void chunk_opt(const Doc *d, const Chunk *c, const char *key, char *out, size_t n) {
  out[0] = 0;
  size_t kl = strlen(key);
  for (int l = c->start; l < c->end && l < d->nlines; l++) {
    const char *p = d->text + d->lines[l];
    while (*p == ' ') p++;
    if (p[0] != '#' || p[1] != '|') continue;
    p += 2;
    while (*p == ' ') p++;
    if (strncmp(p, key, kl) != 0) continue;
    p += kl;
    while (*p == ' ') p++;
    if (*p != ':') continue;
    p++;
    while (*p == ' ' || *p == '"' || *p == '\'') p++;
    size_t k = 0;
    while (p[k] && p[k] != '\n' && k < n - 1) k++;
    while (k && (p[k - 1] == ' ' || p[k - 1] == '"' || p[k - 1] == '\'' || p[k - 1] == '\r')) k--;
    snprintf(out, n, "%.*s", (int)k, p);
    return;
  }
}

// in prose: @fig-|, @tbl-| (Quarto), \@ref(| (bookdown); on a chunk's header: its options
static void prose_completion(Doc *d, uint32_t off, Items *it) {
  int line = doc_line_of(d, off);
  for (int c = 0; c < d->nchunks; c++)
    if (d->chunks[c].header == line) {
      uint32_t ls = d->lines[line];
      const char *open = d->lang == LANG_RNW ? "<<" : "{";
      const char *o = memmem(d->text + ls, off - ls, open, strlen(open));
      if (o) option_items(it, d, (uint32_t)(o - d->text) + 1, off, false, true);
      return;
    }
  const char *t = d->text;
  uint32_t s = off;
  while (s > d->lines[line] && (opt_char(t[s - 1]) || t[s - 1] == ':')) s--;
  bool at = s > 0 && t[s - 1] == '@' && is_quarto(d);
  bool ref = s >= 5 && !strncmp(t + s - 5, "@ref(", 5);
  if (!at && !ref) return;
  char prefix[128];
  snprintf(prefix, sizeof prefix, "%.*s", (int)(off - s < 120 ? off - s : 120), t + s);
  it->prefix = prefix;
  it->plen = strlen(prefix);
  for (int c = 0; c < d->nchunks; c++) {
    char label[128], cap[512];
    chunk_opt(d, &d->chunks[c], "label", label, sizeof label);
    if (!label[0] && d->chunks[c].label) snprintf(label, sizeof label, "%s", d->chunks[c].label);
    if (!label[0]) continue;
    char name[160];
    if (at) {
      if (!starts_with(label, "fig-") && !starts_with(label, "tbl-")) continue;
      snprintf(name, sizeof name, "%s", label);
    } else {
      snprintf(name, sizeof name, "fig:%s", label);
    }
    chunk_opt(d, &d->chunks[c], starts_with(label, "tbl-") ? "tbl-cap" : "fig-cap", cap, sizeof cap);
    if (!cap[0]) chunk_opt(d, &d->chunks[c], "fig.cap", cap, sizeof cap);
    Json *x = add_item(it, name, 18, cap[0] ? cap : NULL, "1", NULL);
    set_text_edit(x, d, s, off, name);
    if (ref && !at) {
      snprintf(name, sizeof name, "tab:%s", label);
      x = add_item(it, name, 18, cap[0] ? cap : NULL, "2", NULL);
      set_text_edit(x, d, s, off, name);
    }
  }
}

// after #' @: roxygen's tags; after #' @param: the parameters of the function below; after #|:
// chunk options
static void comment_completion(Doc *d, uint32_t off, int line, Items *it) {
  uint32_t ls = d->lines[line];
  const char *t = d->rtext;
  uint32_t p = ls;
  while (p < off && (t[p] == ' ' || t[p] == '\t')) p++;
  if (d->lang != LANG_R && p + 1 < off && t[p] == '#' && t[p + 1] == '|') {
    option_items(it, d, p + 2, off, is_quarto(d), false);
    return;
  }
  if (p + 1 >= off || t[p] != '#' || t[p + 1] != '\'') return;
  uint32_t w = off;
  while (w > p && is_ident_char((unsigned char)t[w - 1])) w--;
  if (w > p && t[w - 1] == '@') { // #' @par|
    bool first = true; // (a tag only as the line's first word)
    for (uint32_t k = p + 2; k < w - 1; k++) first &= t[k] == ' ';
    if (!first) return;
    for (int i = 0; roxygen_tags[i]; i++) {
      Json *x = add_item(it, roxygen_tags[i], CK_KEYWORD, "roxygen", "1", NULL);
      if (x) json_set(x, "filterText", json_str(roxygen_tags[i]));
    }
    return;
  }
  // #' @param |: the parameters not yet documented, of the function after the block
  uint32_t k = p + 2;
  while (k < w && t[k] == ' ') k++;
  if (w - k < 7 || strncmp(t + k, "@param ", 7) != 0) return;
  for (uint32_t q = k + 7; q < w; q++)
    if (t[q] != ' ') return;
  int fl = line + 1; // (the first line after the block)
  while (fl < d->nlines && roxygen_block(d, fl + 1) == roxygen_block(d, line + 1)) fl++;
  for (int i = 0; i < d->an->ndefs; i++) {
    const Def *df = &d->an->defs[i];
    if (df->kind != SYM_FUNC || doc_line_of(d, df->full_start) != fl || !df->sig) continue;
    Roxy r;
    bool have = roxygen_parse(d, df, &r);
    int st[128], en[128];
    int np = split_params(df->sig, st, en, 128);
    for (int j = 0; j < np; j++) {
      char nm[64];
      param_name(df->sig, st[j], en[j], nm, sizeof nm);
      if (have && roxygen_param(&r, nm)) continue;
      char sort[8];
      snprintf(sort, sizeof sort, "0%03d", j);
      add_item(it, nm, CK_PROPERTY, "parameter", sort, NULL);
    }
    roxygen_free(&r);
    break;
  }
}

void completion(Doc *d, uint32_t off, Json *id) {
  Items it = {.items = json_arr()};
  if (!doc_in_r(d, off) || !d->tree) {
    if (d->lang != LANG_R) prose_completion(d, off, &it);
    respond(&it, id);
    return;
  }
  console_refresh();
  uint32_t p = off;
  while (p > 0 && is_ident_char((unsigned char)d->rtext[p - 1])) p--;
  char prefix[256];
  size_t plen = off - p < sizeof prefix - 1 ? off - p : sizeof prefix - 1;
  memcpy(prefix, d->rtext + p, plen);
  prefix[plen] = 0;
  it.prefix = prefix;
  it.plen = plen;
  char ch = p > 0 ? d->rtext[p - 1] : 0;
  int line = doc_line_of(d, off);
  if (comment_start(d, line) < off) { // (in a comment: roxygen tags, chunk options)
    comment_completion(d, off, line, &it);
    respond(&it, id);
    return;
  }

  uint32_t qs;
  if (in_string(d, off, &qs)) {
    // "abc|: the prefix is the string's text so far
    plen = off - qs - 1 < sizeof prefix - 1 ? off - qs - 1 : sizeof prefix - 1;
    memcpy(prefix, d->rtext + qs + 1, plen);
    prefix[plen] = 0;
    it.plen = plen;
    uint32_t b = skip_ws_back(d, qs);
    char path[512];
    if (b > 0 && d->rtext[b - 1] == '[') { // x[["  x["  x[, "
      uint32_t k = b - 1;
      if (k > 0 && d->rtext[k - 1] == '[') k--;
      if (object_path(d, k, path, sizeof path)) add_object_names(&it, d, path, off, "1", true);
    } else {
      CallCtx c;
      if (call_context(d, off, &c) && c.arg_index == 0 &&
          (!strcmp(c.fn, "library") || !strcmp(c.fn, "require") || !strcmp(c.fn, "requireNamespace") ||
           !strcmp(c.fn, "loadNamespace") || !strcmp(c.fn, "packageVersion") || !strcmp(c.fn, "vignette")))
        index_foreach_installed(add_pkg_item, &it);
      else if (call_context(d, off, &c) && c.data[0] && is_data_function(c.fn)) {
        add_object_names(&it, d, c.data, off, "1", true);
        for (int i = 0; i < c.ncreated; i++) add_name(&it, c.created[i], "made in the pipe", "1", true);
      }
    }
    respond(&it, id);
    return;
  }

  if (ch == ':' && p >= 2 && d->rtext[p - 2] == ':') { // pkg::
    uint32_t q = p - 2, s;
    if (q > 0 && d->rtext[q - 1] == ':') q--;
    char pkg[128];
    Package *pk;
    if (ident_before(d, q, &s, pkg, sizeof pkg) && (pk = index_package(pkg))) add_exports(&it, pk, "1", false);
    respond(&it, id);
    return;
  }
  if (ch == '$' || ch == '@') {
    char path[512];
    if (object_path(d, p - 1, path, sizeof path)) add_object_names(&it, d, path, off, "1", false);
    respond(&it, id);
    return;
  }

  CallCtx c;
  bool in_call = call_context(d, off, &c);
  if (in_call && c.arg_index == 0 && !c.current[0] &&
      (!strcmp(c.fn, "library") || !strcmp(c.fn, "require") || !strcmp(c.fn, "requireNamespace"))) {
    index_foreach_installed(add_pkg_item, &it);
    respond(&it, id);
    return;
  }
  if (in_call && !c.current[0]) {
    char src[128];
    const char *sig = function_signature(d, c.pkg, c.fn, off, src, sizeof src);
    bool from_pkg = src[0] && strcmp(src, "workspace") != 0 && strcmp(src, "console") != 0;
    Doc *own_doc = NULL; // the user's own function: its @param docs
    const Def *own = !c.pkg[0] && (!src[0] || !strcmp(src, "workspace")) ? find_def(d, c.fn, off, &own_doc) : NULL;
    if (own && (own->kind != SYM_FUNC || roxygen_block(own_doc, doc_line_of(own_doc, own->full_start)) < 0)) own = NULL;
    if (sig) {
      int st[128], en[128];
      int np = split_params(sig, st, en, 128);
      // the arguments given by position before the cursor's take the first free parameters
      int positional = c.arg_index - c.named_before;
      bool taken[128] = {0};
      for (int i = 0; i < np; i++) {
        char nm[64];
        param_name(sig, st[i], en[i], nm, sizeof nm);
        for (int k = 0; k < c.nused; k++) taken[i] |= !strcmp(c.used[k], nm);
      }
      for (int i = 0; i < np && positional > 0; i++) {
        char nm[64];
        param_name(sig, st[i], en[i], nm, sizeof nm);
        if (!strcmp(nm, "...")) break; // (what comes after ... is only ever named)
        if (taken[i]) continue;
        taken[i] = true;
        positional--;
      }
      for (int i = 0; i < np; i++) {
        char nm[64];
        param_name(sig, st[i], en[i], nm, sizeof nm);
        if (!strcmp(nm, "...") || taken[i]) continue;
        char label[80], detail[300];
        snprintf(label, sizeof label, "%s = ", nm);
        snprintf(detail, sizeof detail, "%.*s", en[i] - st[i], sig + st[i]);
        if (!matches(&it, nm)) continue;
        char sort[8]; // (in the signature's order)
        snprintf(sort, sizeof sort, "0%03d", i);
        Json *x = add_item(&it, label, CK_PROPERTY, detail, sort, label);
        if (!x) continue;
        json_set(x, "filterText", json_str(nm));
        if (from_pkg) { // its own description, from the help page
          char mode[96];
          snprintf(mode, sizeof mode, "arg:%s", nm);
          set_resolve(x, src, c.fn);
          json_set(json_get(x, "data"), "mode", json_str(mode));
        } else if (own) {
          set_def_resolve(x, own_doc, own, nm);
        }
      }
    }
    if (c.data[0] && is_data_function(c.fn)) {
      add_object_names(&it, d, c.data, off, "1", false);
      for (int i = 0; i < c.ncreated; i++) add_name(&it, c.created[i], "made in the pipe", "1", false);
    }
  }
  if (plen == 0 && !in_call) { // (nothing typed: just what's close)
    it.incomplete = true;
  }
  // variables in scope: the function's, then the enclosing ones
  Analysis *a = d->an;
  for (int s = scope_at(a, off); s >= 0; s = a->scopes[s].parent)
    for (int i = 0; i < a->ndefs; i++)
      if (a->defs[i].scope == s) add_def(&it, d, &a->defs[i], s == 0 ? "3" : "2", s == 0 ? NULL : "local");
  WsItems w = {&it, d};
  doc_foreach(ws_defs, &w);
  console_foreach(console_item, &it);
  if (plen > 0) {
    Package *att[128];
    int na = index_attached(d, att, 128);
    for (int i = 0; i < na; i++) add_exports(&it, att[i], "5", true);
    for (int i = 0; keywords[i]; i++) add_item(&it, keywords[i], CK_KEYWORD, NULL, "6", NULL);
  } else {
    it.incomplete = true;
  }
  respond(&it, id);
}

// ---------------------------------------------------------------------------------------------
// completionItem/resolve: the help page

typedef struct {
  Json *id, *item;
} Resolve;

static void finish_resolve(void *ud, const char *md) {
  Resolve *r = ud;
  if (md && *md) {
    Json *doc = json_set(r->item, "documentation", json_obj());
    json_set(doc, "kind", json_str("markdown"));
    json_set(doc, "value", json_str(md));
  }
  if (request_cancelled(r->id)) request_forget(r->id);
  else lsp_respond(r->id, r->item), r->item = NULL;
  json_free(r->item);
  json_free(r->id);
  free(r);
}

// the user's own function: its roxygen documentation (an argument's: its @param)
static bool resolve_own(Json *item, Json *data, Json *id) {
  const char *uri = json_get_str(data, "uri", NULL);
  if (!uri) return false;
  Doc *d = doc_get(uri);
  uint32_t start = (uint32_t)json_get_num(data, "def", -1);
  const char *arg = json_get_str(data, "arg", NULL);
  Json *out = json_clone(item);
  for (int i = 0; d && i < d->an->ndefs; i++) {
    const Def *df = &d->an->defs[i];
    if (df->start != start || df->kind != SYM_FUNC) continue;
    char *md = NULL;
    if (arg) {
      Roxy r;
      if (roxygen_parse(d, df, &r) && roxygen_param(&r, arg)) md = strdup(roxygen_param(&r, arg));
      roxygen_free(&r);
    } else {
      char *rd = roxygen_doc(d, df);
      if (rd) {
        Str b = {0};
        str_cat(&b, rd); // (as a package's: just the documentation)
        md = str_take(&b);
        free(rd);
      }
    }
    if (md && *md) {
      Json *doc = json_set(out, "documentation", json_obj());
      json_set(doc, "kind", json_str("markdown"));
      json_set(doc, "value", json_str(md));
    }
    free(md);
    break;
  }
  lsp_respond(id, out);
  return true;
}

void completion_resolve(Json *item, Json *id) {
  Json *data = json_get(item, "data");
  if (resolve_own(item, data, id)) return;
  const char *pkg = json_get_str(data, "pkg", NULL), *topic = json_get_str(data, "topic", NULL);
  const char *mode = json_get_str(data, "mode", "full"); // (the whole page, as hover shows it)
  if (!pkg || !topic) {
    lsp_respond(id, json_clone(item));
    return;
  }
  Resolve *r = calloc(1, sizeof *r);
  r->id = json_clone(id);
  r->item = json_clone(item);
  if (!worker_alive() && !help_cached(pkg, topic, mode)) finish_resolve(r, "");
  else help_fetch(pkg, topic, mode, finish_resolve, r);
}
