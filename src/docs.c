// Documents: their text, lines, R chunks, positions, parse trees.
#define _GNU_SOURCE
#include "rls.h"

#include <ctype.h>
#include <regex.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>

bool g_utf8;
static Map docs; // uri -> Doc*
static TSParser *parser;

static TSParser *get_parser(void) {
  if (!parser) {
    parser = ts_parser_new();
    ts_parser_set_language(parser, tree_sitter_r());
  }
  return parser;
}

// ---------------------------------------------------------------------------------------------
// lines and positions

static void index_lines(Doc *d) {
  d->gen++;
  int cap = d->nlines > 0 ? d->nlines + 16 : 64;
  d->lines = xrealloc(d->lines, sizeof *d->lines * (size_t)cap);
  d->nlines = 0;
  d->lines[d->nlines++] = 0;
  // (line breaks as LSP has them: \n, \r\n, and \r alone)
  for (uint32_t i = 0; i < d->len; i++)
    if (d->text[i] == '\n' || (d->text[i] == '\r' && (i + 1 == d->len || d->text[i + 1] != '\n'))) {
      GROW(d->lines, d->nlines, cap);
      d->lines[d->nlines++] = i + 1;
    }
}

static bool lone_cr(const Doc *d, uint32_t i) { return d->text[i] == '\r' && (i + 1 == d->len || d->text[i + 1] != '\n'); }

int doc_line_of(const Doc *d, uint32_t off) {
  int lo = 0, hi = d->nlines - 1;
  while (lo < hi) {
    int mid = (lo + hi + 1) / 2;
    if (d->lines[mid] <= off) lo = mid;
    else hi = mid - 1;
  }
  return lo;
}

static uint32_t line_end(const Doc *d, int line) {
  uint32_t e = line + 1 < d->nlines ? d->lines[line + 1] - 1 : d->len;
  if (e > d->lines[line] && e < d->len && d->text[e] == '\n' && d->text[e - 1] == '\r') e--;
  return e;
}

// the length of the character at s (n bytes left): a valid UTF-8 sequence's, else 1 (a Latin-1
// file's é, a stray byte: one byte, one unit, both ways)
static int utf8_len(const char *s, uint32_t n) {
  const unsigned char *u = (const unsigned char *)s;
  int k = u[0] < 0x80 ? 1 : u[0] >= 0xC2 && u[0] < 0xE0 ? 2 : u[0] >= 0xE0 && u[0] < 0xF0 ? 3 : u[0] >= 0xF0 && u[0] < 0xF5 ? 4 : 0;
  if (k == 0 || (uint32_t)k > n) return 1;
  for (int i = 1; i < k; i++)
    if ((u[i] & 0xC0) != 0x80) return 1;
  if (k == 3 && ((u[0] == 0xE0 && u[1] < 0xA0) || (u[0] == 0xED && u[1] >= 0xA0))) return 1; // (overlong, surrogate)
  if (k == 4 && ((u[0] == 0xF0 && u[1] < 0x90) || (u[0] == 0xF4 && u[1] >= 0x90))) return 1;
  return k;
}

// the line's bytes [p, e): the offset of the character holding `want` (UTF-8 mode: not inside one)
static uint32_t char_start(const Doc *d, uint32_t p, uint32_t e, uint32_t want) {
  while (p < e) {
    uint32_t n = (uint32_t)utf8_len(d->text + p, e - p);
    if (p + n > want) return p == want ? p : p + n;
    p += n;
  }
  return e;
}

// UTF-16 units in [p, off)
static int units16(const Doc *d, uint32_t p, uint32_t off) {
  int ch = 0;
  while (p < off) {
    int n = utf8_len(d->text + p, d->len - p);
    ch += n == 4 ? 2 : 1;
    p += (uint32_t)n;
  }
  return ch;
}

uint32_t doc_offset_lc(const Doc *d, int line, int character) {
  if (line < 0) return 0;
  if (line >= d->nlines) return d->len;
  if (character < 0) character = 0;
  uint32_t p = d->lines[line], e = line_end(d, line);
  if (g_utf8) return char_start(d, p, e, (uint32_t)character > e - p ? e : p + (uint32_t)character);
  int units = 0;
  while (p < e && units < character) {
    int n = utf8_len(d->text + p, e - p);
    units += n == 4 ? 2 : 1;
    p += (uint32_t)n;
  }
  return p > e ? e : p;
}

// a client's number as an int (huge or negative ones clamped: a cast would be undefined)
static int clamp_int(double v) { return v != v || v < 0 ? 0 : v > 1e9 ? 1000000000 : (int)v; }

