// Code actions:
//   quickfix  lintr warnings: "Fix with styler" (the style lints styler fixes; resolved lazily, as
//             it runs styler on those lines) and "Ignore <linter> on this line" (# nolint: x.)
//   refactor  the call at the cursor: each argument on its own line / all on one line;
//             pkg::name <-> name; a roxygen skeleton for the function defined on the line
#define _GNU_SOURCE
#include "rls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static Json *text_edit(Doc *d, uint32_t s, uint32_t e, const char *text) {
  Json *ed = json_obj();
  json_set(ed, "range", doc_range(d, s, e));
  json_set(ed, "newText", json_str(text));
  return ed;
}

// an action with edits (taken) to this document
static Json *action(Json *out, const char *title, const char *kind, Doc *d, Json *edits) {
  Json *a = json_push(out, json_obj());
  json_set(a, "title", json_str(title));
  json_set(a, "kind", json_str(kind));
  if (edits) {
    Json *we = json_set(a, "edit", json_obj());
    Json *ch = json_set(we, "changes", json_obj());
    json_set(ch, d->uri, edits);
  }
  return a;
}

static uint32_t line_start(Doc *d, int line) { return line < d->nlines ? d->lines[line] : d->len; }

static uint32_t line_end(Doc *d, int line) { // (before its '\n')
  uint32_t e = line + 1 < d->nlines ? d->lines[line + 1] : d->len;
  while (e > line_start(d, line) && (d->text[e - 1] == '\n' || d->text[e - 1] == '\r')) e--;
  return e;
}

static int indent_of(Doc *d, int line) {
  uint32_t s = line_start(d, line), k = s;
  while (k < d->len && d->text[k] == ' ') k++;
  return (int)(k - s);
}

// ---------------------------------------------------------------------------------------------
// lintr quick fixes

// lints styler fixes (with lineWidth, long lines too, often)
static bool styler_fixes(const char *code) {
  static const char *codes[] = {"assignment_linter", "infix_spaces_linter", "commas_linter", "brace_linter",
                                "paren_body_linter", "spaces_inside_linter", "spaces_left_parentheses_linter",
                                "function_left_parentheses_linter", "indentation_linter", "quotes_linter",
                                "trailing_whitespace_linter", "trailing_blank_lines_linter", "whitespace_linter",
                                "semicolon_linter", "pipe_continuation_linter", "T_and_F_symbol_linter", NULL};
  for (int i = 0; codes[i]; i++)
    if (!strcmp(code, codes[i])) return true;
  return !strcmp(code, "line_length_linter") && json_get_num(g_init_options, "lineWidth", 0) > 0;
}

static void nolint(Doc *d, Json *out, int line, const char *code) {
  uint32_t s = line_start(d, line), e = line_end(d, line);
  char *l = xstrndup(d->text + s, e - s);
  char *nl = strstr(l, "# nolint");
  char title[200];
  snprintf(title, sizeof title, "Ignore %s on this line", code);
  Json *edits = json_arr();
  if (!nl) {
    char t[160];
    snprintf(t, sizeof t, " # nolint: %s.", code);
    json_push(edits, text_edit(d, e, e, t));
  } else if (!strncmp(nl, "# nolint:", 9) && strchr(nl, '.') && !strstr(nl, code)) {
    // "# nolint: a." -> "# nolint: a, code."
    uint32_t dot = s + (uint32_t)(strchr(nl, '.') - l);
    char t[160];
    snprintf(t, sizeof t, ", %s", code);
    json_push(edits, text_edit(d, dot, dot, t));
  } else { // (already ignored)
    json_free(edits);
    free(l);
    return;
  }
  free(l);
  action(out, title, "quickfix", d, edits);
}

static void lint_fixes(Doc *d, Json *params, Json *out) {
  Json *diags = json_get(json_get(params, "context"), "diagnostics");
  int first = -1, last = -1;
  Map seen = {0};
  for (Json *dg = diags ? diags->child : NULL; dg; dg = dg->next) {
    if (strcmp(json_get_str(dg, "source", ""), "lintr") != 0) continue;
    const char *code = json_get_str(dg, "code", "");
    Json *r = json_get(dg, "range");
    int line = json_get_int(json_get(r, "start"), "line", 0);
    if (line < 0 || line >= d->nlines) continue;
    if (styler_fixes(code)) {
      if (first < 0 || line < first) first = line;
      if (line > last) last = line;
    }
    char key[200];
    snprintf(key, sizeof key, "%d:%s", line, code);
    if (map_has(&seen, key)) continue;
    map_put(&seen, key, (void *)1);
    nolint(d, out, line, code);
  }
  map_clear(&seen, NULL);
  if (first >= 0) {
    char title[100];
    if (first == last) snprintf(title, sizeof title, "Fix with styler (line %d)", first + 1);
    else snprintf(title, sizeof title, "Fix with styler (lines %d-%d)", first + 1, last + 1);
    Json *a = action(out, title, "quickfix", d, NULL);
    json_set(a, "isPreferred", json_bool(true));
    Json *data = json_set(a, "data", json_obj());
    json_set(data, "uri", json_str(d->uri));
    json_set(data, "first", json_num(first));
    json_set(data, "last", json_num(last));
    json_set(data, "version", json_num(d->version));
    // (first in the list)
    Json *prev = NULL;
    for (Json *x = out->child; x && x->next; x = x->next) prev = x;
    if (prev && prev->next == a) {
      prev->next = NULL;
      out->last = prev;
      a->next = out->child;
      out->child = a;
    }
  }
}

