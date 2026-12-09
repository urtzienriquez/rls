// roxygen comments (#') above the user's own functions: their title, description, parameters,
// value and examples, for hover, signature help and completion.
#define _GNU_SOURCE
#include "rls.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

const char *const roxygen_tags[] = {
    "aliases", "author", "backref", "concept", "describeIn", "description", "details", "docType", "encoding",
    "eval", "evalRd", "example", "examples", "export", "exportClass", "exportMethod", "exportPattern",
    "exportS3Method", "family", "field", "format", "import", "importClassesFrom", "importFrom",
    "importMethodsFrom", "include", "includeRmd", "inherit", "inheritDotParams", "inheritParams",
    "inheritSection", "keywords", "md", "method", "name", "noMd", "noRd", "note", "order", "param",
    "rawNamespace", "rawRd", "rdname", "references", "return", "returns", "S3method", "section", "seealso",
    "slot", "source", "template", "templateVar", "title", "usage", "useDynLib", NULL};

void roxygen_free(Roxy *r) {
  free(r->title);
  free(r->desc);
  free(r->details);
  free(r->ret);
  free(r->examples);
  for (int i = 0; i < r->np; i++) {
    free(r->pname[i]);
    free(r->pdesc[i]);
  }
  memset(r, 0, sizeof *r);
}

// the #' block right above `line`: its first line (-1 if none)
int roxygen_block(const Doc *d, int line) {
  int first = -1;
  for (int l = line - 1; l >= 0; l--) {
    uint32_t p = d->lines[l];
    uint32_t e = l + 1 < d->nlines ? d->lines[l + 1] : d->len;
    while (p < e && (d->text[p] == ' ' || d->text[p] == '\t')) p++;
    if (p + 1 < e && d->text[p] == '#' && d->text[p + 1] == '\'') first = l;
    else break;
  }
  return first;
}

static void trim_end(Str *b) {
  while (b->len && isspace((unsigned char)b->s[b->len - 1])) b->s[--b->len] = 0;
}

static char *take_trimmed(Str *b) {
  trim_end(b);
  return b->len ? str_take(b) : (free(b->s), b->s = NULL, b->len = b->cap = 0, NULL);
}

