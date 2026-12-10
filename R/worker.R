# rls's worker R: it reads framed requests on fd 3 and writes framed responses on fd 4
# (little-endian int32s: request = id, nfields, then each field as length + bytes; response = id,
# status (0 ok, 1 error, 2 ok and about to restart), length + bytes). Started with this file on
# stdin; nothing it prints reaches the protocol.
local({
  # text is UTF-8 both ways: in a C/POSIX locale, R would mangle non-ASCII characters
  if (!isTRUE(l10n_info()[["UTF-8"]])) invisible(suppressWarnings(Sys.setlocale("LC_CTYPE", "C.UTF-8")))
  con_in <- file("/dev/fd/3", "rb", raw = TRUE)
  con_out <- file("/dev/fd/4", "wb", raw = TRUE)

  rd_int <- function() readBin(con_in, "integer", 1L, size = 4L, endian = "little")
  rd_str <- function() {
    n <- rd_int()
    if (!length(n)) stop("eof")
    if (n == 0L) return("")
    s <- rawToChar(readBin(con_in, "raw", n))
    Encoding(s) <- "UTF-8"
    s
  }
  respond <- function(id, status, text) {
    text <- paste(text, collapse = "\n")
    if (Encoding(text) == "latin1") text <- enc2utf8(text) # (else: UTF-8 already, as bytes)
    out <- charToRaw(text)
    writeBin(c(id, as.integer(status), length(out)), con_out, size = 4L, endian = "little")
    writeBin(out, con_out)
    flush(con_out)
  }

  # closes what a cut left open (a string, parentheses), so the result still parses as a unit
  balance <- function(s) {
    ch <- strsplit(s, "")[[1L]]
    stack <- character()
    q <- ""
    esc <- FALSE
    for (c in ch) {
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
  clip <- function(s, n = 40L) {
    s <- gsub("[[:space:]]+", " ", s)
    if (nchar(s) > n) balance(paste0(substr(s, 1L, n - 1L), "\u2026")) else s
  }
  one_line <- function(s) gsub("[\t\n\r]", " ", s)

  # "x, y = 2, ..." (a function's formals)
  signature <- function(f) {
    fm <- tryCatch(formals(if (is.primitive(f)) args(f) else f), error = function(e) NULL)
    if (is.null(fm)) return("")
    parts <- vapply(seq_along(fm), function(i) {
      n <- names(fm)[i]
      if (identical(fm[[i]], quote(expr = ))) return(n)
      paste(n, "=", clip(paste(deparse(fm[[i]], width.cutoff = 200L), collapse = " ")))
    }, "")
    one_line(paste(parts, collapse = ", "))
  }

  indexed <- 0L

  # name \t kind (f: function, d: data, o: other) \t signature \t class
  pkg_index <- function(pkg) {
    ns <- asNamespace(pkg)
    exports <- sort(getNamespaceExports(ns))
    exports <- exports[!startsWith(exports, ".__")]
    rows <- vapply(exports, function(n) {
      obj <- tryCatch(getExportedValue(pkg, n), error = function(e) NULL)
      if (is.function(obj)) {
        paste(one_line(n), "f", signature(obj), "", sep = "\t")
      } else {
        paste(one_line(n), "o", "", one_line(class(obj)[1L]), sep = "\t")
      }
    }, "")
    lazy <- tryCatch(.getNamespaceInfo(ns, "lazydata"), error = function(e) NULL)
    data <- if (is.environment(lazy)) sort(ls(lazy, all.names = TRUE)) else character()
    if (pkg == "datasets" && !length(data)) data <- sort(ls("package:datasets"))
    data_rows <- vapply(head(data, 1000L), function(n) {
      cls <- tryCatch(class(get(n, envir = if (is.environment(lazy) && length(ls(lazy))) lazy else as.environment("package:datasets")))[1L],
                      error = function(e) "")
      paste(one_line(n), "d", "", one_line(cls), sep = "\t")
    }, "")
    indexed <<- indexed + 1L
    paste(c(rows, data_rows), collapse = "\n")
  }

  # the installed packages that export `name`, one per line (for "Add library(pkg)"): from their
  # Meta/nsInfo.rds, without loading them; an exportPattern's package, if its help has the name
  providers <- function(name) {
    hits <- character()
    for (lib in .libPaths()) for (p in list.files(lib)) {
      ns <- tryCatch(readRDS(file.path(lib, p, "Meta", "nsInfo.rds")), error = function(e) NULL)
      if (is.null(ns) || p %in% hits) next
      ok <- name %in% ns$exports
      if (!ok && length(ns$exportPatterns)) {
        aliases <- tryCatch(names(readRDS(file.path(lib, p, "help", "aliases.rds"))), error = function(e) NULL)
        ok <- name %in% aliases && any(vapply(ns$exportPatterns, function(r) grepl(r, name), TRUE))
      }
      if (ok) hits <- c(hits, p)
    }
    paste(sort(hits), collapse = "\n")
  }

  # ---- help pages: Rd -> Markdown ----

  # an Rd fragment as Markdown text (inline)
  rd_md <- function(x, code = FALSE) {
    tag <- attr(x, "Rd_tag")
    if (is.null(tag)) tag <- ""
    if (!is.list(x)) {
      if (tag == "COMMENT") return("")
      return(paste(x, collapse = ""))
    }
    inner <- function(y = x, code_ = code) paste(vapply(y, rd_md, "", code = code_), collapse = "")
    tick <- function(s) {
      s <- gsub("`", "", trimws(s))
      if (code || !nzchar(s)) s else paste0("`", s, "`")
    }
    switch(tag,
      "\\code" = , "\\samp" = , "\\verb" = , "\\kbd" = , "\\option" = , "\\env" = , "\\file" = ,
      "\\command" = tick(inner(code_ = TRUE)),
      "\\link" = , "\\linkS4class" = if (code) inner() else tick(inner(code_ = TRUE)),
      "\\emph" = , "\\var" = , "\\dfn" = if (code) inner() else paste0("*", trimws(inner()), "*"),
      "\\strong" = , "\\bold" = if (code) inner() else paste0("**", trimws(inner()), "**"),
      "\\sQuote" = paste0("‘", inner(), "’"),
      "\\dQuote" = paste0("“", inner(), "”"),
      "\\dots" = , "\\ldots" = "...",
      "\\R" = "R",
      "\\cr" = "\n",
      "\\tab" = " | ",
      "\\enc" = rd_md(x[[1L]], code),
      "\\url" = paste0("<", trimws(inner()), ">"),
      "\\href" = paste0("[", rd_md(x[[2L]], code), "](", trimws(rd_md(x[[1L]], TRUE)), ")"),
      "\\email" = paste0("<", trimws(inner()), ">"),
      "\\eqn" = tick(rd_md(x[[length(x)]], TRUE)),
      "\\deqn" = paste0("\n\n    ", trimws(rd_md(x[[length(x)]], TRUE)), "\n\n"),
      "\\method" = , "\\S3method" = , "\\S4method" = rd_md(x[[1L]], code),
      "\\preformatted" = paste0("\n\n```\n", trimws(inner(code_ = TRUE), "right"), "\n```\n\n"),
      "\\itemize" = , "\\enumerate" = list_md(x, if (tag == "\\itemize") "-" else "1."),
      "\\describe" = paste0("\n\n", items_md(x), "\n\n"),
      "\\tabular" = paste0("\n\n", rd_md(x[[2L]], code), "\n\n"),
      "\\ifelse" = if (any(grepl("text", rd_md(x[[1L]], TRUE)))) rd_md(x[[2L]], code) else rd_md(x[[3L]], code),
      "\\if" = if (any(grepl("text", rd_md(x[[1L]], TRUE)))) rd_md(x[[2L]], code) else "",
      "\\out" = , "\\figure" = , "\\Sexpr" = , "\\newcommand" = , "\\renewcommand" = , "\\alias" = ,
      "\\keyword" = , "\\concept" = "",
      inner()
    )
  }
  # \itemize / \enumerate: bullets
  list_md <- function(x, bullet) {
    out <- character()
    cur <- NULL
    for (el in x) {
      if (identical(attr(el, "Rd_tag"), "\\item")) {
        if (!is.null(cur)) out <- c(out, cur)
        cur <- ""
      } else if (!is.null(cur)) {
        cur <- paste0(cur, rd_md(el))
      }
    }
    if (!is.null(cur)) out <- c(out, cur)
    out <- squash(out)
    out <- out[nzchar(out)]
    if (!length(out)) return("")
    paste0("\n\n", paste0(bullet, " ", out, collapse = "\n"), "\n\n")
  }
  squash <- function(s) trimws(gsub("[[:space:]]+", " ", s))
  # \item{name}{description} entries (\arguments, \value, \describe): name -> description
  items <- function(x) {
    res <- list()
    for (el in x) {
      if (identical(attr(el, "Rd_tag"), "\\item") && length(el) == 2L) {
        nm <- squash(rd_md(el[[1L]], TRUE))
        res[[length(res) + 1L]] <- list(name = nm, text = squash(rd_md(el[[2L]])))
      }
    }
    res
  }
  items_md <- function(x) {
    it <- items(x)
    if (!length(it)) return(squash(rd_md(x)))
    paste(vapply(it, function(i) paste0("- `", gsub(",\\s*", "`, `", i$name), "`: ", i$text), ""), collapse = "\n")
  }
  # a section's text: paragraphs (blank-line separated), wrapped
  para_md <- function(x, width) {
    txt <- rd_md(x)
    blocks <- strsplit(txt, "\n[[:space:]]*\n")[[1L]]
    out <- character()
    in_fence <- FALSE
    for (b in blocks) {
      lines <- strsplit(b, "\n")[[1L]]
      if (in_fence || any(startsWith(trimws(lines), "```")) || any(grepl("^(- |1\\. |    )", lines))) {
        # code, lists, display maths: as they are (lists: one item per line already)
        out <- c(out, paste(sub("^\\s+(?=[^ ])", "", lines, perl = TRUE)[seq_along(lines)], collapse = "\n"))
        if (sum(startsWith(trimws(lines), "```")) %% 2L == 1L) in_fence <- !in_fence
      } else {
        p <- squash(b)
        if (nzchar(p)) out <- c(out, paste(strwrap(p, width = width), collapse = "\n"))
      }
    }
    paste(out[nzchar(out)], collapse = "\n\n")
  }
  rd_section <- function(rd, tag) {
    for (el in rd) if (identical(attr(el, "Rd_tag"), tag)) return(el)
    NULL
  }

  help_rd <- function(pkg, topic) {
    h <- tryCatch(do.call(utils::help, list(topic, package = pkg, help_type = "text")), error = function(e) character())
    f <- as.character(h)
    if (!length(f)) return(NULL)
    utils:::.getHelpFile(f[1L])
  }

  # mode: "full" (the help page, as R prints it, in Markdown), "arg:<name>" (one argument's
  # description)
  help_page <- function(pkg, topic, width, mode = "full") {
    if (startsWith(mode, "arg:")) {
      rd <- help_rd(pkg, topic)
      if (is.null(rd)) return("")
      arg <- substring(mode, 5L)
      for (i in items(rd_section(rd, "\\arguments"))) {
        names <- trimws(strsplit(i$name, ",")[[1L]])
        if (arg %in% names) return(paste(strwrap(i$text, width = as.integer(width)), collapse = "\n"))
      }
      return("")
    }
    h <- tryCatch(do.call(utils::help, list(topic, package = pkg, help_type = "text")), error = function(e) character())
    f <- as.character(h)
    if (!length(f)) return("")
    rd <- utils:::.getHelpFile(f[1L])
    tf <- tempfile()
    on.exit(unlink(tf))
    tools::Rd2txt(rd, out = tf, options = list(underline_titles = FALSE, width = as.integer(width),
                                               sectionIndent = 0L, sectionExtra = 0L, itemBullet = "- "))
    lines <- readLines(tf, warn = FALSE, encoding = "UTF-8")
    lines <- gsub("_\b", "", lines, fixed = TRUE)
    lines <- sub("[[:space:]]+$", "", lines)
    out <- character()
    in_code <- FALSE
    section <- ""
    col <- 0L # Arguments: the column the descriptions start at (R right-aligns the names before it)
    for (i in seq_along(lines)) {
      l <- lines[i]
      if (section == "Arguments" && nzchar(l)) { # left-aligned: "name: text", continuations indented 2
        m <- regexpr(": ", l, fixed = TRUE)
        if (col == 0L && m > 0L) col <- m + 2L
        lead <- nchar(l) - nchar(sub("^ +", "", l))
        if (col > 0L && lead >= col - 1L) l <- paste0("  ", trimws(l))
        else if (col > 0L && m == col - 2L) l <- trimws(l)
      }
      if (grepl("^[A-Z][A-Za-z ]*:$", l)) {
        if (in_code) out <- c(out, "```")
        in_code <- FALSE
        title <- sub(":$", "", l)
        section <- title
        col <- 0L
        out <- c(out, "", paste0("**", title, "**"), "")
        if (title %in% c("Usage", "Examples")) {
          out <- c(out, "```r")
          in_code <- TRUE
        }
      } else if (i == 1L && nzchar(l)) {
        out <- c(out, paste0("### ", trimws(l)))
      } else {
        out <- c(out, l)
      }
    }
    if (in_code) out <- c(out, "```")
    # tidy: no blank lines at a code block's edges, no runs of blank lines, none at the ends
    keep <- rep(TRUE, length(out))
    for (i in seq_along(out)) {
      if (nzchar(out[i])) next
      prev <- if (i > 1L) out[i - 1L] else ""
      nxt <- if (i < length(out)) out[i + 1L] else ""
      if (i == 1L || i == length(out) || !nzchar(prev) || startsWith(prev, "```r") || nxt == "```") keep[i] <- FALSE
    }
    out <- out[keep]
    while (length(out) && !nzchar(out[1L])) out <- out[-1L]
    paste(out, collapse = "\n")
  }

  # The tidyverse guide's rule for calls, which styler leaves to you: a call that doesn't fit on
  # its line, or that already spans lines, gets one line per argument:
  #   f(
  #     a = 1,
  #     b = 2
  #   )
  # Only calls with at least two arguments, one of them named (so c(1, 2, ...), paste(...),
  # test_that("x", {...}) and lapply(x, function(i) {...}) are left alone) -- or, on a line that's
  # too long, one of them a call (ggplot(df, aes(...))) -- and none with comments inside. Returns the text with the line breaks added (styler then indents it), or NULL if none.
  split_args <- function(text, width) {
    pd <- tryCatch(getParseData(parse(text = text, keep.source = TRUE)), error = function(e) NULL)
    if (is.null(pd) || !nrow(pd)) return(NULL)
    lines <- strsplit(text, "\n", fixed = TRUE)[[1L]]
    pd <- pd[order(pd$line1, pd$col1), ]
    comments <- pd[pd$token == "COMMENT", ]
    kids <- split(seq_len(nrow(pd)), pd$parent)
    cands <- list()
    for (open in which(pd$token == "'('")) {
      k <- kids[[as.character(pd$parent[open])]]
      if (length(k) < 3L || pd$token[k[1L]] != "expr" || k[2L] != open || pd$token[k[length(k)]] != "')'") next
      inside <- k[3L:(length(k) - 1L)]
      if (!length(inside)) next
      close <- k[length(k)]
      named <- any(pd$token[inside] == "SYMBOL_SUB")
      within <- (pd$line1 > pd$line1[open] | (pd$line1 == pd$line1[open] & pd$col1 > pd$col1[open])) &
        (pd$line1 < pd$line1[close] | (pd$line1 == pd$line1[close] & pd$col1 < pd$col1[close]))
      nests_call <- any(within & pd$token == "SYMBOL_FUNCTION_CALL")
      # the arguments: start and end rows, split at the commas
      commas <- inside[pd$token[inside] == "','"]
      if (!length(commas)) next
      groups <- split(inside, cumsum(pd$token[inside] == "','"))
      groups <- lapply(groups, function(g) g[pd$token[g] != "','"])
      if (any(lengths(groups) == 0L)) next # (an empty argument: x[, 1]-like; leave it)
      first_line <- vapply(groups, function(g) pd$line1[g[1L]], 1L)
      last_line <- vapply(groups, function(g) max(pd$line2[g]), 1L)
      l1 <- pd$line1[open]
      l2 <- pd$line1[close]
      if (nrow(comments) && any(comments$line1 >= l1 & comments$line1 <= l2 &
                                  (comments$line1 > l1 | comments$col1 > pd$col1[open]) &
                                  (comments$line1 < l2 | comments$col1 < pd$col1[close]))) next
      ok <- first_line[1L] > l1 && l2 > last_line[length(last_line)] &&
        all(first_line[-1L] > last_line[-length(last_line)])
      if (ok) next
      too_long <- any(nchar(lines[l1:l2], type = "width") > width)
      if (l1 == l2 && !too_long) next
      # unnamed arguments only: when the line is too long and an argument is a call
      # (ggplot(df, aes(...)) yes; c(1, 2, ...) and paste("a", x, "b") no)
      if (!named && !(l1 == l2 && nests_call)) next
      # never next to a comment: a break would move it
      if (any(comments$line1 %in% c(l1, l2, pd$line1[commas]))) next
      cands[[length(cands) + 1L]] <- list(open = open, close = close, commas = commas, l1 = l1, l2 = l2,
                                          size = (pd$line2[close] - l1) * 10000 + pd$col1[close] - pd$col1[open])
    }
    if (!length(cands)) return(NULL)
    # a long line: split its outermost call first (what's inside may fit once it moves)
    cands <- cands[order(-vapply(cands, `[[`, 1, "size"))]
    chosen <- list()
    for (c in cands) {
      inner_of_chosen <- c$l1 == c$l2 && any(vapply(chosen, function(o) {
        o$l1 <= c$l1 && o$l2 >= c$l2 && (pd$line1[o$open] < c$l1 || pd$col1[o$open] < pd$col1[c$open]) &&
          (pd$line1[o$close] > c$l1 || pd$col1[o$close] > pd$col1[c$close])
      }, TRUE))
      if (!inner_of_chosen) chosen[[length(chosen) + 1L]] <- c
    }
    # the breaks: after "(" and each ",", before ")"; applied right to left on each line
    br <- do.call(rbind, lapply(chosen, function(c) {
      rbind(data.frame(line = pd$line1[c$open], col = pd$col2[c$open]),
            data.frame(line = pd$line1[c$commas], col = pd$col2[c$commas]),
            data.frame(line = pd$line1[c$close], col = pd$col1[c$close] - 1L))
    }))
    br <- unique(br)
    br <- br[order(br$line, -br$col), ]
    for (i in seq_len(nrow(br))) {
      l <- lines[br$line[i]]
      lines[br$line[i]] <- paste0(sub("[ \t]+$", "", substr(l, 1L, br$col[i])), "\n",
                                  sub("^[ \t]+", "", substring(l, br$col[i] + 1L)))
    }
    paste(lines, collapse = "\n")
  }

  transformers <- list()
  style <- function(text, tr, width = 0L) {
    if (!requireNamespace("styler", quietly = TRUE)) stop("styler is not installed")
    if (is.null(transformers[[tr]])) transformers[[tr]] <<- eval(parse(text = tr))
    out <- paste(styler::style_text(text, transformers = transformers[[tr]]), collapse = "\n")
    width <- as.integer(width)
    if (!is.na(width) && width > 0L) {
      for (pass in 1:5) { # (a split can leave an inner call that's still too long)
        s <- split_args(out, width)
        if (is.null(s) || identical(s, out)) break
        out <- paste(styler::style_text(s, transformers = transformers[[tr]]), collapse = "\n")
      }
    }
    out
  }

  # names of an object that lives in a package (a dataset): its columns
  object_names <- function(pkg, name) {
    obj <- tryCatch(getExportedValue(pkg, name), error = function(e) {
      tryCatch(get(name, envir = asNamespace(pkg)), error = function(e) NULL)
    })
    if (is.null(obj)) {
      lazy <- tryCatch(.getNamespaceInfo(asNamespace(pkg), "lazydata"), error = function(e) NULL)
      if (is.environment(lazy)) obj <- get0(name, envir = lazy)
    }
    if (is.null(obj) && pkg == "datasets") obj <- get0(name, envir = as.environment("package:datasets"))
    nm <- names(obj)
    if (is.null(nm)) "" else paste(one_line(head(nm, 500L)), collapse = "\n")
  }

  lint <- function(path, text) {
    if (!requireNamespace("lintr", quietly = TRUE)) stop("lintr is not installed")
    old <- setwd(dirname(path))
    on.exit(setwd(old), add = TRUE)
    # the editor's text, linted as the file it is (the project's .lintr applies); a file never
    # saved: as a copy in the temporary directory
    l <- if (!nzchar(text)) {
      lintr::lint(path, parse_settings = TRUE)
    } else if (file.exists(path)) {
      lintr::lint(path, text = strsplit(text, "\n", fixed = TRUE)[[1L]], parse_settings = TRUE)
    } else {
      tf <- file.path(tempdir(), basename(path))
      writeLines(text, tf, sep = "")
      on.exit(unlink(tf), add = TRUE)
      lintr::lint(tf, parse_settings = TRUE)
    }
    l <- as.data.frame(l)
    if (!nrow(l)) return("")
    paste(l$line_number, l$column_number, l$type, l$linter, one_line(l$message), sep = "\t", collapse = "\n")
  }

  # a package function's source, for go to definition: written to `path` (read-only there)
  fun_source <- function(pkg, name, path) {
    f <- get(name, envir = asNamespace(pkg))
    if (!is.function(f)) stop("not a function")
    src <- attr(f, "srcref")
    lines <- if (!is.null(src)) as.character(src) else deparse(f, width.cutoff = 100L)
    lines[1L] <- paste(if (make.names(name) == name) name else paste0("`", name, "`"), "<-", lines[1L])
    head <- sprintf("# %s::%s (%s %s), as installed; read-only", pkg, name, pkg, utils::packageVersion(pkg))
    dir.create(dirname(path), recursive = TRUE, showWarnings = FALSE)
    tmp <- paste0(path, ".tmp")
    writeLines(c(head, lines), tmp, useBytes = TRUE)
    file.rename(tmp, path)
    path
  }

  dispatch <- function(f) {
    switch(f[1L],
      ping = "pong",
      init = {
        eval(parse(text = f[2L]), globalenv())
        ""
      },
      libpaths = paste(.libPaths(), collapse = "\n"),
      pkg_index = pkg_index(f[2L]),
      providers = providers(f[2L]),
      help = help_page(f[2L], f[3L], f[4L], if (length(f) >= 5L) f[5L] else "full"),
      format = style(f[2L], f[3L], if (length(f) >= 4L) f[4L] else 0L),
      names = object_names(f[2L], f[3L]),
      lint = lint(f[2L], f[3L]),
      source = fun_source(f[2L], f[3L], f[4L]),
      stop("unknown method: ", f[1L])
    )
  }

  repeat {
    id <- rd_int()
    if (!length(id)) break
    nf <- rd_int()
    fields <- vapply(seq_len(nf), function(i) rd_str(), "")
    res <- tryCatch(list(0L, dispatch(fields)), error = function(e) list(1L, conditionMessage(e)))
    # many packages loaded for indexing: start afresh (memory), right after answering
    restart <- res[[1L]] == 0L && indexed >= 40L
    respond(id, if (restart) 2L else res[[1L]], res[[2L]])
    if (restart) break
  }
  q("no")
})
