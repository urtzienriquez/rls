// Formatting with styler, in the worker R (loaded once, so it's fast): R files, ranges, and the R
// chunks of documents. The same transformers as `styler::style_file(..., transformers = ...)`;
// with lineWidth, also the tidyverse guide's one-argument-per-line rule for long calls (worker.R).
#define _GNU_SOURCE
#include "rls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_STYLER "styler::tidyverse_style(indent_by = 2L, strict = TRUE)"

typedef struct {
  Json *id;
  char *uri;
  unsigned gen; // of the text formatted
  int pending;
  Json *edits;
  char *error;
  void (*done)(void *, Json *, const char *); // (instead of a response)
  void *ud;
} Job;

typedef struct {
  Job *job;
  uint32_t start, end; // the bytes formatted
  char *indent;        // range formatting: the first line's indentation, put back
} Part;

static void finish(Job *j) {
  Doc *d = doc_get(j->uri);
  if (j->done) {
    bool fine = d && d->open && d->gen == j->gen && !(j->error && !j->edits->child);
    j->done(j->ud, fine ? j->edits : NULL, fine ? NULL : j->error ? j->error : "the document changed");
    if (fine) j->edits = NULL;
  } else if (request_cancelled(j->id)) {
    request_forget(j->id);
  } else if (!d || !d->open || d->gen != j->gen) {
    lsp_error(j->id, -32801, "the document changed while formatting");
  } else if (j->error && !j->edits->child) {
    lsp_error(j->id, -32603, j->error);
  } else {
    lsp_respond(j->id, j->edits);
    j->edits = NULL;
  }
  json_free(j->edits);
  json_free(j->id);
  free(j->uri);
  free(j->error);
  free(j);
}

typedef struct {
  const char *s;
  size_t n; // with its '\n'
} Line;

static int split_lines(const char *s, size_t len, Line **out) {
  int n = 0, cap = 0;
  Line *v = NULL;
  size_t i = 0;
  while (i < len) {
    const char *e = memchr(s + i, '\n', len - i);
    size_t k = e ? (size_t)(e - (s + i)) + 1 : len - i;
    GROW(v, n, cap);
    v[n++] = (Line){s + i, k};
    i += k;
  }
  *out = v;
  return n;
}

static bool line_eq(Line a, Line b) { return a.n == b.n && memcmp(a.s, b.s, a.n) == 0; }

static void on_format(void *ud, bool ok, const char *result) {
  Part *p = ud;
  Job *j = p->job;
  Doc *d = doc_get(j->uri);
  if (!ok) {
    if (!j->error) {
      Str e = {0};
      str_fmt(&e, "styler: %s", result && *result ? result : "failed");
      j->error = str_take(&e);
    }
  } else if (d && d->open && d->gen == j->gen && p->end <= d->len) {
    const char *orig = d->text + p->start;
    size_t olen = p->end - p->start;
    // the new text: indentation back, and the final newline as before
    Str nt = {0};
    const char *r = result;
    while (*r) {
      const char *e = strchr(r, '\n');
      size_t k = e ? (size_t)(e - r) : strlen(r);
      if (p->indent && k > 0) str_cat(&nt, p->indent);
      str_add(&nt, r, k);
      if (!e) break;
      str_ch(&nt, '\n');
      r = e + 1;
    }
    if (olen > 0 && orig[olen - 1] == '\n' && (nt.len == 0 || nt.s[nt.len - 1] != '\n')) str_ch(&nt, '\n');
    if (!nt.s) str_cat(&nt, "");
    Line *a, *b;
    int na = split_lines(orig, olen, &a), nb = split_lines(nt.s, nt.len, &b);
    int pre = 0;
    while (pre < na && pre < nb && line_eq(a[pre], b[pre])) pre++;
    int suf = 0;
    while (suf < na - pre && suf < nb - pre && line_eq(a[na - 1 - suf], b[nb - 1 - suf])) suf++;
    if (!(pre == na && pre == nb)) {
      uint32_t s = 0, e = (uint32_t)olen;
      for (int i = 0; i < pre; i++) s += (uint32_t)a[i].n;
      for (int i = 0; i < suf; i++) e -= (uint32_t)a[na - 1 - i].n;
      Str text = {0};
      for (int i = pre; i < nb - suf; i++) str_add(&text, b[i].s, b[i].n);
      Json *ed = json_push(j->edits, json_obj());
      json_set(ed, "range", doc_range(d, p->start + s, p->start + e));
      json_set(ed, "newText", json_str(text.s ? text.s : ""));
      free(text.s);
    }
    free(a);
    free(b);
    free(nt.s);
  }
  free(p->indent);
  free(p);
  if (--j->pending == 0) finish(j);
}

