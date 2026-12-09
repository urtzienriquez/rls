// Chunk options, for completion: Quarto's (#| key: value), read from its own schema
// (share/editor/tools/yaml/yaml-intelligence-resources.json), and knitr's (```{r label, key = value},
// <<label, key = value>>=, and #| in R Markdown).
#define _GNU_SOURCE
#include "rls.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static ChunkOpt *quarto_opts, *knitr_opts;
static int nquarto, nknitr;
static bool quarto_tried;

static const char *const knitr_bool[] = {"eval", "echo", "include", "collapse", "warning", "error", "message",
                                         "cache", "prompt", "tidy", "highlight", "purl", "strip.white", "autodep",
                                         "fig.show.hold", NULL};
static const struct {
  const char *name, *desc, *values;
} knitr_other[] = {
    {"results", "How to show text output", "'markup'\n'asis'\n'hold'\n'hide'"},
    {"fig.width", "Figure width (inches)", ""},
    {"fig.height", "Figure height (inches)", ""},
    {"fig.asp", "Figure aspect ratio (height/width)", ""},
    {"fig.dim", "Figure width and height: c(w, h)", ""},
    {"fig.cap", "Figure caption", ""},
    {"fig.alt", "Figure alternative text", ""},
    {"fig.align", "Figure alignment", "'default'\n'left'\n'right'\n'center'"},
    {"fig.path", "Prefix of figure file paths", ""},
    {"fig.show", "How to show figures", "'asis'\n'hold'\n'animate'\n'hide'"},
    {"fig.keep", "Which figures to keep", "'high'\n'none'\n'all'\n'first'\n'last'"},
    {"fig.pos", "LaTeX figure position (e.g. 'H')", ""},
    {"fig.env", "LaTeX figure environment", ""},
    {"out.width", "Output width (e.g. '80%')", ""},
    {"out.height", "Output height", ""},
    {"dev", "Graphics device", "'png'\n'pdf'\n'svg'\n'jpeg'\n'cairo_pdf'\n'ragg_png'"},
    {"dpi", "Dots per inch", ""},
    {"comment", "Prefix of text output lines", "'#>'\n''"},
    {"child", "Child documents to knit and include", ""},
    {"code", "Code to use instead of the chunk's", ""},
    {"ref.label", "Reuse the code of these chunks", ""},
    {"engine", "The language engine", "'R'\n'python'\n'bash'\n'sql'\n'Rcpp'"},
    {"cache.path", "Where to cache", ""},
    {"dependson", "Chunks whose cache this depends on", ""},
    {"class.output", "Classes of the output block", ""},
    {"class.source", "Classes of the source block", ""},
    {"size", "LaTeX font size", "'tiny'\n'scriptsize'\n'footnotesize'\n'small'\n'normalsize'"},
    {"opts.label", "Option template to apply", ""},
    {"label", "The chunk's label", ""},
    {"R.options", "R options while running the chunk", ""},
    {"indent", "Indentation of the output", ""},
    {"background", "LaTeX background colour", ""},
    {"tab.cap", "Table caption", ""},
};

static void add_values(ChunkOpt *o, const char *lines) {
  for (const char *p = lines; p && *p;) {
    const char *e = strchr(p, '\n');
    size_t n = e ? (size_t)(e - p) : strlen(p);
    o->values = xrealloc(o->values, sizeof *o->values * (size_t)(o->nvalues + 1));
    o->values[o->nvalues++] = xstrndup(p, n);
    p = e ? e + 1 : NULL;
  }
}

static void load_knitr(void) {
  if (knitr_opts) return;
  int n = 0;
  for (int i = 0; knitr_bool[i]; i++) n++;
  n += (int)(sizeof knitr_other / sizeof *knitr_other);
  knitr_opts = calloc((size_t)n, sizeof *knitr_opts);
  for (int i = 0; knitr_bool[i]; i++) {
    ChunkOpt *o = &knitr_opts[nknitr++];
    o->name = strdup(knitr_bool[i]);
    o->desc = strdup("TRUE or FALSE");
    add_values(o, "TRUE\nFALSE");
  }
  for (size_t i = 0; i < sizeof knitr_other / sizeof *knitr_other; i++) {
    ChunkOpt *o = &knitr_opts[nknitr++];
    o->name = strdup(knitr_other[i].name);
    o->desc = strdup(knitr_other[i].desc);
    add_values(o, knitr_other[i].values);
  }
}