uint32_t doc_offset(const Doc *d, const Json *pos) {
  return doc_offset_lc(d, clamp_int(json_get_num(pos, "line", 0)), clamp_int(json_get_num(pos, "character", 0)));
}

// an offset's column on its line, in the negotiated unit (UTF-8 bytes or UTF-16 code units)
int doc_column(const Doc *d, uint32_t off, int *line_out) {
  if (off > d->len) off = d->len;
  int line = doc_line_of(d, off);
  if (line_out) *line_out = line;
  uint32_t p = d->lines[line];
  return g_utf8 ? (int)(off - p) : units16(d, p, off);
}

Json *doc_position(const Doc *d, uint32_t off) {
  if (off > d->len) off = d->len;
  int line = doc_line_of(d, off);
  uint32_t p = d->lines[line];
  int ch = g_utf8 ? (int)(off - p) : units16(d, p, off);
  Json *j = json_obj();
  json_set(j, "line", json_num(line));
  json_set(j, "character", json_num(ch));
  return j;
}

Json *doc_range(const Doc *d, uint32_t start, uint32_t end) {
  Json *r = json_obj();
  json_set(r, "start", doc_position(d, start));
  json_set(r, "end", doc_position(d, end));
  return r;
}

bool doc_in_r(const Doc *d, uint32_t off) {
  if (d->lang == LANG_R) return true;
  int line = doc_line_of(d, off);
  for (int i = 0; i < d->nchunks; i++)
    if (line >= d->chunks[i].start && line < d->chunks[i].end) return true;
  return false;
}

// ---------------------------------------------------------------------------------------------
// R chunks: Rnw (<<...>>= ... @) and R Markdown / Quarto (```{r ...} ... ```)

static regex_t re_md_start, re_md_end, re_rnw_start, re_rnw_end;
static bool re_ready;

static void re_init(void) {
  if (re_ready) return;
  regcomp(&re_md_start, "^[ \t>]*(```+|~~~+)[ \t]*\\{[ \t]*[rR]([ \t,}]|$)", REG_EXTENDED);
  regcomp(&re_md_end, "^[ \t>]*(```+|~~~+)[ \t]*$", REG_EXTENDED);
  regcomp(&re_rnw_start, "^[ \t]*<<(.*)>>=", REG_EXTENDED);
  regcomp(&re_rnw_end, "^[ \t]*@", REG_EXTENDED);
  re_ready = true;
}

static char *chunk_label(const char *line, int lang) {
  // ```{r label, opt = ...} or <<label, opt = ...>>=
  const char *p;
  if (lang == LANG_RNW) {
    p = strstr(line, "<<") + 2;
  } else {
    p = strchr(line, '{') + 1;
    while (*p == ' ' || *p == '\t') p++;
    p++; // the "r"
    if (*p == ',') p++;
  }
  while (*p == ' ' || *p == '\t') p++;
  const char *s = p;
  while (*p && *p != ',' && *p != '}' && *p != '>' && *p != ' ' && *p != '=') p++;
  if (p == s || *p == '=') return NULL; // (an option, not a label)
  if (*p == ' ') { // "label opt=..."? a label is followed by , } or >
    const char *q = p;
    while (*q == ' ') q++;
    if (*q == '=') return NULL;
  }
  return xstrndup(s, (size_t)(p - s));
}

static void find_chunks(Doc *d) {
  for (int i = 0; i < d->nchunks; i++) free(d->chunks[i].label);
  d->nchunks = 0;
  if (d->lang == LANG_R) return;
  re_init();
  int cap = 0;
  int in = -1; // the header line of the chunk we're in
  char line[1024];
  for (int l = 0; l < d->nlines; l++) {
    uint32_t s = d->lines[l], e = line_end(d, l);
    size_t n = e - s < sizeof line - 1 ? e - s : sizeof line - 1;
    memcpy(line, d->text + s, n);
    line[n] = 0;
    if (in < 0) {
      bool start = d->lang == LANG_RNW ? regexec(&re_rnw_start, line, 0, NULL, 0) == 0
                                       : regexec(&re_md_start, line, 0, NULL, 0) == 0;
      if (start) {
        in = l;
        GROW(d->chunks, d->nchunks, cap);
        d->chunks[d->nchunks++] = (Chunk){l + 1, d->nlines, l, chunk_label(line, d->lang)};
      }
    } else {
      bool end = d->lang == LANG_RNW ? regexec(&re_rnw_end, line, 0, NULL, 0) == 0 ||
                                           regexec(&re_rnw_start, line, 0, NULL, 0) == 0
                                     : regexec(&re_md_end, line, 0, NULL, 0) == 0;
      if (end) {
        d->chunks[d->nchunks - 1].end = l;
        in = -1;
        if (d->lang == LANG_RNW && regexec(&re_rnw_start, line, 0, NULL, 0) == 0) l--; // (a new chunk)
      }
    }
  }
}

