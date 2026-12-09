// Features from the syntax: folding ranges, selection ranges, document links, colours, and
// semantic tokens.
#define _GNU_SOURCE
#include "rls.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static bool is(TSNode n, const char *type) { return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0; }
static TSNode field(TSNode n, const char *name) { return ts_node_child_by_field_name(n, name, (uint32_t)strlen(name)); }

static uint32_t line_end(const Doc *d, int line) {
  uint32_t e = line + 1 < d->nlines ? d->lines[line + 1] : d->len;
  while (e > d->lines[line] && (d->text[e - 1] == '\n' || d->text[e - 1] == '\r')) e--;
  return e;
}

// the first non-blank byte of a line in `t` (NULL at a blank line)
static const char *line_start(const Doc *d, const char *t, int line) {
  uint32_t p = d->lines[line], e = line_end(d, line);
  while (p < e && (t[p] == ' ' || t[p] == '\t')) p++;
  return p < e ? t + p : NULL;
}

// ---------------------------------------------------------------------------------------------
// folding ranges

static void add_fold(Json *out, int s, int e, const char *kind) {
  if (e <= s) return;
  Json *f = json_push(out, json_obj());
  json_set(f, "startLine", json_num(s));
  json_set(f, "endLine", json_num(e));
  if (kind) json_set(f, "kind", json_str(kind));
}

static void fold_walk(TSNode n, Json *out, int depth) {
  if (depth > 2000) return;
  const char *t = ts_node_type(n);
  if (!strcmp(t, "braced_expression") || !strcmp(t, "arguments") || !strcmp(t, "parameters")) {
    // (to the line before the closing bracket: it stays visible)
    int s = (int)ts_node_start_point(n).row, e = (int)ts_node_end_point(n).row;
    add_fold(out, s, e - 1, NULL);
  } else if (!strcmp(t, "string") || !strcmp(t, "comment") || !strcmp(t, "identifier")) {
    return;
  }
  uint32_t c = ts_node_named_child_count(n);
  for (uint32_t i = 0; i < c; i++) fold_walk(ts_node_named_child(n, i), out, depth + 1);
}

// a heading's level in the prose of an Rmd (# ...) or Rnw (\section{...}); 0 if none
// (code: lines in other languages' ``` blocks, and R chunks)
static int heading_level(const Doc *d, int line, const bool *code) {
  if (code[line]) return 0;
  const char *s = line_start(d, d->text, line);
  if (!s || s != d->text + d->lines[line]) return 0;
  if (d->lang == LANG_RMD) {
    int k = 0;
    while (s[k] == '#') k++;
    return k >= 1 && k <= 6 && s[k] == ' ' ? k : 0;
  }
  if (starts_with(s, "\\part")) return 1;
  if (starts_with(s, "\\chapter")) return 2;
  if (starts_with(s, "\\section")) return 3;
  if (starts_with(s, "\\subsection")) return 4;
  if (starts_with(s, "\\subsubsection")) return 5;
  if (starts_with(s, "\\paragraph")) return 6;
  return 0;
}

// the last non-blank line in [from, to]
static int trim_blank(const Doc *d, int from, int to) {
  while (to > from && !line_start(d, d->text, to)) to--;
  return to;
}