typedef struct {
  Json *id, *action;
} Resolve;

static void on_styled(void *ud, Json *edits, const char *err) {
  Resolve *r = ud;
  Doc *d = doc_get(json_get_str(json_get(r->action, "data"), "uri", ""));
  if (request_cancelled(r->id)) {
    request_forget(r->id);
    json_free(edits);
  } else if (!edits || !d) {
    lsp_error(r->id, -32603, err ? err : "styler failed");
    json_free(edits);
  } else {
    Json *we = json_set(r->action, "edit", json_obj());
    json_set(json_set(we, "changes", json_obj()), d->uri, edits);
    lsp_respond(r->id, r->action);
    r->action = NULL;
  }
  json_free(r->action);
  json_free(r->id);
  free(r);
}

void code_action_resolve(Json *a, Json *id) {
  Json *data = json_get(a, "data");
  Doc *d = doc_get(json_get_str(data, "uri", ""));
  if (!d || json_get(a, "edit")) {
    lsp_respond(id, json_clone(a));
    return;
  }
  if (!d->open || json_get_num(data, "version", -1) != d->version) { // (lines would be off)
    lsp_error(id, -32801, "the document changed: ask for the code actions again");
    return;
  }
  Resolve *r = calloc(1, sizeof *r);
  r->id = json_clone(id);
  r->action = json_clone(a);
  formatting_cb(d, json_get_int(data, "first", 0), json_get_int(data, "last", 0), on_styled, r);
}

// ---------------------------------------------------------------------------------------------
// the call at the cursor: split / join its arguments

static void call_actions(Doc *d, uint32_t off, Json *out) {
  TSNode root = doc_root_at(d, off);
  if (ts_node_is_null(root)) return;
  TSNode n = ts_node_descendant_for_byte_range(root, off, off);
  TSNode call = {0};
  bool found = false;
  for (; !ts_node_is_null(n); n = ts_node_parent(n))
    if (!strcmp(ts_node_type(n), "call")) {
      call = n;
      found = true;
      break;
    }
  if (!found) return;
  TSNode args = ts_node_child_by_field_name(call, "arguments", 9);
  if (ts_node_is_null(args)) return;
  uint32_t nc = ts_node_child_count(args);
  if (nc < 3) return;
  TSNode open = ts_node_child(args, 0), close = ts_node_child(args, nc - 1);
  if (strcmp(ts_node_type(open), "(") != 0 || strcmp(ts_node_type(close), ")") != 0) return;
  TSNode list[128];
  int na = 0;
  bool multiline_arg = false;
  for (uint32_t i = 1; i + 1 < nc; i++) {
    TSNode c = ts_node_child(args, i);
    const char *t = ts_node_type(c);
    if (!strcmp(t, "comment")) return; // (a break would move it)
    if (!strcmp(t, "comma")) continue;
    // (anything else -- ERROR nodes, more arguments than we keep -- would be lost by the rewrite)
    if (strcmp(t, "argument") != 0 || ts_node_has_error(c) || na >= 128) return;
    {
      list[na++] = c;
      multiline_arg |= ts_node_start_point(c).row != ts_node_end_point(c).row;
    }
  }
  if (na == 0) return;
  // one per line already?
  bool split = ts_node_start_point(list[0]).row > ts_node_start_point(open).row &&
               ts_node_start_point(close).row > ts_node_end_point(list[na - 1]).row;
  for (int i = 1; i < na && split; i++) split = ts_node_start_point(list[i]).row > ts_node_end_point(list[i - 1]).row;
  bool one_line = ts_node_start_point(open).row == ts_node_start_point(close).row;
  uint32_t s = ts_node_start_byte(open), e = ts_node_end_byte(close);
  if (!split && na >= 2) {
    int base = indent_of(d, (int)ts_node_start_point(call).row);
    Str b = {0};
    str_cat(&b, "(\n");
    for (int i = 0; i < na; i++) {
      for (int k = 0; k < base + 2; k++) str_ch(&b, ' ');
      str_add(&b, d->text + ts_node_start_byte(list[i]), ts_node_end_byte(list[i]) - ts_node_start_byte(list[i]));
      str_cat(&b, i + 1 < na ? ",\n" : "\n");
    }
    for (int k = 0; k < base; k++) str_ch(&b, ' ');
    str_ch(&b, ')');
    Json *edits = json_arr();
    json_push(edits, text_edit(d, s, e, b.s));
    free(b.s);
    action(out, "Put each argument on its own line", "refactor.rewrite", d, edits);
  }
  if (!one_line && !multiline_arg) {
    Str b = {0};
    str_ch(&b, '(');
    for (int i = 0; i < na; i++) {
      if (i) str_cat(&b, ", ");
      str_add(&b, d->text + ts_node_start_byte(list[i]), ts_node_end_byte(list[i]) - ts_node_start_byte(list[i]));
    }
    str_ch(&b, ')');
    Json *edits = json_arr();
    json_push(edits, text_edit(d, s, e, b.s));
    free(b.s);
    action(out, "Join arguments onto one line", "refactor.rewrite", d, edits);
  }
}

