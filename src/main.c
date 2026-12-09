// rls: a language server for R (LSP on stdin/stdout). The main thread owns all state and handles
// one message at a time; the reader thread and the worker's I/O thread only queue messages.
#define _GNU_SOURCE
#include "rls.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool shutting_down;
static Map dirty;      // uri -> due time (ms, as a pointer-sized integer): syntax diagnostics
static Map lint_dirty; // uri -> due time: lintr, after a pause in typing (lintDelay ms)

static void usage(FILE *f) {
  fprintf(f, "usage: rls [--log FILE]\n"
             "A language server for R (LSP on stdin/stdout). Start it from an editor.\n"
             "  --log FILE   write the protocol traffic to FILE (also: RLS_LOG=FILE)\n"
             "  --version    print the version\n");
}

static double next_due = 1e300; // the earliest of the above (the main loop wakes then)

static void mark_dirty(Doc *d) {
  double now = now_ms();
  map_put(&dirty, d->uri, (void *)(intptr_t)(now + 150));
  if (now + 150 < next_due) next_due = now + 150;
  double delay = json_get_int(g_init_options, "lintDelay", 500);
  if (delay >= 0) {
    map_put(&lint_dirty, d->uri, (void *)(intptr_t)(now + delay));
    if (now + delay < next_due) next_due = now + delay;
  }
}

static void flush_dirty(void) {
  double now = now_ms();
  if (now < next_due) return;
  next_due = 1e300;
  for (size_t i = 0; i < dirty.cap; i++) {
    if (!dirty.keys || !dirty.keys[i] || !dirty.vals[i]) continue;
    if ((double)(intptr_t)dirty.vals[i] > now) {
      if ((double)(intptr_t)dirty.vals[i] < next_due) next_due = (double)(intptr_t)dirty.vals[i];
      continue;
    }
    dirty.vals[i] = NULL;
    Doc *d = doc_get(dirty.keys[i]);
    if (d && d->open) publish_diagnostics(d);
  }
  for (size_t i = 0; i < lint_dirty.cap; i++) {
    if (!lint_dirty.keys || !lint_dirty.keys[i] || !lint_dirty.vals[i]) continue;
    if ((double)(intptr_t)lint_dirty.vals[i] > now) {
      if ((double)(intptr_t)lint_dirty.vals[i] < next_due) next_due = (double)(intptr_t)lint_dirty.vals[i];
      continue;
    }
    lint_dirty.vals[i] = NULL;
    Doc *d = doc_get(lint_dirty.keys[i]);
    if (d && d->open) lint_request(d);
  }
}