bool roxygen_parse(const Doc *d, const Def *df, Roxy *r) {
  memset(r, 0, sizeof *r);
  int line = doc_line_of(d, df->full_start);
  int first = roxygen_block(d, line);
  if (first < 0) return false;
  Str cur = {0};
  enum { S_INTRO, S_TITLE, S_DESC, S_DETAILS, S_PARAM, S_RETURN, S_EXAMPLES, S_OTHER } sec = S_INTRO;
  int para = 0; // (before any tag: the first paragraph is the title, the second the description)
  Str intro[3] = {{0}};
  for (int l = first; l <= line; l++) {
    bool end = l == line;
    char text[2048] = "";
    if (!end) {
      uint32_t p = d->lines[l];
      uint32_t e = l + 1 < d->nlines ? d->lines[l + 1] : d->len;
      while (p < e && (d->text[p] == ' ' || d->text[p] == '\t')) p++;
      p += 2; // #'
      if (p < e && d->text[p] == ' ') p++;
      while (e > p && (d->text[e - 1] == '\n' || d->text[e - 1] == '\r')) e--;
      size_t n = e - p < sizeof text - 1 ? e - p : sizeof text - 1;
      memcpy(text, d->text + p, n);
      text[n] = 0;
    }
    bool tag = !end && text[0] == '@' && isalpha((unsigned char)text[1]);
    if (tag || end) { // the section so far is done
      char *v = take_trimmed(&cur);
      switch (sec) {
      case S_TITLE: free(r->title), r->title = v; break;
      case S_DESC: free(r->desc), r->desc = v; break;
      case S_DETAILS: free(r->details), r->details = v; break;
      case S_RETURN: free(r->ret), r->ret = v; break;
      case S_EXAMPLES: free(r->examples), r->examples = v; break;
      case S_PARAM:
        if (r->np > 0 && !r->pdesc[r->np - 1]) r->pdesc[r->np - 1] = v;
        else free(v);
        break;
      default: free(v);
      }
      if (end) break;
      char name[64];
      int k = 1;
      while (isalnum((unsigned char)text[k]) && k < 63) k++;
      memcpy(name, text + 1, (size_t)k - 1);
      name[k - 1] = 0;
      const char *rest = text + k;
      while (*rest == ' ') rest++;
      sec = !strcmp(name, "title") ? S_TITLE : !strcmp(name, "description") ? S_DESC
          : !strcmp(name, "details") ? S_DETAILS : !strcmp(name, "param") ? S_PARAM
          : !strcmp(name, "return") || !strcmp(name, "returns") ? S_RETURN
          : !strcmp(name, "examples") || !strcmp(name, "example") ? S_EXAMPLES : S_OTHER;
      if (sec == S_PARAM) { // @param x,y the description
        const char *s = rest;
        while (*s && *s != ' ') s++;
        if (r->np < ROXY_MAX_PARAMS && s > rest) {
          r->pname[r->np] = xstrndup(rest, (size_t)(s - rest));
          r->pdesc[r->np] = NULL;
          r->np++;
        }
        rest = s;
        while (*rest == ' ') rest++;
      }
      if (*rest) str_cat(&cur, rest);
      continue;
    }
    if (sec == S_INTRO) {
      if (!text[0]) {
        if (intro[para < 2 ? para : 2].len) para++;
        continue;
      }
      Str *b = &intro[para < 2 ? para : 2];
      if (b->len) str_ch(b, para == 0 ? ' ' : '\n');
      str_cat(b, text);
      continue;
    }
    const char *t = text;
    if (sec != S_EXAMPLES)
      while (*t == ' ' || *t == '\t') t++;
    if (cur.len || (sec == S_EXAMPLES && cur.s)) str_ch(&cur, sec == S_PARAM && *t ? ' ' : '\n');
    else if (sec == S_EXAMPLES) str_cat(&cur, ""); // (an empty first line: dropped)
    str_cat(&cur, t);
  }
  free(cur.s);
  if (!r->title) r->title = take_trimmed(&intro[0]);
  else free(intro[0].s);
  if (!r->desc) r->desc = take_trimmed(&intro[1]);
  else free(intro[1].s);
  if (!r->details) r->details = take_trimmed(&intro[2]);
  else free(intro[2].s);
  // "@param x,y text": each
  for (int i = 0; i < r->np; i++) {
    char *c = strchr(r->pname[i], ',');
    if (!c || r->np >= ROXY_MAX_PARAMS) continue;
    *c = 0;
    r->pname[r->np] = strdup(c + 1);
    r->pdesc[r->np] = r->pdesc[i] ? strdup(r->pdesc[i]) : NULL;
    r->np++;
  }
  return r->title || r->desc || r->np || r->ret || r->examples;
}

const char *roxygen_param(const Roxy *r, const char *name) {
  for (int i = 0; i < r->np; i++)
    if (!strcmp(r->pname[i], name)) return r->pdesc[i] ? r->pdesc[i] : "";
  return NULL;
}

// as the help pages are shown: plain sections, arguments as "name: text"
char *roxygen_markdown(const Roxy *r) {
  Str b = {0};
  if (r->title) str_fmt(&b, "%s\n", r->title);
  if (r->desc) str_fmt(&b, "%s%s\n", b.len ? "\n" : "", r->desc);
  if (r->np) {
    str_fmt(&b, "%sArguments:\n", b.len ? "\n" : "");
    for (int i = 0; i < r->np; i++) {
      str_fmt(&b, "%s: ", r->pname[i]);
      const char *t = r->pdesc[i] ? r->pdesc[i] : "";
      for (; *t; t++) {
        str_ch(&b, *t);
        if (*t == '\n') str_cat(&b, "  ");
      }
      str_ch(&b, '\n');
    }
  }
  if (r->details) str_fmt(&b, "%sDetails:\n%s\n", b.len ? "\n" : "", r->details);
  if (r->ret) str_fmt(&b, "%sValue:\n%s\n", b.len ? "\n" : "", r->ret);
  if (r->examples) str_fmt(&b, "%sExamples:\n```r\n%s\n```\n", b.len ? "\n" : "", r->examples);
  trim_end(&b);
  return str_take(&b);
}

// the documentation of the function `df` (in `d`), Markdown; NULL if it has none
char *roxygen_doc(const Doc *d, const Def *df) {
  Roxy r;
  if (!roxygen_parse(d, df, &r)) return NULL;
  char *md = roxygen_markdown(&r);
  roxygen_free(&r);
  return md;
}