// ---------------------------------------------------------------------------------------------
// pkg::name <-> name

static void namespace_actions(Doc *d, uint32_t off, Json *out) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member) return;
  char title[400];
  if (id.pkg[0]) {
    TSNode ns = ts_node_parent(id.node); // pkg::name
    snprintf(title, sizeof title, "Remove %s::", id.pkg);
    Json *edits = json_arr();
    json_push(edits, text_edit(d, ts_node_start_byte(ns), id.start, ""));
    action(out, title, "refactor.rewrite", d, edits);
    return;
  }
  if (resolve(d->an, id.name, id.start)) return; // (ours, not a package's)
  Doc *where;
  if (workspace_find(id.name, d, &where)) return;
  char pkg[128] = "";
  if (!package_export(d, NULL, id.name, pkg, sizeof pkg) || !pkg[0]) return;
  snprintf(title, sizeof title, "Write as %s::%s", pkg, id.name);
  char ins[140];
  snprintf(ins, sizeof ins, "%s::", pkg);
  Json *edits = json_arr();
  json_push(edits, text_edit(d, id.start, id.start, ins));
  action(out, title, "refactor.rewrite", d, edits);
}

// ---------------------------------------------------------------------------------------------
// roxygen skeleton

static void roxygen_action(Doc *d, uint32_t off, Json *out) {
  int line = doc_line_of(d, off);
  const Def *fn = NULL;
  for (int i = 0; i < d->an->ndefs; i++) {
    const Def *df = &d->an->defs[i];
    if (df->kind == SYM_FUNC && df->scope == 0 && doc_line_of(d, df->start) == line) fn = df;
  }
  if (!fn) return;
  if (line > 0) { // (documented already?)
    uint32_t s = line_start(d, line - 1);
    while (s < d->len && (d->text[s] == ' ' || d->text[s] == '\t')) s++;
    if (!strncmp(d->text + s, "#'", 2)) return;
  }
  int base = indent_of(d, line);
  char pad[64];
  snprintf(pad, sizeof pad, "%*s", base < 60 ? base : 60, "");
  Str b = {0};
  str_fmt(&b, "%s#' Title\n%s#'\n%s#' Description.\n%s#'\n", pad, pad, pad, pad);
  if (fn->sig && *fn->sig) {
    int st[128], en[128];
    int np = split_params(fn->sig, st, en, 128);
    for (int i = 0; i < np; i++) {
      char nm[64];
      param_name(fn->sig, st[i], en[i], nm, sizeof nm);
      str_fmt(&b, "%s#' @param %s\n", pad, !strcmp(nm, "...") ? "..." : nm);
    }
  }
  str_fmt(&b, "%s#'\n%s#' @return\n", pad, pad);
  const char *root = workspace_root_of(d->path);
  if (root) { // (in a package: exported)
    char desc[4200];
    snprintf(desc, sizeof desc, "%s/DESCRIPTION", root);
    struct stat st;
    if (stat(desc, &st) == 0) str_fmt(&b, "%s#' @export\n", pad);
  }
  Json *edits = json_arr();
  uint32_t at = line_start(d, line);
  json_push(edits, text_edit(d, at, at, b.s));
  free(b.s);
  char title[300];
  snprintf(title, sizeof title, "Add roxygen documentation for %s()", fn->name);
  action(out, title, "refactor", d, edits);
}