static Json *capabilities(void) {
  Json *c = json_obj();
  json_set(c, "positionEncoding", json_str(g_utf8 ? "utf-8" : "utf-16"));
  Json *sync = json_set(c, "textDocumentSync", json_obj());
  json_set(sync, "openClose", json_bool(true));
  json_set(sync, "change", json_num(2));
  Json *save = json_set(sync, "save", json_obj());
  json_set(save, "includeText", json_bool(false));
  Json *comp = json_set(c, "completionProvider", json_obj());
  Json *tc = json_set(comp, "triggerCharacters", json_arr());
  const char *triggers[] = {"$", "@", ":", "(", ",", "\"", "'", "[", NULL};
  for (int i = 0; triggers[i]; i++) json_push(tc, json_str(triggers[i]));
  json_set(comp, "resolveProvider", json_bool(true));
  Json *sig = json_set(c, "signatureHelpProvider", json_obj());
  Json *st = json_set(sig, "triggerCharacters", json_arr());
  json_push(st, json_str("("));
  json_push(st, json_str(","));
  Json *rt = json_set(sig, "retriggerCharacters", json_arr());
  json_push(rt, json_str(")"));
  json_set(c, "hoverProvider", json_bool(true));
  json_set(c, "definitionProvider", json_bool(true));
  json_set(c, "referencesProvider", json_bool(true));
  json_set(c, "documentHighlightProvider", json_bool(true));
  json_set(c, "documentSymbolProvider", json_bool(true));
  json_set(c, "workspaceSymbolProvider", json_bool(true));
  Json *ca = json_set(c, "codeActionProvider", json_obj());
  Json *kinds = json_set(ca, "codeActionKinds", json_arr());
  json_push(kinds, json_str("quickfix"));
  json_push(kinds, json_str("refactor"));
  json_push(kinds, json_str("refactor.rewrite"));
  json_set(ca, "resolveProvider", json_bool(true));
  Json *ws = json_set(c, "workspace", json_obj());
  Json *wf = json_set(ws, "workspaceFolders", json_obj());
  json_set(wf, "supported", json_bool(true));
  json_set(wf, "changeNotifications", json_bool(true));
  Json *fo = json_set(ws, "fileOperations", json_obj());
  Json *filters = json_set(json_set(fo, "willRename", json_obj()), "filters", json_arr());
  Json *f1 = json_push(filters, json_obj());
  json_set(json_set(f1, "pattern", json_obj()), "glob", json_str("**/*.{R,r,Rmd,rmd,qmd,Rnw,rnw}"));
  Json *f2 = json_push(filters, json_obj());
  Json *p2 = json_set(f2, "pattern", json_obj());
  json_set(p2, "glob", json_str("**/*"));
  json_set(p2, "matches", json_str("folder"));
  Json *ren = json_set(c, "renameProvider", json_obj());
  json_set(ren, "prepareProvider", json_bool(true));
  json_set(c, "foldingRangeProvider", json_bool(true));
  json_set(c, "implementationProvider", json_bool(true));
  json_set(c, "declarationProvider", json_bool(true));
  json_set(c, "callHierarchyProvider", json_bool(true));
  json_set(c, "typeHierarchyProvider", json_bool(true));
  json_set(json_set(c, "codeLensProvider", json_obj()), "resolveProvider", json_bool(false));
  Json *cmds = json_set(json_set(c, "executeCommandProvider", json_obj()), "commands", json_arr());
  json_push(cmds, json_str("rls.restartWorker"));
  json_set(c, "selectionRangeProvider", json_bool(true));
  json_set(json_set(c, "documentLinkProvider", json_obj()), "resolveProvider", json_bool(false));
  json_set(c, "colorProvider", json_bool(true));
  Json *sem = json_set(c, "semanticTokensProvider", json_obj());
  Json *legend = json_set(sem, "legend", json_obj());
  Json *tt = json_set(legend, "tokenTypes", json_arr());
  for (int i = 0; semantic_types[i]; i++) json_push(tt, json_str(semantic_types[i]));
  Json *tm = json_set(legend, "tokenModifiers", json_arr());
  for (int i = 0; semantic_modifiers[i]; i++) json_push(tm, json_str(semantic_modifiers[i]));
  json_set(sem, "range", json_bool(true));
  json_set(json_set(sem, "full", json_obj()), "delta", json_bool(true));
  json_set(c, "documentFormattingProvider", json_bool(true));
  json_set(c, "documentRangeFormattingProvider", json_bool(true));
  return c;
}