// the R view: non-R bytes become spaces (newlines stay)
// (a \r alone, an old Mac line break, is a \n there: R reads it so, and tree-sitter's rows are
// then the document's lines)
static void make_rtext(Doc *d) {
  bool cr = false;
  for (uint32_t i = 0; i < d->len && !cr; i++) cr = lone_cr(d, i);
  if (d->lang == LANG_R && !cr) {
    if (d->rtext != d->text) free(d->rtext);
    d->rtext = d->text;
    return;
  }
  if (d->lang == LANG_R) {
    if (d->rtext == d->text) d->rtext = NULL;
    d->rtext = xrealloc(d->rtext, d->len + 1);
    memcpy(d->rtext, d->text, d->len + 1);
    for (uint32_t i = 0; i < d->len; i++)
      if (lone_cr(d, i)) d->rtext[i] = '\n';
    return;
  }
  if (d->rtext == d->text) d->rtext = NULL;
  d->rtext = xrealloc(d->rtext, d->len + 1);
  for (uint32_t i = 0; i < d->len; i++) d->rtext[i] = d->text[i] == '\n' ? '\n' : ' ';
  d->rtext[d->len] = 0;
  for (int c = 0; c < d->nchunks; c++) {
    if (d->chunks[c].start >= d->nlines) continue;
    uint32_t s = d->lines[d->chunks[c].start];
    uint32_t e = d->chunks[c].end < d->nlines ? d->lines[d->chunks[c].end] : d->len;
    memcpy(d->rtext + s, d->text + s, e - s);
  }
  for (uint32_t i = 0; cr && i < d->len; i++)
    if (lone_cr(d, i)) d->rtext[i] = '\n';
}

// a chunk's code: [*s, *e), from its first line's start to its last line's end (so what's
// missing at its end, `y <- `, is missing there, not on the fence); false if it has none
static bool chunk_bytes(const Doc *d, int c, uint32_t *s, uint32_t *e) {
  if (d->chunks[c].start >= d->nlines || d->chunks[c].end <= d->chunks[c].start) return false;
  int last = (d->chunks[c].end < d->nlines ? d->chunks[c].end : d->nlines) - 1;
  *s = d->lines[d->chunks[c].start];
  *e = line_end(d, last);
  return *e > *s;
}

static void free_trees(Doc *d) {
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i]) ts_tree_delete(d->trees[i]);
  free(d->trees);
  d->trees = NULL;
  d->ntrees = 0;
}

TSNode doc_root(const Doc *d, int i) {
  if (i < 0 || i >= d->ntrees || !d->trees[i]) return (TSNode){0};
  return ts_tree_root_node(d->trees[i]);
}

TSNode doc_root_at(const Doc *d, uint32_t off) {
  if (d->lang == LANG_R) return doc_root(d, 0);
  int line = doc_line_of(d, off);
  for (int c = 0; c < d->nchunks && c < d->ntrees; c++)
    if (line >= d->chunks[c].start && line < d->chunks[c].end) return doc_root(d, c);
  return (TSNode){0};
}

bool doc_has_error(const Doc *d) {
  for (int i = 0; i < d->ntrees; i++)
    if (d->trees[i] && ts_node_has_error(ts_tree_root_node(d->trees[i]))) return true;
  return false;
}

// an edit, for documents with chunks: their old R view, and where it changed
typedef struct {
  char *rtext;
  uint32_t len, start, old_end, new_end;
} ViewEdit;