// "package 'x' is not declared": add it to the DESCRIPTION's Imports
static void import_fixes(Doc *d, Json *params, Json *out) {
  const Project *p = project_of(d);
  Json *diags = json_get(json_get(params, "context"), "diagnostics");
  for (Json *dg = diags ? diags->child : NULL; p && dg; dg = dg->next) {
    if (strcmp(json_get_str(dg, "code", ""), "missing-import") != 0) continue;
    const char *pkg = json_get_str(json_get(dg, "data"), "package", NULL);
    if (!pkg || project_declares(p, pkg)) continue;
    Json *changes = project_add_import(p, pkg);
    if (!changes) continue;
    char title[200];
    snprintf(title, sizeof title, "Add %s to Imports in DESCRIPTION", pkg);
    Json *a = action(out, title, "quickfix", d, NULL);
    json_set(json_set(a, "edit", json_obj()), "changes", changes);
    Json *dl = json_set(a, "diagnostics", json_arr());
    json_push(dl, json_clone(dg));
    json_set(a, "isPreferred", json_bool(true));
  }
}

// on a documented function: @param lines for the parameters the block lacks
static void roxygen_params_action(Doc *d, uint32_t off, Json *out) {
  int line = doc_line_of(d, off);
  for (int i = 0; i < d->an->ndefs; i++) {
    const Def *fn = &d->an->defs[i];
    if (fn->kind != SYM_FUNC || !fn->sig || doc_line_of(d, fn->start) != line) continue;
    int fline = doc_line_of(d, fn->full_start);
    if (roxygen_block(d, fline) < 0) return;
    Roxy r;
    roxygen_parse(d, fn, &r);
    int st[128], en[128];
    int np = split_params(fn->sig, st, en, 128);
    Str b = {0};
    int missing = 0;
    char pad[64];
    int ind = indent_of(d, fline);
    snprintf(pad, sizeof pad, "%*s", ind < 60 ? ind : 60, "");
    for (int k = 0; k < np; k++) {
      char nm[64];
      param_name(fn->sig, st[k], en[k], nm, sizeof nm);
      if (roxygen_param(&r, nm)) continue;
      str_fmt(&b, "%s#' @param %s\n", pad, nm);
      missing++;
    }
    // after the last @param line, else before the first tag, else at the block's end
    int at = fline, first_tag = -1;
    for (int l = roxygen_block(d, fline); l < fline; l++) {
      uint32_t s = line_start(d, l);
      while (s < d->len && (d->text[s] == ' ' || d->text[s] == '\t')) s++;
      s += 2;
      while (s < d->len && d->text[s] == ' ') s++;
      if (!strncmp(d->text + s, "@param", 6)) at = -(l + 2);
      else if (d->text[s] == '@' && first_tag < 0) first_tag = l;
    }
    if (at < 0) { // (the end of the last @param's lines)
      int l = -at - 1;
      for (; l < fline; l++) {
        uint32_t s = line_start(d, l);
        while (s < d->len && (d->text[s] == ' ' || d->text[s] == '\t')) s++;
        s += 2;
        while (s < d->len && d->text[s] == ' ') s++;
        if (d->text[s] == '@' || d->text[s] == '\n') break;
      }
      at = l;
    } else if (first_tag >= 0) {
      at = first_tag;
    }
    roxygen_free(&r);
    if (missing) {
      Json *edits = json_arr();
      json_push(edits, text_edit(d, line_start(d, at), line_start(d, at), b.s));
      char title[300];
      snprintf(title, sizeof title, "Add @param for %d undocumented parameter%s", missing, missing == 1 ? "" : "s");
      action(out, title, "refactor", d, edits);
    }
    free(b.s);
    return;
  }
}

void code_action(Doc *d, Json *params, Json *id) {
  Json *out = json_arr();
  uint32_t off = doc_offset(d, json_get(json_get(params, "range"), "start"));
  lint_fixes(d, params, out);
  import_fixes(d, params, out);
  if (d->ntrees && doc_in_r(d, off)) {
    call_actions(d, off, out);
    namespace_actions(d, off, out);
    roxygen_action(d, off, out);
    roxygen_params_action(d, off, out);
  }
  // only what was asked for (context.only: kinds, or their prefixes)
  Json *only = json_get(json_get(params, "context"), "only");
  if (only && only->type == J_ARR && only->child) {
    Json *kept = json_arr();
    while (out->child) {
      Json *a = out->child;
      out->child = a->next;
      a->next = NULL;
      const char *k = json_get_str(a, "kind", "");
      bool keep = false;
      for (Json *o = only->child; o && !keep; o = o->next) {
        const char *p = o->type == J_STR ? o->s : "";
        size_t n = strlen(p);
        keep = !strncmp(k, p, n) && (k[n] == 0 || k[n] == '.');
      }
      if (keep) json_push(kept, a);
      else json_free(a);
    }
    json_free(out);
    out = kept;
  }
  lsp_respond(id, out);
}