// the schema's file, next to the quarto on PATH (or QUARTO_PATH)
static char *quarto_schema(void) {
  const char *rel = "share/editor/tools/yaml/yaml-intelligence-resources.json";
  char buf[PATH_MAX + 128];
  const char *env = getenv("QUARTO_PATH");
  const char *path = getenv("PATH");
  char *bin = NULL;
  if (env && *env) bin = realpath(env, NULL);
  for (const char *p = path; !bin && p && *p;) {
    const char *e = strchr(p, ':');
    size_t n = e ? (size_t)(e - p) : strlen(p);
    snprintf(buf, sizeof buf, "%.*s/quarto", (int)n, p);
    struct stat st;
    if (stat(buf, &st) == 0 && S_ISREG(st.st_mode) && access(buf, X_OK) == 0) bin = realpath(buf, NULL);
    p = e ? e + 1 : NULL;
  }
  if (!bin) return NULL;
  // <prefix>/bin/quarto -> <prefix>/share/...
  char *s = strrchr(bin, '/');
  if (s) *s = 0;
  s = strrchr(bin, '/');
  if (s) *s = 0;
  snprintf(buf, sizeof buf, "%s/%s", bin, rel);
  free(bin);
  return access(buf, R_OK) == 0 ? strdup(buf) : NULL;
}

// values a schema allows: boolean -> true/false, enum -> its values
static void schema_values(ChunkOpt *o, const Json *schema) {
  if (!schema) return;
  if (schema->type == J_STR) {
    if (!strcmp(schema->s, "boolean")) add_values(o, "true\nfalse");
    return;
  }
  const Json *any = json_get(schema, "anyOf");
  for (const Json *a = any ? any->child : NULL; a; a = a->next) schema_values(o, a);
  const Json *en = json_get(schema, "enum");
  for (const Json *v = en ? en->child : NULL; v; v = v->next)
    if (v->type == J_STR) add_values(o, v->s);
}

static void load_quarto(void) {
  if (quarto_tried) return;
  quarto_tried = true;
  char *path = quarto_schema();
  size_t len = 0;
  char *text = path ? file_read(path, &len) : NULL;
  Json *all = text ? json_parse(text, len) : NULL;
  rlog("quarto schema: %s (%zu bytes, %s)", path ? path : "not found", len, all ? "parsed" : "not parsed");
  free(text);
  free(path);
  if (!all) return;
  int cap = 0;
  for (const Json *k = all->child; k; k = k->next) {
    if (!k->key || !starts_with(k->key, "schema/cell-") || k->type != J_ARR) continue;
    for (const Json *item = k->child; item; item = item->next) {
      const char *name = json_get_str(item, "name", NULL);
      if (!name) continue;
      bool dup = false;
      for (int i = 0; i < nquarto && !dup; i++) dup = !strcmp(quarto_opts[i].name, name);
      if (dup) continue;
      GROW(quarto_opts, nquarto, cap);
      ChunkOpt *o = &quarto_opts[nquarto++];
      memset(o, 0, sizeof *o);
      o->name = strdup(name);
      const Json *desc = json_get(item, "description");
      const char *ds = desc && desc->type == J_STR ? desc->s : json_get_str(desc, "short", "");
      o->desc = strdup(ds);
      schema_values(o, json_get(item, "schema"));
    }
  }
  json_free(all);
  rlog("quarto chunk options: %d", nquarto);
}

int chunk_options(bool quarto, const ChunkOpt **out) {
  if (quarto) {
    load_quarto();
    if (nquarto) {
      *out = quarto_opts;
      return nquarto;
    }
  }
  load_knitr();
  *out = knitr_opts;
  return nknitr;
}
