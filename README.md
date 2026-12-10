# rls

A language server for R, in C. It works without R.nvim, without the `languageserver` package and
without an R console. It covers R scripts and the R chunks of R Markdown, Quarto and Rnw documents
(each chunk parsed on its own: a statement left unfinished in one is an error there, not the start
of the next chunk's).

- **completion**: arguments (`name = `), data frame columns and list names (`df$`, `x[["`,
  `df |> filter(`, `ggplot(df, aes(`), with the columns earlier steps make (`mutate(z = )`,
  `count()`'s `n`), local and workspace variables, the console's objects, packages' exports
  (`pkg::`, `library(`), with help pages as documentation; roxygen tags (`#' @`) and parameters
  (`#' @param `); chunk options (`#| `, from Quarto's own schema in `.qmd`; knitr's in
  ```` ```{r ...} ```` and `<<...>>=`) and their values; cross-references (`@fig-`, `@tbl-`,
  `\@ref(fig:`)
- **hover**: help pages (no signature: their Usage has it), definitions, your functions' roxygen documentation,
  console objects (class, dimensions, names)
- **signature help** (with roxygen `@param` descriptions for your functions), go to definition
  (into a package function's source, opened read-only from `~/.cache/rls/src`), declaration,
  references, rename (a parameter's name in calls of its function too, `f(a = 1)`; a name R
  needs backticks for gets them; reserved words are refused), document highlights
- **go to implementation**: a generic's S3 methods (`summary` -> `summary.myclass`) and S4 methods
  (`setMethod`); on a method, its generic
- **call hierarchy** (incoming and outgoing calls, across files) and **type hierarchy**
  (`setClass(contains =)`, `setRefClass`, `R6Class(inherit =)`)
- **code lenses**: "▶ Run test" on `test_that()`, `describe()`, `it()` (client command
  `rls.runTest`, arguments: the file's URI, the description's *value* (escapes decoded:
  `"adds \"q\""` gives `adds "q"`; quote it yourself for R), the call's line, 0-based)
- **semantic tokens**: namespaces, functions, parameters, variables, properties (`x$name`); modifiers
  `declaration`, `defaultLibrary` (packages'), `readonly` (loop variables), `global` (a file's
  variables used in a function), `deprecated` (functions calling `.Deprecated()`)
- **folding ranges**: brackets, `# Section ----` comments, comment and roxygen blocks,
  `#region`, chunks, Markdown/LaTeX headings, YAML front matter; **selection ranges**
- **document links**: file paths in strings (`source("x.R")`, `read.csv("data/x.csv")`,
  `here("data", "x.csv")`), `\input{}`, `[..](path)`, `child=`; **colours**: `"#RRGGBB"` and R's
  657 named colours, with a picker (`#RRGGBB`, name, `rgb()`)
- **renaming files** (`workspace/willRenameFiles`): `source()` paths that point to them follow
- document symbols (also `# Section ----` comments and labelled chunks), workspace symbols
- **projects**: every `.R`, `.Rmd`, `.qmd` and `.Rnw` file of a project is indexed, so definitions,
  references, rename, completion and workspace symbols work across files. A project is the nearest
  directory with `.git`, `DESCRIPTION`, `*.Rproj`, `renv.lock`, `_quarto.yml` or `.here`; one server
  holds any number of them, each kept apart, and notices files added, changed or deleted on disk
  (a rescan every 3 s)
- **diagnostics**: syntax errors (tree-sitter, as you type), and lintr's (on open, after a pause in
  typing, and on save); and from the analysis, as you type: unused variables and parameters in
  functions (faded warnings, as clangd shows them), calls to functions that exist nowhere (only once every attached package is
  indexed), `library()` of packages that aren't installed, and in a package, `pkg::` uses the
  DESCRIPTION doesn't declare (with a fix: add it to Imports). What lintr's
  `object_usage_linter` reports already isn't repeated
- **packages you develop**: in a project with a DESCRIPTION, its Depends and Imports and the
  NAMESPACE's imports count as attached
- **code actions**: lintr fixes, split/join arguments, `pkg::`, roxygen skeletons and missing
  `@param` lines, DESCRIPTION Imports; for a function no attached package has, `library(pkg)`
  (after the other `library()` calls) or `pkg::name`, for each installed package that exports it
- **progress**: indexing a large project shows `$/progress`
- **formatting**: styler, documents and ranges (in R Markdown/Rnw: just the R chunks)

## How it works

```
editor ──LSP──► rls (C, tree-sitter-r)
                 ├── worker R: package indexes, help pages, styler, lintr
                 └── console snapshots ◄── your R console(s) (R/console.R)
```

- **The code** is parsed by tree-sitter, incrementally, and analysed by scope (assignments,
  function parameters, loop variables, `library()`, `source()`).
- **Packages**: rls reads what is installed from the libraries' `DESCRIPTION` files. The worker R
  builds each package's index once per version and caches it in `~/.cache/rls/pkgs`.
- **The worker R** is a hidden R that rls starts and owns. It talks to rls over framed pipes and
  keeps styler loaded, so formatting takes milliseconds after the first time. rls never waits on
  it: if it's busy or gone, rls answers with what it already knows. A worker that dies is
  restarted.
- **Live objects** come from your own R sessions. `R/console.R`, sourced from `~/.Rprofile`,
  writes a snapshot of the global environment after each command, but only when something
  changed. The snapshot holds objects, classes, the names of data frames and lists, functions'
  arguments, and `search()`. rls reads the newest one when it needs it. There is no socket, so
  there is no connection to lose. A console that exits or crashes just stops counting.
- The protocol transport (framing, a send lock, EINTR-safe I/O, a queue) comes from
  [rdap](../rdap).

## Setup

```sh
make && make install   # ~/.local/bin/rls, ~/.local/share/rls/console.R
make test              # real LSP sessions against tests/fixtures (python3; R with styler)
```

Neovim (`lsp/rls.lua`, then `vim.lsp.enable("rls")`):

```lua
return {
  cmd = { "rls" },
  filetypes = { "r", "rmd", "rnoweb", "quarto" },
  root_markers = { ".git" },
  init_options = { styler = "styler::tidyverse_style(indent_by = 2L, strict = TRUE)" },
}
```

Live objects: give nvim an id that the R consoles it starts inherit, in `init.lua`:

```lua
vim.env.RLS_ID = tostring(vim.fn.getpid())
```

Then add this to `~/.Rprofile`:

```r
if (interactive() && nzchar(Sys.getenv("RLS_ID")) && file.exists("~/.local/share/rls/console.R"))
  source("~/.local/share/rls/console.R")
```

## Options (`initializationOptions`)

| option          | default | |
|-----------------|---------|-|
| `styler`        | `styler::tidyverse_style(indent_by = 2L, strict = TRUE)` | the transformers |
| `lint`          | `true`  | lintr diagnostics |
| `lineWidth`     | `0`     | if > 0: after styler, calls that don't fit in this width (or already span lines) get one argument per line, as the tidyverse guide asks |
| `lintDelay`     | `500`   | ms without typing before lintr checks the unsaved text; `-1`: only on open and save |
| `worker`        | `true`  | start the worker R (without it: no help, formatting, lintr, or new package indexes) |
| `workerInit`    | | R code the worker runs first (it skips `~/.Rprofile`) |
| `rPath`         | `R`     | the R to run (also `$RLS_R`) |
| `docWidth`      | `80`    | help pages' width |
| `dataFunctions` | | more functions whose arguments are a data frame's columns |
| `formatTimeout` | `60000` | ms |
| `codeLens`      | `true`  | |
| `diagnostics`   | `{ unused = true, unusedParameters = true, undefined = true }` | the analysis' diagnostics |

`--log FILE` (or `RLS_LOG=FILE`) logs the protocol traffic and the worker R's output.