static void parse_trees(Doc *d, bool incremental, ViewEdit *v) {
  TSParser *ps = get_parser();
  if (d->lang == LANG_R) {
    TSTree *old = incremental && d->ntrees == 1 ? d->trees[0] : NULL;
    ts_parser_set_included_ranges(ps, NULL, 0);
    TSTree *t = ts_parser_parse_string(ps, old, d->rtext, d->len);
    free_trees(d);
    d->trees = xrealloc(NULL, sizeof *d->trees);
    d->trees[0] = t;
    d->ntrees = 1;
  } else {
    // each chunk is parsed alone (its bytes the only ones included), so `y <- ` or `f(1,` at a
    // chunk's end is an error there, not the start of the next chunk's statement. The old trees
    // are good if the R view changed only where the text did (else, e.g. a new ``` fence, prose
    // became code or code prose: parsed afresh); then the chunks are the same ones
    incremental = incremental && v && v->rtext && d->ntrees == d->nchunks &&
                  v->len - v->old_end == d->len - v->new_end && !memcmp(v->rtext, d->rtext, v->start) &&
                  !memcmp(v->rtext + v->old_end, d->rtext + v->new_end, v->len - v->old_end);
    TSTree **trees = calloc((size_t)(d->nchunks ? d->nchunks : 1), sizeof *trees);
    for (int c = 0; c < d->nchunks; c++) {
      uint32_t s, e;
      if (!chunk_bytes(d, c, &s, &e)) continue;
      int last = doc_line_of(d, e);
      TSRange r = {{(uint32_t)d->chunks[c].start, 0}, {(uint32_t)last, e - d->lines[last]}, s, e};
      ts_parser_set_included_ranges(ps, &r, 1);
      trees[c] = ts_parser_parse_string(ps, incremental ? d->trees[c] : NULL, d->rtext, d->len);
    }
    ts_parser_set_included_ranges(ps, NULL, 0);
    free_trees(d);
    d->trees = trees;
    d->ntrees = d->nchunks;
  }
}

static void reparse_edit(Doc *d, bool incremental, ViewEdit *v) {
  find_chunks(d);
  make_rtext(d);
  parse_trees(d, incremental, v);
  if (d->an) analysis_free(d->an);
  d->an = analyze(d);
  // a project file nobody has open: its analysis is all that's needed (trees are most of the
  // memory: ~1 KB per line); it's parsed again when opened
  if (!d->open) free_trees(d);
}

void doc_ensure_trees(Doc *d) {
  if (!d->ntrees) parse_trees(d, false, NULL);
}

void doc_release_trees(Doc *d) {
  if (!d->open) free_trees(d);
}

static void reparse(Doc *d, bool incremental) { reparse_edit(d, incremental && d->lang == LANG_R, NULL); }

// ---------------------------------------------------------------------------------------------

// documents are found by their path: clients spell URIs differently ("x(1).R" or "x%281%29.R")
static char *doc_key(const char *uri) {
  char *p = uri_to_path(uri);
  char *k = path_to_uri(p);
  free(p);
  return k;
}

Doc *doc_get(const char *uri) {
  char *k = doc_key(uri);
  Doc *d = map_get(&docs, k);
  free(k);
  return d;
}

static int lang_of(const char *path, const char *language_id) {
  if (language_id) {
    if (!strcmp(language_id, "rmd") || !strcmp(language_id, "quarto") || !strcmp(language_id, "markdown"))
      return LANG_RMD;
    if (!strcmp(language_id, "rnoweb")) return LANG_RNW;
    if (!strcmp(language_id, "r")) return LANG_R;
  }
  const char *dot = strrchr(path, '.');
  if (dot && (!strcasecmp(dot, ".rmd") || !strcasecmp(dot, ".qmd") || !strcasecmp(dot, ".md"))) return LANG_RMD;
  if (dot && (!strcasecmp(dot, ".rnw") || !strcasecmp(dot, ".snw"))) return LANG_RNW;
  return LANG_R;
}

static Doc *doc_new(const char *uri, char *text, size_t len, int lang, bool open) {
  Doc *d = calloc(1, sizeof *d);
  d->open = open;
  d->uri = strdup(uri);
  d->path = uri_to_path(uri);
  d->lang = lang;
  d->text = text;
  d->len = (uint32_t)len;
  index_lines(d);
  reparse(d, false);
  char *k = doc_key(uri);
  map_put(&docs, k, d);
  free(k);
  return d;
}

Doc *doc_open(const char *uri, const char *text, size_t len, int version, const char *language_id) {
  Doc *d = doc_get(uri);
  if (d) {
    if (strcmp(d->uri, uri) != 0) { // (the client's spelling, in what's sent back)
      free(d->uri);
      d->uri = strdup(uri);
    }
    if (d->rtext != d->text) free(d->rtext);
    free(d->text);
    d->text = xstrndup(text, len);
    d->rtext = NULL;
    d->len = (uint32_t)len;
    d->lang = lang_of(d->path, language_id);
    d->open = true;
    index_lines(d);
    reparse(d, false);
  } else {
    char *p = uri_to_path(uri);
    int lang = lang_of(p, language_id);
    free(p);
    d = doc_new(uri, xstrndup(text, len), len, lang, true);
  }
  d->open = true;
  d->version = version;
  return d;
}

static TSPoint point_at(const Doc *d, uint32_t off) {
  int line = doc_line_of(d, off);
  return (TSPoint){(uint32_t)line, off - d->lines[line]};
}

