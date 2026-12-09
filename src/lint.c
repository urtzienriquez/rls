// lintr diagnostics, run by the worker R when a document is opened, changed (after a pause of
// lintDelay ms, default 500; -1: only on save) or saved, with your ~/.lintr or the project's
// .lintr. Off with initializationOptions { lint = false }.
#define _GNU_SOURCE
#include "rls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  Json *diags; // the last result
  bool running, again;
  unsigned gen; // of the text being linted
} LintState;

static Map states; // uri -> LintState*

static LintState *state(const char *uri) {
  LintState *s = map_get(&states, uri);
  if (!s) {
    s = calloc(1, sizeof *s);
    map_put(&states, uri, s);
  }
  return s;
}

// a document closed: its lint results go (reopened, it's linted again)
void lint_forget(const char *uri) {
  LintState *s = map_get(&states, uri);
  if (!s) return;
  json_free(s->diags);
  s->diags = NULL;
}

Json *lint_diagnostics(Doc *d) {
  LintState *s = map_get(&states, d->uri);
  return s && s->diags ? json_clone(s->diags) : NULL;
}

static void on_lint(void *ud, bool ok, const char *result) {
  char *uri = ud;
  LintState *s = state(uri);
  s->running = false;
  Doc *d = doc_get(uri);
  if (d && !d->open) { // (closed meanwhile: nothing to show)
  } else if (d && ok && d->gen != s->gen) { // the text changed meanwhile: lines are off
    // (the change has scheduled its own run; with lintDelay < 0, run again now)
    if (json_get_num(g_init_options, "lintDelay", 500) < 0) s->again = true;
  } else if (d && ok) {
    json_free(s->diags);
    s->diags = json_arr();
    char *copy = strdup(result);
    for (char *sv, *l = strtok_r(copy, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
      char *f[5];
      int n = 0;
      for (char *p = l; n < 5;) {
        f[n++] = p;
        char *t = strchr(p, '\t');
        if (!t || n == 5) break;
        *t = 0;
        p = t + 1;
      }
      if (n < 5) continue;
      int line = atoi(f[0]) - 1, col = atoi(f[1]) - 1;
      if (line < 0) line = 0;
      if (col < 0) col = 0;
      if (line >= d->nlines) line = d->nlines - 1;
      int sev = !strcmp(f[2], "error") ? 1 : !strcmp(f[2], "warning") ? 2 : 3;
      Json *dg = json_push(s->diags, json_obj());
      // (lintr's columns count characters: walk them on the line, in UTF-8)
      uint32_t off = d->lines[line], eol = line + 1 < d->nlines ? d->lines[line + 1] : d->len;
      for (int k = 0; k < col && off < eol && d->text[off] != '\n'; k++) {
        off++;
        while (off < eol && ((unsigned char)d->text[off] & 0xC0) == 0x80) off++;
      }
      uint32_t end = off + 1 <= d->len ? off + 1 : off;
      // an unused variable ("local variable 'x' assigned but may not be used"): as rls's own, and
      // clangd's, a faded warning over the whole name
      bool unused = !strcmp(f[3], "object_usage_linter") && strstr(f[4], "may not be used");
      if (unused) {
        const char *q = strchr(f[4], '\''), *q2 = q ? strchr(q + 1, '\'') : NULL;
        size_t n = q && q2 ? (size_t)(q2 - q - 1) : 0;
        if (n && off + n <= eol && !memcmp(d->text + off, q + 1, n)) end = off + (uint32_t)n;
      }
      json_set(dg, "range", doc_range(d, off, end));
      json_set(dg, "severity", json_num(sev));
      json_set(dg, "source", json_str("lintr"));
      json_set(dg, "code", json_str(f[3]));
      json_set(dg, "message", json_str(f[4]));
      if (unused) json_push(json_set(dg, "tags", json_arr()), json_num(1)); // (Unnecessary: faded)
    }
    free(copy);
    publish_diagnostics(d);
  } else if (!ok) {
    rlog("lint %s: %s", uri, result ? result : "");
  }
  bool again = s->again;
  s->again = false;
  free(uri);
  if (again && d) lint_request(d);
}

void lint_request(Doc *d) {
  if (!json_get_bool(g_init_options, "lint", true) || !worker_alive()) return;
  LintState *s = state(d->uri);
  if (s->running) {
    s->again = true;
    return;
  }
  s->running = true;
  s->gen = d->gen;
  const char *args[] = {d->path, d->open ? d->text : ""};
  worker_call("lint", args, 2, 60000, on_lint, strdup(d->uri));
}
