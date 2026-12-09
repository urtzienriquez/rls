// rls: a language server for R. Shared declarations.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <tree_sitter/api.h>

#include "json.h"
#include "lsp.h"
#include "util.h"

#define RLS_VERSION "0.1.0"

const TSLanguage *tree_sitter_r(void);

// ---------------------------------------------------------------------------------------------
// documents (docs.c)

enum { LANG_R, LANG_RMD, LANG_RNW }; // (Quarto is LANG_RMD: the same chunks)

typedef struct {
  int start, end; // the chunk's R lines: [start, end)
  int header;     // the header line (```{r ...} or <<...>>=)
  char *label;    // NULL if none
} Chunk;

typedef struct Analysis Analysis;

typedef struct Doc {
  char *uri, *path;
  int lang;
  bool open; // open in the editor (else a workspace file read from disk)
  int version;
  unsigned gen;   // bumped whenever the text is replaced (versions may repeat: reopen, refresh)
  char *text;  // the document
  char *rtext; // the R view: the same bytes, with everything that isn't R code blanked (spaces);
               // == text for an R file. Offsets and (row, byte column) are the same in both.
  uint32_t len;
  uint32_t *lines; // byte offset of each line's start
  int nlines;
  Chunk *chunks; // R chunks (LANG_RMD/LANG_RNW)
  int nchunks;
  TSTree **trees; // the parse: an R file's one tree; else a tree per R chunk (chunks[i]: NULL if
                  // empty), each parsed alone, so a statement left open can't run into the next
  int ntrees;     // 0: not parsed (a workspace file nobody has open; a document without chunks)
  Analysis *an;
  long long mtime; // workspace files: when read
} Doc;

extern bool g_utf8; // positions are UTF-8 (negotiated); else UTF-16

Doc *doc_get(const char *uri);
Doc *doc_open(const char *uri, const char *text, size_t len, int version, const char *language_id);
void doc_change(Doc *d, const Json *changes, int version);
void doc_drop(Doc *d);                 // forget a (not open) file
void doc_close(Doc *d);                // back to a workspace file (or dropped)
Doc *doc_load_file(const char *path);  // a workspace file (not open); NULL if unreadable
void doc_refresh_file(Doc *d);         // re-read a workspace file if it changed on disk
void doc_foreach(void (*fn)(Doc *, void *), void *ud);

uint32_t doc_offset(const Doc *d, const Json *position); // LSP position -> byte offset
uint32_t doc_offset_lc(const Doc *d, int line, int character);
Json *doc_position(const Doc *d, uint32_t off); // byte offset -> LSP position
int doc_column(const Doc *d, uint32_t off, int *line); // its column (LSP units); its line in *line
Json *doc_range(const Doc *d, uint32_t start, uint32_t end);
int doc_line_of(const Doc *d, uint32_t off);
bool doc_in_r(const Doc *d, uint32_t off); // is this offset R code (always, for an R file)?
TSNode doc_root(const Doc *d, int i);           // trees[i]'s root (a null node if none)
TSNode doc_root_at(const Doc *d, uint32_t off); // the root of the tree around off (null if none)
bool doc_has_error(const Doc *d);               // a syntax error in any tree?
void doc_ensure_trees(Doc *d);  // a workspace file's trees, for a while (its analysis is as before)
void doc_release_trees(Doc *d); // ... and dropped again (not if open)

// ---------------------------------------------------------------------------------------------
// analysis (analysis.c): what the code defines and uses

typedef enum { SYM_VAR, SYM_FUNC, SYM_PARAM, SYM_FOR } SymKind;

typedef struct {
  char *name;
  SymKind kind;
  uint32_t start, end;      // the name
  uint32_t full_start, full_end; // the whole definition (an assignment, a parameter)
  int scope;                // where it's bound
  char *sig;                // a function's parameters ("x, y = 2"), else NULL
  char **cols;              // names known statically (data.frame(a = , b = ), list(...)), else NULL
  int ncols;
  bool global_assign;       // `<<-`
} Def;

typedef struct {
  uint32_t start, end; // the function (parameters and body)
  int parent;          // -1 for the file
  int def;             // the def of the function's name, or -1 (an anonymous function)
} Scope;