void doc_change(Doc *d, const Json *changes, int version) {
  d->version = version;
  bool incremental = true;
  ViewEdit v = {0};
  int nranged = 0;
  if (d->lang != LANG_R && d->rtext && d->rtext != d->text) { // (the R view before: to compare)
    v.rtext = d->rtext;
    v.len = d->len;
    d->rtext = NULL;
  }
  for (const Json *c = changes ? changes->child : NULL; c; c = c->next) {
    size_t tlen;
    const char *text = json_get_strn(c, "text", "", &tlen); // (all of it: "\u0000" is a character)
    const Json *range = json_get(c, "range");
    if (!range) { // the whole document
      if (d->text == d->rtext) d->rtext = NULL;
      free(d->text);
      d->text = xstrndup(text, tlen);
      d->len = (uint32_t)tlen;
      index_lines(d);
      incremental = false;
      continue;
    }
    uint32_t s = doc_offset(d, json_get(range, "start"));
    uint32_t e = doc_offset(d, json_get(range, "end"));
    if (e < s) e = s;
    if (nranged++ == 0) {
      v.start = s;
      v.old_end = e;
      v.new_end = s + (uint32_t)tlen;
    }
    TSInputEdit edit = {.start_byte = s, .old_end_byte = e, .new_end_byte = s + (uint32_t)tlen};
    edit.start_point = point_at(d, s);
    edit.old_end_point = point_at(d, e);
    uint32_t newlen = d->len - (e - s) + (uint32_t)tlen;
    char *nt = xrealloc(NULL, newlen + 1);
    memcpy(nt, d->text, s);
    memcpy(nt + s, text, tlen);
    memcpy(nt + s + tlen, d->text + e, d->len - e);
    nt[newlen] = 0;
    if (d->text == d->rtext) d->rtext = NULL;
    free(d->text);
    d->text = nt;
    d->len = newlen;
    index_lines(d);
    edit.new_end_point = point_at(d, s + (uint32_t)tlen);
    for (int i = 0; i < d->ntrees; i++)
      if (d->trees[i]) ts_tree_edit(d->trees[i], &edit);
  }
  if (d->lang != LANG_R && d->rtext && d->rtext != d->text) {
    free(d->rtext);
    d->rtext = NULL;
  }
  if (d->lang == LANG_R) {
    reparse(d, incremental);
  } else { // (one edit at a time: several would need their views compared in turn)
    reparse_edit(d, incremental && nranged == 1, &v);
    free(v.rtext);
  }
}

static void doc_free(Doc *d) {
  free_trees(d);
  if (d->an) analysis_free(d->an);
  if (d->rtext != d->text) free(d->rtext);
  free(d->text);
  free(d->lines);
  for (int i = 0; i < d->nchunks; i++) free(d->chunks[i].label);
  free(d->chunks);
  free(d->uri);
  free(d->path);
  free(d);
}

static bool in_workspace(const char *path) { return workspace_root_of(path) != NULL; }

void doc_drop(Doc *d) {
  char *k = doc_key(d->uri);
  map_put(&docs, k, NULL);
  free(k);
  doc_free(d);
}

void doc_close(Doc *d) {
  d->open = false;
  if (in_workspace(d->path) && file_mtime_ns(d->path) >= 0) { // it stays, as on disk
    d->mtime = -1;
    doc_refresh_file(d);
    return;
  }
  doc_drop(d); // (the key stays with a NULL value; harmless)
}

Doc *doc_load_file(const char *path) {
  char *uri = path_to_uri(path);
  Doc *d = doc_get(uri);
  if (d) {
    free(uri);
    return d;
  }
  size_t len;
  char *text = file_read(path, &len);
  if (!text) {
    free(uri);
    return NULL;
  }
  d = doc_new(uri, text, len, lang_of(path, NULL), false);
  d->mtime = file_mtime_ns(path);
  free(uri);
  return d;
}

void doc_refresh_file(Doc *d) {
  if (d->open) return;
  long long m = file_mtime_ns(d->path);
  if (m < 0 || m == d->mtime) return;
  size_t len;
  char *text = file_read(d->path, &len);
  if (!text) return;
  if (d->text == d->rtext) d->rtext = NULL;
  free(d->text);
  d->text = text;
  d->len = (uint32_t)len;
  d->mtime = m;
  index_lines(d);
  reparse(d, false);
}

void doc_foreach(void (*fn)(Doc *, void *), void *ud) {
  for (size_t i = 0; i < docs.cap; i++)
    if (docs.keys[i] && docs.vals[i]) fn(docs.vals[i], ud);
}