static void initialize(Json *params, Json *id) {
  // UTF-8 positions if the client can (else UTF-16, the protocol's default)
  Json *enc = json_get(json_get(json_get(params, "capabilities"), "general"), "positionEncodings");
  for (Json *e = enc ? enc->child : NULL; e; e = e->next)
    if (e->type == J_STR && !strcmp(e->s, "utf-8")) g_utf8 = true;
  Json *caps = json_get(params, "capabilities");
  g_work_done_progress = json_get_bool(json_get(caps, "window"), "workDoneProgress", false);
  Json *wcaps = json_get(caps, "workspace");
  g_refresh_semantic = json_get_bool(json_get(wcaps, "semanticTokens"), "refreshSupport", false);
  json_free(g_init_options);
  g_init_options = json_clone(json_get(params, "initializationOptions"));
  if (!g_init_options || g_init_options->type != J_OBJ) {
    json_free(g_init_options);
    g_init_options = json_obj();
  }
  g_doc_width = json_get_int(g_init_options, "docWidth", 80);
  const char *root_uri = json_get_str(params, "rootUri", NULL);
  char *root = root_uri ? uri_to_path(root_uri) : NULL;
  if (!root && json_get_str(params, "rootPath", NULL)) root = strdup(json_get_str(params, "rootPath", NULL));
  workspace_init(root);
  free(root);
  Json *folders = json_get(params, "workspaceFolders");
  if (folders && folders->type == J_ARR)
    for (Json *f = folders->child; f; f = f->next) {
      char *p = uri_to_path(json_get_str(f, "uri", ""));
      if (p) workspace_add_root(p);
      free(p);
    }
  Json *r = json_obj();
  json_set(r, "capabilities", capabilities());
  Json *info = json_set(r, "serverInfo", json_obj());
  json_set(info, "name", json_str("rls"));
  json_set(info, "version", json_str(RLS_VERSION));
  lsp_respond(id, r);
}

static Doc *doc_of(Json *params) {
  return doc_get(json_get_str(json_get(params, "textDocument"), "uri", ""));
}

