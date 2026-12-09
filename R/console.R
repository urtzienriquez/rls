# rls's helper for your console R (R.nvim's, vim-slime's, any terminal's). Source it from
# ~/.Rprofile:
#
#   if (interactive() && nzchar(Sys.getenv("RLS_ID")))
#     source("~/.local/share/rls/console.R")
#
# After each top-level command, if something changed, it writes a snapshot of the global
# environment (objects, classes, the names of data frames and lists, functions' arguments) and
# the attached packages to a file that rls reads. There is no connection to lose: rls reads the
# newest snapshot when it needs one, and a failed write is retried after the next command.
local({
  id <- Sys.getenv("RLS_ID")
  if (!nzchar(id)) return(invisible())
  base <- Sys.getenv("XDG_RUNTIME_DIR")
  if (!nzchar(base)) base <- file.path("/tmp", paste0("rls-", Sys.info()[["user"]]))
  dir <- file.path(base, "rls", id)
  dir.create(dir, recursive = TRUE, showWarnings = FALSE, mode = "0700")
  path <- file.path(dir, paste0("console-", Sys.getpid(), ".snap"))
  tmp <- paste0(path, ".tmp")
  last <- ""
  max_names <- 200L

  clean <- function(s) gsub("[\t\n\r]", " ", s)

  describe <- function(x) {
    cls <- class(x)[1L]
    d <- dim(x)
    if (is.function(x)) return("function")
    if (!is.null(d)) return(paste0(cls, " [", paste(d, collapse = " x "), "]"))
    if (is.environment(x)) return(cls)
    paste0(cls, " [", length(x), "]")
  }

  # closes what a cut left open (a string, parentheses)
  balance <- function(s) {
    stack <- character()
    q <- ""
    esc <- FALSE
    for (c in strsplit(s, "")[[1L]]) {
      if (nzchar(q)) {
        if (esc) esc <- FALSE
        else if (c == "\\") esc <- TRUE
        else if (c == q) q <- ""
      } else if (c %in% c("\"", "'", "`")) {
        q <- c
      } else if (c %in% c("(", "[", "{")) {
        stack <- c(stack, c)
      } else if (c %in% c(")", "]", "}") && length(stack)) {
        stack <- stack[-length(stack)]
      }
    }
    closing <- c("(" = ")", "[" = "]", "{" = "}")
    paste0(s, q, paste(rev(closing[stack]), collapse = ""))
  }

  signature <- function(f) {
    fm <- tryCatch(formals(if (is.primitive(f)) args(f) else f), error = function(e) NULL)
    if (is.null(fm)) return("")
    parts <- vapply(seq_along(fm), function(i) {
      n <- names(fm)[i]
      if (identical(fm[[i]], quote(expr = ))) return(n)
      s <- paste(deparse(fm[[i]], width.cutoff = 200L), collapse = " ")
      if (nchar(s) > 40L) s <- balance(paste0(substr(s, 1L, 39L), "\u2026"))
      paste(n, "=", s)
    }, "")
    clean(paste(parts, collapse = ", "))
  }

  has_names <- function(x) {
    (is.list(x) || is.environment(x) || isS4(x)) && !is.function(x)
  }
  names_of <- function(x) {
    nm <- if (is.environment(x)) ls(x) else if (isS4(x) && !is.list(x)) methods::slotNames(x) else names(x)
    nm <- nm[!is.na(nm) & nzchar(nm)]
    head(nm, max_names)
  }

  # a cheap fingerprint of what's there: rewrite only when it changes
  fingerprint <- function(env, objs) {
    paste(c(search(), vapply(objs, function(n) {
      if (bindingIsActive(n, env)) return(n)
      x <- get(n, envir = env)
      # (functions: their parameters; lists: names two levels down -- what completion shows)
      paste(n, class(x)[1L], length(x), paste(dim(x), collapse = "x"),
            if (is.function(x)) tryCatch(signature(x), error = function(e) "")
            else if (is.list(x)) paste(c(head(names(x), max_names), vapply(head(x, 50L), function(e) {
              if (is.list(e)) paste(head(names(e), max_names), collapse = ",") else ""
            }, "")), collapse = ",") else "", sep = ":")
    }, "")), collapse = "\n")
  }

  write_snapshot <- function() {
    env <- globalenv()
    objs <- ls(env)
    fp <- fingerprint(env, objs)
    if (identical(fp, last) && file.exists(path)) return(invisible())
    pkgs <- sub("^package:", "", grep("^package:", search(), value = TRUE))
    out <- c("rls-snapshot 1", paste(c("search", pkgs), collapse = "\t"))
    for (n in objs) {
      if (bindingIsActive(n, env)) next
      x <- get(n, envir = env)
      fun <- is.function(x)
      out <- c(out, paste("obj", clean(n), clean(class(x)[1L]), clean(describe(x)),
                          if (fun) "1" else "0", if (fun) signature(x) else "", sep = "\t"))
      if (has_names(x)) {
        nm <- names_of(x)
        if (length(nm)) out <- c(out, paste(c("names", clean(n), clean(nm)), collapse = "\t"))
        if (is.list(x) && !is.data.frame(x)) { # one level further: l$a$
          for (k in nm) {
            y <- x[[k]]
            if (has_names(y) && !is.environment(y)) {
              nk <- names_of(y)
              if (length(nk)) out <- c(out, paste(c("names", clean(paste0(n, "$", k)), clean(nk)), collapse = "\t"))
            }
          }
        }
      }
    }
    writeLines(out, tmp, useBytes = TRUE)
    if (file.rename(tmp, path)) last <<- fp
    invisible()
  }

  callback <- function(...) {
    tryCatch(write_snapshot(), error = function(e) NULL)
    TRUE # (stay registered)
  }
  if ("rls" %in% getTaskCallbackNames()) removeTaskCallback("rls")
  addTaskCallback(callback, name = "rls")
  reg.finalizer(environment(), function(e) unlink(c(path, tmp)), onexit = TRUE)
  callback()
})