typedef struct {
  char *name;
  uint32_t start, end;
  int scope;
  bool call; // f(...): the function called
} Ref;

typedef enum { CLS_S4, CLS_REF, CLS_R6 } ClassKind;
typedef struct {
  char *name;
  char **parents; // what it contains / inherits
  int nparents;
  uint32_t start, end;           // its name
  uint32_t full_start, full_end; // the call
  ClassKind kind;
} ClassDef;

typedef struct {
  char *generic, *sig; // setMethod("show", "Person", ...)
  uint32_t start, end, full_start, full_end;
} MethodDef;

typedef struct {
  char *name;
  uint32_t start, end;
  int level; // a section comment's level (# a ----: 1, ## b ----: 2)
} Section;

struct Analysis {
  Def *defs;
  int ndefs, cdefs;
  Scope *scopes; // scopes[0]: the file
  int nscopes, cscopes;
  Ref *refs;
  int nrefs, crefs;
  Section *sections;
  int nsections, csections;
  char **libs; // packages library()d / require()d, in order
  int nlibs, clibs;
  char **sources; // files source()d (as written)
  int nsources, csources;
  ClassDef *classes; // setClass, setRefClass, R6Class
  int nclasses, cclasses;
  MethodDef *methods; // setMethod
  int nmethods, cmethods;
  // defs by name: `order` sorts them by (name, scope, position); by_name: a name's first place in
  // it + 1; run_len: at that place, how many defs have the name
  Map by_name;
  int *order, *run_len;
  int *next_def;      // the next def of the same name (by scope, then position; -1: none)
  int *next_in_scope; // the next def of the same name in the same scope (-1: none)
};

Analysis *analyze(const Doc *d);
void analysis_free(Analysis *a);
int scope_at(const Analysis *a, uint32_t off); // the innermost scope at an offset
// the def that `name` at `off` refers to, in this document (NULL: none here; it may be global
// in another file, or a package's)
const Def *resolve(const Analysis *a, const char *name, uint32_t off);
// the same, when the innermost scope at `off` is known
const Def *resolve_in(const Analysis *a, const char *name, uint32_t off, int scope);
// the first def named `name` (then a->next_def[i]); -1 if none
int first_def(const Analysis *a, const char *name);
// the first def named `name` in scope s (then a->next_in_scope[i]); -1 if none
int first_def_in(const Analysis *a, int scope, const char *name);
const char *node_text(const Doc *d, TSNode n, char *buf, size_t n_buf);

// ---------------------------------------------------------------------------------------------
// workspace (workspace.c)

void workspace_init(const char *root);
void workspace_add_root(const char *path);
void workspace_remove_root(const char *path);
void workspace_track(const char *path);             // a file opened: find its project if it's new
const char *workspace_root_of(const char *path);    // its project's root, or NULL
bool same_project(const Doc *a, const Doc *b);
bool workspace_step(void); // idle work (indexing, rescans); false when there's nothing left now
extern bool g_work_done_progress;           // the client shows $/progress
void workspace_progress_ready(const char *id); // a response to window/workDoneProgress/create
// a global def of `name` in `from`'s project (open documents first; from NULL: anywhere); NULL if none
const Def *workspace_find(const char *name, const Doc *from, Doc **where);

// ---------------------------------------------------------------------------------------------
// packages (index.c)

typedef enum { EXP_FUNCTION, EXP_DATA, EXP_OTHER } ExpKind;

typedef struct {
  char *name;
  ExpKind kind;
  char *sig;   // functions' parameters
  char *cls;   // data: its class
} Export;

typedef struct {
  char *name, *version, *lib, *title;
  char *built;      // DESCRIPTION's Built: (a reinstall at the same version changes it)
  Export *exports;
  int nexports;
  bool loaded;      // the index is in memory
  bool requested;   // asked the worker to build it
  bool removed;     // no longer installed (kept: callers may hold it)
  double failed_at; // the worker couldn't index it (asked again a minute later)
  Map by_name;      // name -> Export*
} Package;