static void add_part(Job *j, Doc *d, uint32_t start, uint32_t end, bool keep_indent, const char *styler) {
  if (end <= start) return;
  Part *p = calloc(1, sizeof *p);
  p->job = j;
  p->start = start;
  p->end = end;
  if (keep_indent) {
    uint32_t k = start;
    while (k < end && (d->text[k] == ' ' || d->text[k] == '\t')) k++;
    if (k > start) p->indent = xstrndup(d->text + start, k - start);
  }
  char *text = xstrndup(d->text + start, end - start);
  // lineWidth (0: off): calls that don't fit, or span lines, get one argument per line
  int width = (int)json_get_num(g_init_options, "lineWidth", 0);
  if (width > 0 && p->indent) width -= (int)strlen(p->indent);
  if (width < 0) width = 1;
  char w[16];
  snprintf(w, sizeof w, "%d", width);
  const char *args[] = {text, styler, w};
  j->pending++;
  worker_call("format", args, 3, (int)json_get_num(g_init_options, "formatTimeout", 60000), on_format, p);
  free(text);
}

static void format_job(Doc *d, int first, int last, Json *id, void (*done)(void *, Json *, const char *), void *ud) {
  const char *styler = json_get_str(g_init_options, "styler", DEFAULT_STYLER);
  Job *j = calloc(1, sizeof *j);
  j->id = id ? json_clone(id) : NULL;
  j->done = done;
  j->ud = ud;
  j->uri = strdup(d->uri);
  j->gen = d->gen;
  j->edits = json_arr();
  j->pending = 1; // (held until all parts are sent)
  bool ranged = last >= 0;
  if (!ranged) {
    first = 0;
    last = d->nlines - 1;
  }
  if (last >= d->nlines) last = d->nlines - 1;
  if (first < 0) first = 0;
  if (first > last) { // (a range past the end: nothing to do)
    j->pending = 0;
    finish(j);
    return;
  }
  if (d->lang == LANG_R) {
    uint32_t s = d->lines[first];
    uint32_t e = last + 1 < d->nlines ? d->lines[last + 1] : d->len;
    add_part(j, d, s, e, ranged, styler);
  } else {
    for (int c = 0; c < d->nchunks; c++) {
      int cs = d->chunks[c].start, ce = d->chunks[c].end; // [cs, ce)
      if (ce <= cs || ce - 1 < first || cs > last) continue;
      int a = cs < first ? first : cs, b = ce - 1 > last ? last : ce - 1;
      uint32_t s = d->lines[a];
      uint32_t e = b + 1 < d->nlines ? d->lines[b + 1] : d->len;
      add_part(j, d, s, e, ranged && (a != cs || b != ce - 1), styler);
    }
  }
  if (--j->pending == 0) finish(j);
}

void formatting(Doc *d, int first, int last, Json *id) {
  if (!worker_alive()) {
    lsp_error(id, -32603, "rls: the worker R isn't running (formatting needs styler)");
    return;
  }
  format_job(d, first, last, id, NULL, NULL);
}

void formatting_cb(Doc *d, int first, int last, void (*done)(void *, Json *, const char *), void *ud) {
  if (!worker_alive()) {
    done(ud, NULL, "the worker R isn't running (formatting needs styler)");
    return;
  }
  format_job(d, first, last, NULL, done, ud);
}