Json *folding_ranges(Doc *d) {
  Json *out = json_arr();
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) fold_walk(doc_root(d, i), out, 0);
  Analysis *a = d->an;
  // section comments: to the next one of the same or a higher level
  bool *section_line = calloc((size_t)d->nlines + 1, 1);
  for (int i = 0; i < a->nsections; i++) {
    int s = doc_line_of(d, a->sections[i].start);
    section_line[s] = true;
    int e = d->nlines - 1;
    for (int k = i + 1; k < a->nsections; k++)
      if (a->sections[k].level <= a->sections[i].level) {
        e = doc_line_of(d, a->sections[k].start) - 1;
        break;
      }
    // (in a document with chunks: not past the chunk)
    for (int c = 0; c < d->nchunks; c++)
      if (s >= d->chunks[c].start && s < d->chunks[c].end && e >= d->chunks[c].end) e = d->chunks[c].end - 1;
    add_fold(out, s, trim_blank(d, s, e), "region");
  }
  // runs of comment lines (roxygen blocks too); #region ... #endregion
  int run = -1, rstack[64], nr = 0;
  for (int l = 0; l <= d->nlines; l++) {
    const char *s = l < d->nlines ? line_start(d, d->rtext, l) : NULL;
    bool comment = s && *s == '#' && !section_line[l];
    if (comment) {
      const char *k = s + 1;
      while (*k == ' ' || *k == '#') k++;
      if (starts_with(k, "region") && nr < 64) rstack[nr++] = l;
      else if (starts_with(k, "endregion") && nr) add_fold(out, rstack[--nr], l, "region");
    }
    if (comment && run < 0) run = l;
    if (!comment && run >= 0) {
      if (l - 1 > run) add_fold(out, run, l - 1, "comment");
      run = -1;
    }
  }
  free(section_line);
  // chunks, and the prose's headings
  for (int c = 0; c < d->nchunks; c++) // (an unclosed one: to the last line)
    add_fold(out, d->chunks[c].header, d->chunks[c].end < d->nlines ? d->chunks[c].end : d->nlines - 1, NULL);
  if (d->lang != LANG_R) {
    bool *code = calloc((size_t)d->nlines + 1, 1);
    bool fence = false;
    for (int l = 0; l < d->nlines; l++) {
      const char *s = line_start(d, d->text, l);
      bool marker = d->lang == LANG_RMD && s && starts_with(s, "```");
      code[l] = fence || marker || doc_in_r(d, d->lines[l]);
      if (marker && !doc_in_r(d, d->lines[l])) fence = !fence;
      if (marker) {
        for (int c = 0; c < d->nchunks; c++) // (an R chunk's fences: not another language's)
          if (d->chunks[c].header == l || d->chunks[c].end == l) fence = false;
      }
    }
    // YAML front matter
    if (d->lang == LANG_RMD && d->nlines > 2 && starts_with(d->text, "---")) {
      for (int l = 1; l < d->nlines; l++) {
        const char *s = line_start(d, d->text, l);
        if (s && (starts_with(s, "---") || starts_with(s, "..."))) {
          add_fold(out, 0, l, NULL);
          for (int k = 0; k <= l; k++) code[k] = true;
          break;
        }
      }
    }
    for (int l = 0; l < d->nlines; l++) {
      int lv = heading_level(d, l, code);
      if (!lv) continue;
      int e = d->nlines - 1;
      for (int k = l + 1; k < d->nlines; k++) {
        int kl = heading_level(d, k, code);
        if (kl && kl <= lv) {
          e = k - 1;
          break;
        }
      }
      add_fold(out, l, trim_blank(d, l, e), "region");
    }
    free(code);
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// selection ranges: the syntax nodes around a position, innermost first

static Json *range_obj(const Doc *d, uint32_t s, uint32_t e, Json *parent) {
  Json *r = json_obj();
  json_set(r, "range", doc_range(d, s, e));
  if (parent) json_set(r, "parent", parent);
  return r;
}

Json *selection_ranges(Doc *d, const Json *positions) {
  Json *out = json_arr();
  for (const Json *p = positions ? positions->child : NULL; p; p = p->next) {
    uint32_t off = doc_offset(d, p);
    uint32_t st[512], en[512];
    int n = 0;
    TSNode root = doc_root_at(d, off);
    if (!ts_node_is_null(root) && doc_in_r(d, off)) {
      TSNode node = ts_node_descendant_for_byte_range(root, off, off);
      // (at an identifier's end: that identifier, not what follows)
      if (off > 0 && !is(node, "identifier")) {
        TSNode b = ts_node_descendant_for_byte_range(root, off - 1, off - 1);
        if (is(b, "identifier")) node = b;
      }
      for (; !ts_node_is_null(node) && n < 510; node = ts_node_parent(node)) {
        if (is(node, "program")) break;
        uint32_t s = ts_node_start_byte(node), e = ts_node_end_byte(node);
        if (n && st[n - 1] == s && en[n - 1] == e) continue;
        st[n] = s;
        en[n++] = e;
      }
      int line = doc_line_of(d, off);
      for (int c = 0; c < d->nchunks; c++)
        if (line >= d->chunks[c].start && line < d->chunks[c].end && d->chunks[c].end > d->chunks[c].start) {
          uint32_t s = d->lines[d->chunks[c].start], e = line_end(d, d->chunks[c].end - 1);
          if (!n || (s <= st[n - 1] && e >= en[n - 1] && (s != st[n - 1] || e != en[n - 1]))) {
            st[n] = s;
            en[n++] = e;
          }
        }
    } else { // prose: the line
      int line = doc_line_of(d, off);
      st[n] = d->lines[line];
      en[n++] = line_end(d, line);
    }
    if (!n || st[n - 1] != 0 || en[n - 1] != d->len) {
      st[n] = 0;
      en[n++] = d->len;
    }
    Json *r = NULL;
    for (int i = n - 1; i >= 0; i--) r = range_obj(d, st[i], en[i], r);
    json_push(out, r);
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// document links: file paths in source("..."), read.csv("..."), \input{...}, ![](...)

static bool is_file_or_dir(const char *p) {
  struct stat s;
  return stat(p, &s) == 0;
}

// a path as written -> an existing file (relative to the document, then to its project); NULL
static char *find_path(const Doc *d, const char *p, bool root_first) {
  if (!*p || strlen(p) > 2048 || strchr(p, '\n')) return NULL;
  char buf[PATH_MAX + 4096];
  if (p[0] == '/') return is_file_or_dir(p) ? strdup(p) : NULL;
  if (p[0] == '~' && (p[1] == '/' || !p[1])) {
    const char *home = getenv("HOME");
    snprintf(buf, sizeof buf, "%s%s", home ? home : "", p + 1);
    return is_file_or_dir(buf) ? strdup(buf) : NULL;
  }
  if (strstr(p, "://")) return NULL;
  const char *slash = strrchr(d->path, '/');
  int dl = slash ? (int)(slash - d->path) : 0;
  const char *root = workspace_root_of(d->path);
  for (int k = 0; k < 2; k++) {
    bool use_root = (k == 0) == root_first;
    if (use_root) {
      if (!root) continue;
      snprintf(buf, sizeof buf, "%s/%s", root, p);
    } else {
      snprintf(buf, sizeof buf, "%.*s/%s", dl, d->path, p);
    }
    if (is_file_or_dir(buf)) {
      char *real = realpath(buf, NULL);
      return real ? real : strdup(buf);
    }
  }
  return NULL;
}

static void add_link(const Doc *d, Json *out, uint32_t s, uint32_t e, const char *path) {
  char *uri = path_to_uri(path);
  Json *l = json_push(out, json_obj());
  json_set(l, "range", doc_range(d, s, e));
  json_set(l, "target", json_str(uri));
  json_set(l, "tooltip", json_str(path));
  free(uri);
}

// a string literal's content (no escapes); false otherwise
static bool string_content(const Doc *d, TSNode str, uint32_t *s, uint32_t *e) {
  uint32_t c = ts_node_named_child_count(str);
  for (uint32_t i = 0; i < c; i++) {
    TSNode k = ts_node_named_child(str, i);
    if (is(k, "escape_sequence")) return false;
    if (is(k, "string_content")) {
      *s = ts_node_start_byte(k);
      *e = ts_node_end_byte(k);
      return *e > *s && *e - *s < 2048 && !memchr(d->text + *s, '\\', *e - *s);
    }
  }
  return false;
}

static const char *call_name(const Doc *d, TSNode call, char *buf, size_t n) {
  TSNode f = field(call, "function");
  if (is(f, "namespace_operator")) f = field(f, "rhs");
  if (!is(f, "identifier")) return NULL;
  return node_text(d, f, buf, n);
}

static void link_walk(const Doc *d, TSNode n, Json *out, int depth) {
  if (depth > 2000) return;
  if (is(n, "call")) {
    char fn[64];
    if (call_name(d, n, fn, sizeof fn)) {
      TSNode args = field(n, "arguments");
      uint32_t na = ts_node_named_child_count(args);
      bool join = !strcmp(fn, "here") || !strcmp(fn, "file.path");
      if (join) { // here("data", "x.csv"), file.path("data", "x.csv"): all literals, joined
        Str p = {0};
        uint32_t s0 = 0, e0 = 0;
        bool ok = na > 0;
        for (uint32_t i = 0; i < na && ok; i++) {
          TSNode arg = ts_node_named_child(args, i);
          if (!is(arg, "argument")) continue;
          TSNode v = field(arg, "value");
          uint32_t s, e;
          ok = ts_node_is_null(field(arg, "name")) && is(v, "string") && string_content(d, v, &s, &e);
          if (!ok) break;
          if (p.len) str_ch(&p, '/');
          str_add(&p, d->text + s, e - s);
          if (!s0) s0 = s;
          e0 = e;
        }
        if (ok && p.len) {
          char *path = find_path(d, p.s, !strcmp(fn, "here"));
          if (path) add_link(d, out, s0, e0, path);
          free(path);
          free(p.s);
          return;
        }
        free(p.s);
      }
    }
  }
  if (is(n, "string")) {
    uint32_t s, e;
    if (!string_content(d, n, &s, &e)) return;
    // a string that looks like a path (has a / or an extension) and exists
    char lit[2048];
    memcpy(lit, d->text + s, e - s);
    lit[e - s] = 0;
    const char *dot = strrchr(lit, '.');
    if (!strchr(lit, '/') && !(dot && dot != lit && dot[1] && strlen(dot) <= 6)) return;
    for (const char *k = lit; *k; k++)
      if ((unsigned char)*k < 0x20) return;
    char *path = find_path(d, lit, false);
    if (path) add_link(d, out, s, e, path);
    free(path);
    return;
  }
  if (is(n, "comment") || is(n, "identifier")) return;
  uint32_t c = ts_node_named_child_count(n);
  for (uint32_t i = 0; i < c; i++) link_walk(d, ts_node_named_child(n, i), out, depth + 1);
}

// links in the prose: \input{x}, \include{x}, \includegraphics[..]{x}, [..](x), child="x"
static void prose_links(const Doc *d, Json *out) {
  static const char *tex[] = {"\\input{", "\\include{", "\\includegraphics", "\\bibliography{", "\\SweaveInput{", NULL};
  for (int l = 0; l < d->nlines; l++) {
    uint32_t ls = d->lines[l], le = line_end(d, l);
    bool in_r = doc_in_r(d, ls);
    const char *t = d->text;
    for (uint32_t p = ls; p < le; p++) {
      uint32_t s = 0, e = 0;
      bool tex_path = false;
      if (!in_r && d->lang == LANG_RNW && t[p] == '\\') {
        for (int k = 0; tex[k]; k++) {
          size_t kl = strlen(tex[k]);
          if (p + kl > le || memcmp(t + p, tex[k], kl) != 0) continue;
          uint32_t q = p + (uint32_t)kl;
          if (t[q - 1] != '{') { // \includegraphics[...]{
            while (q < le && t[q] != '{') q++;
            q++;
          }
          s = q;
          while (q < le && t[q] != '}') q++;
          e = q;
          tex_path = true;
          break;
        }
      } else if (!in_r && d->lang == LANG_RMD && t[p] == ']' && p + 1 < le && t[p + 1] == '(') {
        s = p + 2;
        uint32_t q = s;
        while (q < le && t[q] != ')' && t[q] != ' ') q++;
        e = q;
      } else if (d->lang != LANG_R && p + 6 < le && !memcmp(t + p, "child", 5) && (t[p + 5] == '=' || t[p + 5] == ':')) {
        uint32_t q = p + 6;
        while (q < le && (t[q] == ' ' || t[q] == '=')) q++;
        if (q < le && (t[q] == '"' || t[q] == '\'')) {
          char quote = t[q++];
          s = q;
          while (q < le && t[q] != quote) q++;
          e = q;
        }
      }
      if (e <= s || e - s >= 2000) continue;
      char lit[2048];
      memcpy(lit, t + s, e - s);
      lit[e - s] = 0;
      char *path = find_path(d, lit, false);
      if (!path && tex_path) {
        char with[2100];
        snprintf(with, sizeof with, "%s.tex", lit);
        path = find_path(d, with, false);
      }
      if (path) add_link(d, out, s, e, path);
      free(path);
      p = e;
    }
  }
}

Json *document_links(Doc *d) {
  Json *out = json_arr();
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) link_walk(d, doc_root(d, i), out, 0);
  prose_links(d, out);
  return out;
}

// ---------------------------------------------------------------------------------------------
// colours: "#RRGGBB" and R's named colours, in strings

typedef struct {
  const char *name;
  unsigned rgb;
} NamedColour;
static const NamedColour named_colours[] = {
#include "r_colors.h"
};
#define N_COLOURS (sizeof named_colours / sizeof named_colours[0])

static int by_colour_name(const void *k, const void *e) { return strcmp(k, ((const NamedColour *)e)->name); }

static int hexd(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c = (char)tolower((unsigned char)c);
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// a colour string -> r, g, b, a in [0, 255]; false if it isn't one
static bool parse_colour(const char *s, size_t n, int rgba[4]) {
  if (n >= 2 && s[0] == '#') {
    int v[8];
    size_t k = n - 1;
    if (k != 3 && k != 4 && k != 6 && k != 8) return false;
    for (size_t i = 0; i < k; i++)
      if ((v[i] = hexd(s[i + 1])) < 0) return false;
    if (k <= 4) {
      for (int i = 0; i < 4; i++) rgba[i] = i < (int)k ? v[i] * 17 : 255;
    } else {
      for (int i = 0; i < 4; i++) rgba[i] = i < (int)k / 2 ? v[2 * i] * 16 + v[2 * i + 1] : 255;
    }
    return true;
  }
  char low[40];
  if (n == 0 || n >= sizeof low) return false;
  for (size_t i = 0; i < n; i++) {
    if (!isalnum((unsigned char)s[i])) return false;
    low[i] = (char)tolower((unsigned char)s[i]);
  }
  low[n] = 0;
  const NamedColour *c = bsearch(low, named_colours, N_COLOURS, sizeof *named_colours, by_colour_name);
  if (!c) return false;
  rgba[0] = (int)(c->rgb >> 16) & 255;
  rgba[1] = (int)(c->rgb >> 8) & 255;
  rgba[2] = (int)c->rgb & 255;
  rgba[3] = 255;
  return true;
}

static void colour_walk(const Doc *d, TSNode n, Json *out, int depth) {
  if (depth > 2000) return;
  if (is(n, "string")) {
    uint32_t s, e;
    int c[4];
    if (string_content(d, n, &s, &e) && parse_colour(d->text + s, e - s, c)) {
      Json *ci = json_push(out, json_obj());
      json_set(ci, "range", doc_range(d, s, e));
      Json *col = json_set(ci, "color", json_obj());
      json_set(col, "red", json_num(c[0] / 255.0));
      json_set(col, "green", json_num(c[1] / 255.0));
      json_set(col, "blue", json_num(c[2] / 255.0));
      json_set(col, "alpha", json_num(c[3] / 255.0));
    }
    return;
  }
  if (is(n, "comment") || is(n, "identifier")) return;
  uint32_t k = ts_node_named_child_count(n);
  for (uint32_t i = 0; i < k; i++) colour_walk(d, ts_node_named_child(n, i), out, depth + 1);
}

Json *document_colors(Doc *d) {
  Json *out = json_arr();
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) colour_walk(d, doc_root(d, i), out, 0);
  return out;
}

static int channel(const Json *c, const char *k) {
  double v = json_get_num(c, k, 1) * 255.0 + 0.5;
  return !(v >= 0) ? 0 : v > 255 ? 255 : (int)v; // (NaN too)
}

static void presentation(Json *out, const char *label, Json *range) {
  Json *p = json_push(out, json_obj());
  json_set(p, "label", json_str(label));
  Json *te = json_set(p, "textEdit", json_obj());
  json_set(te, "range", range);
  json_set(te, "newText", json_str(label));
}

Json *color_presentations(Doc *d, const Json *params) {
  Json *out = json_arr();
  const Json *c = json_get(params, "color"), *range = json_get(params, "range");
  int r = channel(c, "red"), g = channel(c, "green"), b = channel(c, "blue"), a = channel(c, "alpha");
  char buf[96];
  if (a == 255) snprintf(buf, sizeof buf, "#%02X%02X%02X", r, g, b);
  else snprintf(buf, sizeof buf, "#%02X%02X%02X%02X", r, g, b, a);
  presentation(out, buf, json_clone(range));
  if (a == 255) {
    unsigned rgb = (unsigned)(r << 16 | g << 8 | b);
    for (size_t i = 0; i < N_COLOURS; i++)
      if (named_colours[i].rgb == rgb) {
        presentation(out, named_colours[i].name, json_clone(range));
        break;
      }
  }
  // rgb(...): replaces the string, quotes included
  uint32_t s = doc_offset(d, json_get(range, "start")), e = doc_offset(d, json_get(range, "end"));
  if (s > 0 && e < d->len && (d->text[s - 1] == '"' || d->text[s - 1] == '\'') && d->text[e] == d->text[s - 1]) {
    if (a == 255) snprintf(buf, sizeof buf, "rgb(%d, %d, %d, maxColorValue = 255)", r, g, b);
    else snprintf(buf, sizeof buf, "rgb(%d, %d, %d, %d, maxColorValue = 255)", r, g, b, a);
    presentation(out, buf, doc_range(d, s - 1, e + 1));
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// semantic tokens

const char *const semantic_types[] = {"namespace", "function", "parameter", "variable", "property", NULL};
enum { T_NS, T_FN, T_PARAM, T_VAR, T_PROP };
const char *const semantic_modifiers[] = {"declaration", "defaultLibrary", "readonly", "global", "deprecated", NULL};
enum { M_DECL = 1, M_LIB = 2, M_RO = 4, M_GLOBAL = 8, M_DEPR = 16 };

typedef struct {
  uint32_t start, end;
  int type, mods;
} Tok;

typedef struct {
  Doc *d;
  Tok *toks;
  int n, cap;
  uint32_t lo, hi;
  Package *att[128];
  int natt;
  uint32_t (*scope_starts)[2]; // (start, scope), sorted
  int nscopes;
  signed char *deprecated;     // per def: 0 unknown, 1 no, 2 yes
} Sem;

static void push_tok(Sem *s, TSNode n, int type, int mods) {
  GROW(s->toks, s->n, s->cap);
  s->toks[s->n++] = (Tok){ts_node_start_byte(n), ts_node_end_byte(n), type, mods};
}

static bool def_deprecated(Sem *s, const Def *df) {
  int i = (int)(df - s->d->an->defs);
  if (!s->deprecated[i]) {
    const char *t = s->d->text + df->full_start;
    size_t n = df->full_end - df->full_start;
    bool dep = memmem(t, n, ".Deprecated(", 12) || memmem(t, n, ".Defunct(", 9) ||
               memmem(t, n, "deprecate_warn(", 15) || memmem(t, n, "deprecate_stop(", 15) ||
               memmem(t, n, "deprecate_soft(", 15);
    s->deprecated[i] = dep ? 2 : 1;
  }
  return s->deprecated[i] == 2;
}

static const Export *attached_export(Sem *s, const char *name) {
  for (int i = 0; i < s->natt; i++) {
    if (!s->att[i]->loaded) continue;
    const Export *x = map_get(&s->att[i]->by_name, name);
    if (x) return x;
  }
  return NULL;
}

static void strip_ticks(char *s) {
  size_t n = strlen(s);
  if (n >= 2 && s[0] == '`' && s[n - 1] == '`') {
    memmove(s, s + 1, n - 2);
    s[n - 2] = 0;
  }
}

static void ident_tok(Sem *s, TSNode n, int scope) {
  Doc *d = s->d;
  TSNode p = ts_node_parent(n);
  const char *pt = ts_node_is_null(p) ? "" : ts_node_type(p);
  char name[256];
  node_text(d, n, name, sizeof name);
  strip_ticks(name);
  if (!strcmp(pt, "namespace_operator")) {
    TSNode lhs = field(p, "lhs");
    if (ts_node_eq(lhs, n)) {
      push_tok(s, n, T_NS, 0);
      return;
    }
    char pkg[128];
    node_text(d, lhs, pkg, sizeof pkg);
    const Export *x = index_find(pkg, name);
    TSNode gp = ts_node_parent(p);
    bool call = is(gp, "call") && ts_node_eq(field(gp, "function"), p);
    push_tok(s, n, call || (x && x->kind == EXP_FUNCTION) ? T_FN : T_VAR, M_LIB);
    return;
  }
  if (!strcmp(pt, "extract_operator") && ts_node_eq(field(p, "rhs"), n)) {
    push_tok(s, n, T_PROP, 0);
    return;
  }
  if (!strcmp(pt, "argument") && ts_node_eq(field(p, "name"), n)) {
    push_tok(s, n, T_PARAM, 0);
    return;
  }
  if (!strcmp(pt, "argument") && ts_node_is_null(field(p, "name"))) { // library(stats)
    TSNode args = ts_node_parent(p), call = ts_node_parent(args);
    char fn[32];
    if (is(call, "call") && ts_node_eq(ts_node_named_child(args, 0), p) && call_name(d, call, fn, sizeof fn) &&
        (!strcmp(fn, "library") || !strcmp(fn, "require") || !strcmp(fn, "requireNamespace") ||
         !strcmp(fn, "loadNamespace"))) {
      push_tok(s, n, T_NS, 0);
      return;
    }
  }
  if (!strcmp(pt, "parameter") && ts_node_eq(field(p, "name"), n)) {
    push_tok(s, n, T_PARAM, M_DECL);
    return;
  }
  bool call = !strcmp(pt, "call") && ts_node_eq(field(p, "function"), n);
  uint32_t st = ts_node_start_byte(n);
  const Def *df = resolve_in(d->an, name, st, scope);
  if (df) {
    int mods = df->start == st ? M_DECL : 0;
    int type = T_VAR;
    switch (df->kind) {
    case SYM_PARAM: type = T_PARAM; break;
    case SYM_FOR: type = T_VAR; mods |= M_RO; break;
    case SYM_FUNC: type = T_FN; if (def_deprecated(s, df)) mods |= M_DEPR; break;
    case SYM_VAR: type = call ? T_FN : T_VAR; break;
    }
    if (df->scope == 0 && scope != 0) mods |= M_GLOBAL;
    push_tok(s, n, type, mods);
    return;
  }
  const Export *x = attached_export(s, name);
  if (x) push_tok(s, n, call || x->kind == EXP_FUNCTION ? T_FN : T_VAR, M_LIB);
  else push_tok(s, n, call ? T_FN : T_VAR, scope != 0 ? M_GLOBAL : 0);
}

static int scope_of_function(Sem *s, uint32_t start) {
  int lo = 0, hi = s->nscopes - 1;
  while (lo <= hi) {
    int m = (lo + hi) / 2;
    if (s->scope_starts[m][0] == start) return (int)s->scope_starts[m][1];
    if (s->scope_starts[m][0] < start) lo = m + 1;
    else hi = m - 1;
  }
  return -1;
}

static void sem_walk(Sem *s, TSNode n, int scope, int depth) {
  if (depth > 2000) return;
  if (ts_node_end_byte(n) <= s->lo || ts_node_start_byte(n) >= s->hi) return;
  const char *t = ts_node_type(n);
  if (!strcmp(t, "identifier")) {
    ident_tok(s, n, scope);
    return;
  }
  if (!strcmp(t, "string") || !strcmp(t, "comment")) return;
  if (!strcmp(t, "function_definition")) {
    int fs = scope_of_function(s, ts_node_start_byte(n));
    if (fs >= 0) scope = fs;
  }
  uint32_t c = ts_node_named_child_count(n);
  for (uint32_t i = 0; i < c; i++) sem_walk(s, ts_node_named_child(n, i), scope, depth + 1);
}

static int by_scope_start(const void *a, const void *b) {
  const uint32_t *x = a, *y = b;
  return x[0] < y[0] ? -1 : x[0] > y[0];
}

static int by_tok_start(const void *a, const void *b) {
  const Tok *x = a, *y = b;
  return x->start < y->start ? -1 : x->start > y->start;
}

// the encoded tokens (5 numbers each); *n numbers
static uint32_t *semantic_data(Doc *d, uint32_t lo, uint32_t hi, int *count) {
  Sem s = {.d = d, .lo = lo, .hi = hi};
  *count = 0;
  if (!d->ntrees) return NULL;
  Analysis *a = d->an;
  s.natt = index_attached(d, s.att, 128);
  for (int i = 0; i < s.natt; i++) index_ensure(s.att[i]);
  s.nscopes = a->nscopes;
  s.scope_starts = malloc(sizeof *s.scope_starts * (size_t)(a->nscopes ? a->nscopes : 1));
  for (int i = 0; i < a->nscopes; i++) {
    s.scope_starts[i][0] = i ? a->scopes[i].start : UINT32_MAX;
    s.scope_starts[i][1] = (uint32_t)i;
  }
  qsort(s.scope_starts, (size_t)s.nscopes, sizeof *s.scope_starts, by_scope_start);
  s.deprecated = calloc((size_t)a->ndefs + 1, 1);
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) sem_walk(&s, doc_root(d, i), 0, 0);
  free(s.scope_starts);
  free(s.deprecated);
  if (s.n) qsort(s.toks, (size_t)s.n, sizeof *s.toks, by_tok_start);
  uint32_t *data = malloc(sizeof(uint32_t) * 5 * (size_t)(s.n ? s.n : 1));
  int k = 0, pline = 0, pcol = 0;
  for (int i = 0; i < s.n; i++) {
    int line, eline;
    int col = doc_column(d, s.toks[i].start, &line);
    int ecol = doc_column(d, s.toks[i].end, &eline);
    if (eline != line || ecol <= col) continue; // (a token spanning lines: none in R but `a\nb`)
    data[k++] = (uint32_t)(line - pline);
    data[k++] = (uint32_t)(line == pline ? col - pcol : col);
    data[k++] = (uint32_t)(ecol - col);
    data[k++] = (uint32_t)s.toks[i].type;
    data[k++] = (uint32_t)s.toks[i].mods;
    pline = line;
    pcol = col;
  }
  free(s.toks);
  *count = k;
  return data;
}

static Json *numbers(const uint32_t *v, int n) {
  Json *a = json_arr();
  for (int i = 0; i < n; i++) json_push(a, json_num(v[i]));
  return a;
}

typedef struct {
  char id[24];
  uint32_t *data;
  int n;
} SemPrev;
static Map sem_prev; // uri -> SemPrev*
static unsigned sem_counter;

static void sem_prev_free(void *v) {
  SemPrev *p = v;
  if (!p) return;
  free(p->data);
  free(p);
}

void semantic_forget(const char *uri) {
  SemPrev *p = map_get(&sem_prev, uri);
  if (!p) return;
  sem_prev_free(p);
  map_put(&sem_prev, uri, NULL);
}

static SemPrev *remember(Doc *d, uint32_t *data, int n) {
  SemPrev *p = map_get(&sem_prev, d->uri);
  if (!p) {
    p = calloc(1, sizeof *p);
    map_put(&sem_prev, d->uri, p);
  }
  free(p->data);
  p->data = data;
  p->n = n;
  snprintf(p->id, sizeof p->id, "%u", ++sem_counter);
  return p;
}

Json *semantic_tokens(Doc *d, const Json *range, const char *previous) {
  uint32_t lo = 0, hi = d->len + 1;
  if (range) {
    lo = doc_offset(d, json_get(range, "start"));
    hi = doc_offset(d, json_get(range, "end"));
  }
  int n;
  uint32_t *data = semantic_data(d, lo, hi, &n);
  Json *r = json_obj();
  if (range) {
    json_set(r, "data", numbers(data, n));
    free(data);
    return r;
  }
  SemPrev *old = map_get(&sem_prev, d->uri);
  if (previous && old && !strcmp(old->id, previous)) { // a delta: one edit (common prefix and suffix)
    int pre = 0;
    while (pre < n && pre < old->n && data[pre] == old->data[pre]) pre++;
    int suf = 0;
    while (suf < n - pre && suf < old->n - pre && data[n - 1 - suf] == old->data[old->n - 1 - suf]) suf++;
    Json *edits = json_set(r, "edits", json_arr());
    if (pre < n - suf || pre < old->n - suf) {
      Json *e = json_push(edits, json_obj());
      json_set(e, "start", json_num(pre));
      json_set(e, "deleteCount", json_num(old->n - suf - pre));
      json_set(e, "data", numbers(data + pre, n - suf - pre));
    }
    SemPrev *p = remember(d, data, n);
    json_set(r, "resultId", json_str(p->id));
    return r;
  }
  SemPrev *p = remember(d, data, n);
  json_set(r, "resultId", json_str(p->id));
  json_set(r, "data", numbers(data, n));
  return r;
}