void index_init(void);
void index_set_libpaths(const char *lines); // from the worker: one per line
Package *index_package(const char *name);   // NULL if not installed
bool index_libraries_known(void);           // the libraries scanned (else nothing is installed)
bool index_ensure(Package *p);              // loaded now? (else, requested from the worker)
void index_received(const char *name, const char *data); // the worker built an index
void index_tick(void); // (idle: diagnostics again once requested indexes are in)
const Export *index_find(const char *pkg, const char *name);
// the installed packages (for library(...) completion)
void index_foreach_installed(void (*fn)(Package *, void *), void *ud);
// the packages a document sees: the default ones, what the console attached, what it library()s
int index_attached(const Doc *d, Package **out, int max);

// ---------------------------------------------------------------------------------------------
// the worker R (rworker.c)

typedef void (*WorkerCb)(void *ud, bool ok, const char *result);
void worker_start(void);
bool worker_alive(void);
// an asynchronous request; `cb` runs on the main thread (from main_dispatch_internal) with the
// result, or ok=false on an error or a timeout
void worker_call(const char *method, const char **args, int nargs, int timeout_ms, WorkerCb cb, void *ud);
void worker_handle(Json *msg);  // an internal message from the worker thread
void worker_tick(void);         // timeouts
void worker_stop(void);

// ---------------------------------------------------------------------------------------------
// console snapshots (console.c)

typedef struct {
  char *name, *cls, *summary;
  char *sig; // a function's parameters
  bool is_fun;
} CObj;

void console_init(void);
void console_refresh(void); // re-read snapshots that changed (cheap: a stat per console)
const CObj *console_find(const char *name);
void console_foreach(void (*fn)(const CObj *, void *), void *ud);
// the names under `path` ("df", "l$a"): columns, list names; NULL/0 if unknown
int console_names(const char *path, char ***out);
int console_search(char ***out); // the console's search() packages (without "package:")

// ---------------------------------------------------------------------------------------------
// features (features.c, complete.c, format.c)

extern Json *g_init_options;
extern int g_doc_width;

// the identifier at an offset
typedef struct {
  char name[256];
  uint32_t start, end;
  char pkg[128];   // pkg::name
  bool member;     // x$name or x@name
  TSNode node;
} Ident;
bool ident_at(const Doc *d, uint32_t off, Ident *id);
// the package `name` comes from, as the document sees it (pkg_hint: pkg::name); NULL if none
const Export *package_export(const Doc *d, const char *pkg_hint, const char *name, char *pkg_out, size_t n);

// code actions (actions.c)
void code_action(Doc *d, Json *params, Json *id);
void code_action_resolve(Json *action, Json *id);
// formatting lines [first, last] (last -1: all), then done(ud, edits or NULL, error) on the main thread
void formatting_cb(Doc *d, int first, int last, void (*done)(void *, Json *, const char *), void *ud);

void publish_diagnostics(Doc *d);
Json *document_symbols(Doc *d);
Json *workspace_symbols(const char *query);
Json *definition(Doc *d, uint32_t off);
void definition_request(Doc *d, uint32_t off, Json *id); // (into a package's source: asynchronously)
bool package_source_request(Doc *d, const char *pkg_hint, const char *name, Json *id);
void implementation_request(Doc *d, uint32_t off, Json *id);
Json *references(Doc *d, uint32_t off, bool include_decl);
Json *highlights(Doc *d, uint32_t off);
Json *rename_symbol(Doc *d, uint32_t off, const char *new_name, const char **why); // NULL: *why
Json *prepare_rename(Doc *d, uint32_t off);
void hover(Doc *d, uint32_t off, Json *id);           // responds itself (maybe later)
void signature_help(Doc *d, uint32_t off, Json *id);  // responds itself
void completion(Doc *d, uint32_t off, Json *id);      // responds itself
void completion_resolve(Json *item, Json *id);        // responds itself
void formatting(Doc *d, int first_line, int last_line, Json *id); // last_line -1: all

// pending requests that wait for the worker: cancelled ones are dropped
bool request_cancelled(const Json *id);
void request_forget(const Json *id);

// call context at an offset (complete.c, also used by signature help)
typedef struct {
  char fn[256];       // the function being called ("" if not in a call)
  char pkg[128];      // its pkg:: prefix, if any
  int arg_index;      // which argument the cursor is in (0-based)
  char used[32][64];  // the named arguments already given
  int nused;
  int named_before;   // how many of the arguments before the cursor's are named
  char current[64];   // the cursor's argument's name, if it's named (f(x = |))
  char data[256];     // the data (a pipe's left side, or the first argument), if known
  uint32_t open;      // offset of the call's "("
  char created[24][64]; // columns made earlier in the pipeline (mutate(z = ...), count() -> n)
  int ncreated;
} CallCtx;