static void handle_request(const char *method, Json *params, Json *id) {
  if (!strcmp(method, "initialize")) {
    initialize(params, id);
    return;
  }
  if (!strcmp(method, "shutdown")) {
    shutting_down = true;
    lsp_respond(id, NULL);
    return;
  }
  if (!strcmp(method, "workspace/symbol")) {
    lsp_respond(id, workspace_symbols(json_get_str(params, "query", "")));
    return;
  }
  if (!strcmp(method, "completionItem/resolve")) {
    completion_resolve(params, id);
    return;
  }
  if (!strcmp(method, "codeAction/resolve")) {
    code_action_resolve(params, id);
    return;
  }
  if (!strcmp(method, "callHierarchy/incomingCalls")) {
    lsp_respond(id, call_hierarchy_incoming(json_get(params, "item")));
    return;
  }
  if (!strcmp(method, "callHierarchy/outgoingCalls")) {
    lsp_respond(id, call_hierarchy_outgoing(json_get(params, "item")));
    return;
  }
  if (!strcmp(method, "typeHierarchy/supertypes")) {
    lsp_respond(id, type_hierarchy_supertypes(json_get(params, "item")));
    return;
  }
  if (!strcmp(method, "typeHierarchy/subtypes")) {
    lsp_respond(id, type_hierarchy_subtypes(json_get(params, "item")));
    return;
  }
  if (!strcmp(method, "workspace/willRenameFiles")) {
    lsp_respond(id, will_rename_files(params));
    return;
  }
  if (!strcmp(method, "workspace/executeCommand")) {
    const char *cmd = json_get_str(params, "command", "");
    if (!strcmp(cmd, "rls.restartWorker")) {
      worker_stop();
      worker_start();
      lsp_respond(id, NULL);
    } else {
      lsp_error(id, -32602, "unknown command");
    }
    return;
  }
  Doc *d = doc_of(params);
  if (!d) {
    lsp_respond(id, NULL);
    return;
  }
  uint32_t off = doc_offset(d, json_get(params, "position"));
  if (!strcmp(method, "textDocument/completion")) completion(d, off, id);
  else if (!strcmp(method, "textDocument/hover")) hover(d, off, id);
  else if (!strcmp(method, "textDocument/codeAction")) code_action(d, params, id);
  else if (!strcmp(method, "textDocument/signatureHelp")) signature_help(d, off, id);
  else if (!strcmp(method, "textDocument/definition") || !strcmp(method, "textDocument/declaration"))
    definition_request(d, off, id);
  else if (!strcmp(method, "textDocument/implementation")) implementation_request(d, off, id);
  else if (!strcmp(method, "textDocument/prepareCallHierarchy")) lsp_respond(id, call_hierarchy_prepare(d, off));
  else if (!strcmp(method, "textDocument/prepareTypeHierarchy")) lsp_respond(id, type_hierarchy_prepare(d, off));
  else if (!strcmp(method, "textDocument/codeLens")) lsp_respond(id, code_lenses(d));
  else if (!strcmp(method, "textDocument/references"))
    lsp_respond(id, references(d, off, json_get_bool(json_get(params, "context"), "includeDeclaration", true)));
  else if (!strcmp(method, "textDocument/documentHighlight")) lsp_respond(id, highlights(d, off));
  else if (!strcmp(method, "textDocument/documentSymbol")) lsp_respond(id, document_symbols(d));
  else if (!strcmp(method, "textDocument/foldingRange")) lsp_respond(id, folding_ranges(d));
  else if (!strcmp(method, "textDocument/selectionRange")) lsp_respond(id, selection_ranges(d, json_get(params, "positions")));
  else if (!strcmp(method, "textDocument/documentLink")) lsp_respond(id, document_links(d));
  else if (!strcmp(method, "textDocument/documentColor")) lsp_respond(id, document_colors(d));
  else if (!strcmp(method, "textDocument/colorPresentation")) lsp_respond(id, color_presentations(d, params));
  else if (!strcmp(method, "textDocument/semanticTokens/full")) lsp_respond(id, semantic_tokens(d, NULL, NULL));
  else if (!strcmp(method, "textDocument/semanticTokens/full/delta"))
    lsp_respond(id, semantic_tokens(d, NULL, json_get_str(params, "previousResultId", "")));
  else if (!strcmp(method, "textDocument/semanticTokens/range")) lsp_respond(id, semantic_tokens(d, json_get(params, "range"), NULL));
  else if (!strcmp(method, "textDocument/prepareRename")) lsp_respond(id, prepare_rename(d, off));
  else if (!strcmp(method, "textDocument/rename")) {
    const char *why;
    Json *edit = rename_symbol(d, off, json_get_str(params, "newName", ""), &why);
    if (edit) lsp_respond(id, edit);
    else lsp_error(id, -32602, why);
  } else if (!strcmp(method, "textDocument/formatting")) formatting(d, 0, -1, id);
  else if (!strcmp(method, "textDocument/rangeFormatting")) {
    Json *range = json_get(params, "range");
    int first = json_get_int(json_get(range, "start"), "line", 0);
    Json *end = json_get(range, "end");
    int last = json_get_int(end, "line", first);
    if (last < 0) last = 0; // (-1 would be the whole document)
    if (last > first && json_get_num(end, "character", 0) == 0) last--; // (a range ending at a line's start)
    formatting(d, first, last, id);
  } else lsp_error(id, -32601, "method not supported");
}