// chunk options (chunkopts.c)
typedef struct {
  char *name, *desc;
  char **values; // what it takes, if a few (true/false, an enum)
  int nvalues;
} ChunkOpt;
int chunk_options(bool quarto, const ChunkOpt **out); // Quarto's (if found; else knitr's), or knitr's
bool call_context(const Doc *d, uint32_t off, CallCtx *c);
// help pages, as Markdown; mode: "full" (the page), "arg:<name>" (an argument's description)
const char *help_cached(const char *pkg, const char *topic, const char *mode);
void help_fetch(const char *pkg, const char *topic, const char *mode, void (*finish)(void *, const char *), void *ud);
const char *function_signature(Doc *d, const char *pkg, const char *fn, uint32_t off, char *src, size_t nsrc);
int split_params(const char *sig, int *starts, int *ends, int max);
void param_name(const char *sig, int s, int e, char *out, size_t n);
void request_cancel(const Json *id);

// roxygen (roxygen.c)
#define ROXY_MAX_PARAMS 64
typedef struct {
  char *title, *desc, *details, *ret, *examples;
  int np;
  char *pname[ROXY_MAX_PARAMS], *pdesc[ROXY_MAX_PARAMS];
} Roxy;
extern const char *const roxygen_tags[];
int roxygen_block(const Doc *d, int line); // the #' block above a line: its first line, or -1
bool roxygen_parse(const Doc *d, const Def *df, Roxy *r); // (roxygen_free after, either way)
void roxygen_free(Roxy *r);
const char *roxygen_param(const Roxy *r, const char *name); // NULL if not documented
char *roxygen_markdown(const Roxy *r);
char *roxygen_doc(const Doc *d, const Def *df); // NULL if none

// the def `name` at `off` in `d` refers to: here, else in its project (*where: its document)
const Def *find_def(Doc *d, const char *name, uint32_t off, Doc **where);
Json *location(const Doc *d, uint32_t s, uint32_t e);

// package projects (project.c)
typedef struct {
  char desc_path[4200], ns_path[4200];
  long long desc_mtime, ns_mtime;
  char *name;       // Package:
  char **declared;  // Depends, Imports, LinkingTo, Suggests, Enhances
  int ndeclared;
  char **attached;  // Depends, Imports, and the NAMESPACE's import()/importFrom()
  int nattached;
} Project;
const Project *project_of(const Doc *d); // NULL unless the document is in an R package
bool project_declares(const Project *p, const char *pkg);
Json *project_add_import(const Project *p, const char *pkg); // a WorkspaceEdit's changes

// diagnostics from the analysis (diagnose.c)
void analysis_diagnostics(Doc *d, Json *out, const Json *lints); // (what lintr says already: not again)
void diagnostics_refresh_open(void); // (and asks the client to refresh semantic tokens)
extern bool g_refresh_semantic;

// navigation (navigate.c)
Json *implementation(Doc *d, uint32_t off);
Json *call_hierarchy_prepare(Doc *d, uint32_t off);
Json *call_hierarchy_incoming(const Json *item);
Json *call_hierarchy_outgoing(const Json *item);
Json *type_hierarchy_prepare(Doc *d, uint32_t off);
Json *type_hierarchy_supertypes(const Json *item);
Json *type_hierarchy_subtypes(const Json *item);
Json *code_lenses(Doc *d);
Json *will_rename_files(const Json *params);

// syntax features (structure.c)
Json *folding_ranges(Doc *d);
Json *selection_ranges(Doc *d, const Json *positions);
Json *document_links(Doc *d);
Json *document_colors(Doc *d);
Json *color_presentations(Doc *d, const Json *params);
extern const char *const semantic_types[], *const semantic_modifiers[];
Json *semantic_tokens(Doc *d, const Json *range, const char *previous_result); // range/previous may be NULL
void semantic_forget(const char *uri);
Json *lint_diagnostics(Doc *d);
void lint_forget(const char *uri);
void lint_request(Doc *d);