static void handle_notification(const char *method, Json *params) {
  if (!strcmp(method, "initialized")) {
    console_init();
    if (json_get_bool(g_init_options, "worker", true)) worker_start();
  } else if (!strcmp(method, "exit")) {
    worker_stop();
    _exit(shutting_down ? 0 : 1);
  } else if (!strcmp(method, "textDocument/didOpen")) {
    Json *td = json_get(params, "textDocument");
    size_t tlen;
    const char *text = json_get_strn(td, "text", "", &tlen); // (all of it: "\u0000" is a character)
    Doc *d = doc_open(json_get_str(td, "uri", ""), text, tlen, json_get_int(td, "version", 0),
                      json_get_str(td, "languageId", NULL));
    workspace_track(d->path);
    publish_diagnostics(d);
    lint_request(d);
  } else if (!strcmp(method, "workspace/didChangeWorkspaceFolders")) {
    Json *ev = json_get(params, "event");
    for (Json *f = json_get(ev, "removed") ? json_get(ev, "removed")->child : NULL; f; f = f->next) {
      char *p = uri_to_path(json_get_str(f, "uri", ""));
      if (p) workspace_remove_root(p);
      free(p);
    }
    for (Json *f = json_get(ev, "added") ? json_get(ev, "added")->child : NULL; f; f = f->next) {
      char *p = uri_to_path(json_get_str(f, "uri", ""));
      if (p) workspace_add_root(p);
      free(p);
    }
  } else if (!strcmp(method, "textDocument/didChange")) {
    Doc *d = doc_of(params);
    if (d) {
      doc_change(d, json_get(params, "contentChanges"), json_get_int(json_get(params, "textDocument"), "version", 0));
      mark_dirty(d);
    }
  } else if (!strcmp(method, "textDocument/didSave")) {
    Doc *d = doc_of(params);
    if (d) lint_request(d);
  } else if (!strcmp(method, "textDocument/didClose")) {
    Doc *d = doc_of(params);
    if (d) {
      Json *p = json_obj();
      json_set(p, "uri", json_str(d->uri));
      json_set(p, "diagnostics", json_arr());
      lsp_notify("textDocument/publishDiagnostics", p);
      lint_forget(d->uri);
      semantic_forget(d->uri);
      doc_close(d);
    }
  } else if (!strcmp(method, "$/cancelRequest")) {
    request_cancel(json_get(params, "id"));
  }
}

static void dispatch(Json *m) {
  // (the server's own messages, from its threads; a client's always carry "jsonrpc")
  const char *internal = json_get(m, "jsonrpc") ? NULL : json_get_str(m, "rls", NULL);
  if (internal) {
    if (!strcmp(internal, "eof")) {
      worker_stop();
      _exit(0);
    }
    worker_handle(m);
    return;
  }
  const char *method = json_get_str(m, "method", NULL);
  Json *id = json_get(m, "id");
  Json *params = json_get(m, "params");
  if (!method) { // a response (to window/workDoneProgress/create)
    if (id && id->type == J_STR) workspace_progress_ready(id->s);
    return;
  }
  if (id) {
    if (shutting_down && strcmp(method, "shutdown") != 0) lsp_error(id, -32600, "shutting down");
    else handle_request(method, params, id);
  } else {
    handle_notification(method, params);
  }
}

int main(int argc, char **argv) {
  const char *log_path = getenv("RLS_LOG");
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--version")) {
      printf("rls %s\n", RLS_VERSION);
      return 0;
    } else if (!strcmp(argv[i], "--log") && i + 1 < argc) {
      log_path = argv[++i];
      setenv("RLS_LOG", log_path, 1); // (the worker R's output goes there too)
    } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
      usage(stdout);
      return 0;
    } else if (!strcmp(argv[i], "--stdio")) {
      // (what some clients pass)
    } else {
      usage(stderr);
      return 2;
    }
  }
  signal(SIGPIPE, SIG_IGN);
  log_init(log_path);
  rlog("rls %s started", RLS_VERSION);
  // the protocol keeps stdin/stdout; nothing else may write to stdout
  int in = fcntl(0, F_DUPFD_CLOEXEC, 3);
  int out = fcntl(1, F_DUPFD_CLOEXEC, 3);
  int devnull = open("/dev/null", O_RDWR);
  dup2(devnull, 0);
  dup2(devnull, 1);
  close(devnull);
  lsp_init(in, out);
  index_init();
  lsp_start_reader();
  bool idle_work = true;
  for (;;) {
    int wait = 100; // (at most: worker timeouts; less if something is due sooner)
    double until = next_due - now_ms();
    if (until < wait) wait = until < 0 ? 0 : (int)until + 1;
    Json *m = lsp_next(idle_work ? 0 : wait);
    if (m) {
      dispatch(m);
      json_free(m);
    }
    worker_tick();
    index_tick();
    flush_dirty();
    if (!m) idle_work = workspace_step();
    else idle_work = true;
  }
}
