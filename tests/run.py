"""rls's tests: real LSP sessions against tests/fixtures. Run: make test (or python3 tests/run.py
[name ...]); RLS_TEST_LOG=dir keeps each session's log."""

import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import traceback

from lsp import Client, LspError, uri

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROJ = os.path.join(HERE, "fixtures", "proj")
TESTS = []
TMP = tempfile.mkdtemp(prefix="rls-test-")


def test(f):
    TESTS.append(f)
    return f


def eq(actual, expected, what=""):
    if actual != expected:
        raise AssertionError(f"{what}: expected {expected!r}, got {actual!r}")


def ok(cond, what):
    if not cond:
        raise AssertionError(what)


def fx(name):
    return os.path.join(PROJ, name)


def client(name, **kw):
    logdir = os.environ.get("RLS_TEST_LOG")
    if logdir:
        os.makedirs(logdir, exist_ok=True)
        kw["log"] = os.path.join(logdir, name + ".log")
    kw.setdefault("root", PROJ)
    return Client(**kw)


def labels(result):
    return [i["label"] for i in result["items"]]


def wait_until(fn, timeout=20, step=0.2):
    end = time.time() + timeout
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


def pos(r):
    return (r["range"]["start"]["line"], r["range"]["start"]["character"])


# ---------------------------------------------------------------------------------------------


@test
def symbols_and_sections(c):
    f = fx("basic.R")
    c.open(f)
    syms = c.request("textDocument/documentSymbol", {"textDocument": {"uri": uri(f)}})
    eq([s["name"] for s in syms], ["Data"], "top level")
    kids = [s["name"] for s in syms[0]["children"]]
    eq(kids, ["df", "scale_it", "i", "total", "Model"], "in the Data section")
    fn = syms[0]["children"][1]
    eq(fn["detail"], "function(x, factor = 2, ...)", "signature")
    eq([s["name"] for s in fn["children"]], ["y", "inner"], "the function's own")
    eq([s["name"] for s in syms[0]["children"][4]["children"]], ["fit"], "in Model")


@test
def syntax_errors(c):
    f = fx("bad.R")
    c.open(f)
    d = c.wait_notification("textDocument/publishDiagnostics", lambda m: m["params"]["uri"] == uri(f))
    diags = d["params"]["diagnostics"]
    ok(diags, "a syntax error is reported")
    eq(diags[0]["range"]["start"]["line"], 0, "on the first line")
    # fixed: no more errors
    c.change(f, "x <- c(1, 2)\ny <- 3\n")
    d = c.wait_notification("textDocument/publishDiagnostics", lambda m: m["params"]["uri"] == uri(f))
    eq(d["params"]["diagnostics"], [], "after the fix")


@test
def definitions_and_references(c):
    f = fx("basic.R")
    c.open(f)
    d = c.request("textDocument/definition", c.at(f, 6, 8))  # inner(y): y
    eq(pos(d), (4, 2), "y's definition")
    d = c.request("textDocument/definition", c.at(f, 5, 27))  # z + y in inner(): y, from the enclosing function
    eq(pos(d), (4, 2), "y from an enclosing scope")
    d = c.request("textDocument/definition", c.at(f, 9, 10))  # scale_it(
    eq(pos(d), (3, 0), "the function")
    refs = c.request("textDocument/references", c.at(f, 4, 2, context={"includeDeclaration": True}))
    eq(sorted(pos(r) for r in refs), [(4, 2), (5, 27), (6, 8)], "y's references")
    # x is a parameter of scale_it; another x elsewhere isn't the same
    refs = c.request("textDocument/references", c.at(f, 3, 21, context={"includeDeclaration": True}))
    eq(sorted(pos(r) for r in refs), [(3, 21), (4, 7)], "the parameter x")


@test
def workspace(c):
    f = fx("basic.R")
    c.open(f, open(f).read() + "helper_sum(1)\n")
    d = wait_until(lambda: c.request("textDocument/definition", c.at(f, 12, 3)))
    ok(d and d["uri"].endswith("helpers.R"), "defined in another file")
    syms = c.request("workspace/symbol", {"query": "shared"})
    eq([s["name"] for s in syms], ["shared_value"], "workspace symbols")


@test
def projects(c):
    def write(path, text):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as fh:
            fh.write(text)
    a, b = os.path.join(TMP, "projA"), os.path.join(TMP, "projB")
    write(os.path.join(a, "DESCRIPTION"), "Package: projA\n")
    write(os.path.join(a, "R", "a.R"), "fa <- function() 1\n")
    write(os.path.join(a, "notes.Rmd"), "# Notes\n\n```{r}\nfrom_rmd <- 2\n```\n")
    write(os.path.join(b, "b.Rproj"), "Version: 1.0\n")
    write(os.path.join(b, "b.R"), "fa <- function() 2\n")
    ua, ub = os.path.join(a, "use.R"), os.path.join(b, "use.R")
    write(ua, "fa()\nfrom_rmd\n")
    write(ub, "fa()\n")
    # files outside the editor's root: each finds its own project (DESCRIPTION, *.Rproj)
    c.open(ua)
    d = wait_until(lambda: c.request("textDocument/definition", c.at(ua, 0, 0)))
    ok(d["uri"].endswith("projA/R/a.R"), "defined in its project: " + d["uri"])
    d = wait_until(lambda: c.request("textDocument/definition", c.at(ua, 1, 2)))
    ok(d["uri"].endswith("notes.Rmd") and d["range"]["start"]["line"] == 3, "R Markdown chunks are indexed too")
    c.open(ub)
    d = wait_until(lambda: c.request("textDocument/definition", c.at(ub, 0, 0)))
    ok(d["uri"].endswith("projB/b.R"), "the other project's fa, not projA's")
    refs = c.request("textDocument/references", c.at(ub, 0, 0, context={"includeDeclaration": True}))
    ok(refs and all("/projB/" in r["uri"] for r in refs), "references stay in the project")
    # changes on disk, without the editor: a new file, a deleted one
    write(os.path.join(a, "R", "new.R"), "brand_new <- 1\n")
    c.change(ua, "fa()\nfrom_rmd\nbrand_new\n")
    d = wait_until(lambda: c.request("textDocument/definition", c.at(ua, 2, 2)), timeout=15)
    ok(d["uri"].endswith("R/new.R"), "a new file is picked up")
    os.remove(os.path.join(a, "R", "a.R"))
    wait_until(lambda: c.request("textDocument/definition", c.at(ua, 0, 0)) is None, timeout=15)


@test
def rename(c):
    f = fx("basic.R")
    c.open(f)
    prep = c.request("textDocument/prepareRename", c.at(f, 4, 2))
    eq(prep["placeholder"], "y", "prepareRename")
    edit = c.request("textDocument/rename", c.at(f, 4, 2, newName="y2"))
    edits = edit["changes"][uri(f)]
    eq(sorted(pos(e) for e in edits), [(4, 2), (5, 27), (6, 8)], "rename edits")
    eq({e["newText"] for e in edits}, {"y2"}, "new name")
    edit = c.request("textDocument/rename", c.at(f, 4, 2, newName="new name"))
    eq(edit["changes"][uri(f)][0]["newText"], "`new name`", "non-syntactic names get backticks")
    eq(c.request("textDocument/prepareRename", c.at(f, 11, 8)), None, "lm is a package's: not renamed")


@test
def highlights(c):
    f = fx("basic.R")
    c.open(f)
    h = c.request("textDocument/documentHighlight", c.at(f, 2, 0))
    eq(sorted((pos(x), x["kind"]) for x in h), [((2, 0), 3), ((9, 18), 2), ((11, 28), 2)], "df")


@test
def completion_locals_and_args(c):
    f = fx("basic.R")
    text = open(f).read() + "scale_it(fa\nscale_it(df$a\n"
    c.open(f, text)
    items = labels(c.request("textDocument/completion", c.at(f, 12, 11)))
    eq(items[0], "factor = ", "the argument first")
    items = labels(c.request("textDocument/completion", c.at(f, 13, 13)))
    eq(items, ["alpha"], "static columns of data.frame(...)")
    sig = c.request("textDocument/signatureHelp", c.at(f, 12, 11))
    eq(sig["signatures"][0]["label"], "scale_it(x, factor = 2, ...)", "signature")
    eq(sig["activeParameter"], 0, "the first argument")
    sig = c.request("textDocument/signatureHelp", c.at(f, 13, 13))
    eq(sig["activeParameter"], 0, "still the first")


@test
def completion_in_function_scope(c):
    f = fx("basic.R")
    lines = open(f).read().split("\n")
    lines.insert(6, "  fa")
    c.open(f, "\n".join(lines))
    items = c.request("textDocument/completion", c.at(f, 6, 4))
    got = [(i["label"], i.get("detail")) for i in items["items"]]
    ok(("factor", "local") in got, f"the parameter is offered: {got}")


@test
def packages(c):
    f = os.path.join(TMP, "pk.R")
    text = "rnor\nstats::sd\nlibrary(st\nlm(\n"
    c.open(f, text)
    items = wait_until(lambda: [i for i in c.request("textDocument/completion", c.at(f, 0, 4))["items"] if i["label"] == "rnorm"])
    ok(items, "rnorm from stats")
    eq(items[0]["labelDetails"], {"description": "stats"}, "its package, no signature")
    r = c.request("completionItem/resolve", items[0], timeout=15)
    ok("Normal" in r["documentation"]["value"], "help as documentation")
    items = labels(c.request("textDocument/completion", c.at(f, 1, 9)))
    ok("sd" in items, "pkg:: exports")
    items = labels(c.request("textDocument/completion", c.at(f, 2, 10)))
    ok("stats" in items and "stats4" in items, "installed packages")
    items = labels(c.request("textDocument/completion", c.at(f, 3, 3)))
    ok("formula = " in items and "data = " in items, "lm's arguments")
    h = c.request("textDocument/hover", c.at(f, 1, 8), timeout=15)
    v = h["contents"]["value"]
    ok(v.startswith("`stats`\n\n---\n") and "```r\nsd(x" not in v.split("---")[0], "hover: the package, then its help (no signature)")
    ok("Standard Deviation" in h["contents"]["value"], "hover: help")


@test
def argument_docs(c):
    f = os.path.join(TMP, "a.R")
    c.open(f, "cor(x, \nlm(formula, \nrnor\n")
    items = wait_until(lambda: [i for i in c.request("textDocument/completion", c.at(f, 0, 7))["items"] if i["label"] == "method = "])
    eq(items[0]["detail"], 'method = c("pearson", "kendall", "spearman")', "the argument's default")
    doc = c.request("completionItem/resolve", items[0], timeout=15)["documentation"]["value"]
    ok("correlation coefficient" in doc and "use" not in doc.split()[0:1], "just this argument's description")
    ok("na.or.complete" not in doc, "not the next argument's")
    args = [l for l in labels(c.request("textDocument/completion", c.at(f, 1, 12))) if l.endswith("= ")]
    ok("formula = " not in args and "data = " in args, "formula was given by position")
    items = [i for i in c.request("textDocument/completion", c.at(f, 1, 12))["items"] if i["label"].endswith("= ")]
    order = [i["label"] for i in sorted(items, key=lambda i: i["sortText"])]
    eq(order[:4], ["data = ", "subset = ", "weights = ", "na.action = "], "in the signature's order")
    it = [i for i in c.request("textDocument/completion", c.at(f, 2, 4))["items"] if i["label"] == "rnorm"][0]
    doc = c.request("completionItem/resolve", it, timeout=15)["documentation"]["value"]
    ok(doc.startswith("### The Normal Distribution\n\n**Description**\n\n"), doc[:120])
    ok("\n\n\n" not in doc and "```r\n\n" not in doc and "\\" not in doc, "no runs of blank lines, no escapes")
    ok("\nn: number of observations." in doc, "arguments left-aligned")
    ok("detail" not in it.get("labelDetails", {}), "no signature in the list")


@test
def cut_signatures_stay_whole(c):
    f = os.path.join(TMP, "s.R")
    c.open(f, 'g <- function(a = c("aaaaaaaaaa", "bbbbbbbbbbbb", "cccccccccccc", "dddd"), b = 1) a\ng(\n')
    items = c.request("textDocument/completion", c.at(f, 1, 2))["items"]
    got = {i["label"]: i["detail"] for i in items if i["label"].endswith("= ")}
    eq(got["b = "], "b = 1", "b is its own parameter")
    ok(got["a = "].endswith('…")'), "a's cut default is closed: " + got["a = "])


@test
def lint_while_editing(c):
    f = os.path.join(TMP, "l.R")
    c.open(f, "x <- 1\n")
    lintr = lambda: [d for d in c.diagnostics(f) if d.get("source") == "lintr"]
    time.sleep(2)
    c.change(f, "x = 1\n")  # (no save)
    got = wait_until(lambda: [d for d in lintr() if d["code"] == "assignment_linter"], timeout=15)
    ok(got, "lintr ran after the change, without a save")
    c.change(f, "x <- 1\n")
    wait_until(lambda: not [d for d in lintr() if d["code"] == "assignment_linter"], timeout=15)
    # lintr's unused variable: a faded warning over the whole name (as rls's own, and clangd's)
    c.change(f, "f <- function() {\n  total <- 1\n  2\n}\n")
    got = wait_until(lambda: [d for d in lintr() if "may not be used" in d["message"]], timeout=15)
    eq([(d["severity"], d.get("tags"), d["range"]["start"]["character"], d["range"]["end"]["character"]) for d in got],
       [(2, [1], 2, 7)], "lintr's unused variable")


@test
def code_actions(c):
    f = os.path.join(TMP, "ca.R")
    src = "x = sd(1:3)\nf <- function(a, b = 2) a\nm <- lm(y ~ x,\n  data = d)\nz <- stats::median(1:3)\n"
    c.open(f, src)
    lint = wait_until(lambda: [d for d in c.diagnostics(f) if d.get("code") == "assignment_linter"], timeout=15)
    def acts(line, ch, diags=()):
        p = {"line": line, "character": ch}
        r = c.request("textDocument/codeAction", {"textDocument": {"uri": uri(f)}, "range": {"start": p, "end": p},
                                                  "context": {"diagnostics": list(diags)}})
        return {a["title"]: a for a in r}
    a = acts(0, 6, lint)
    eq(list(a)[0], "Fix with styler (line 1)", "the styler fix first")
    r = c.request("codeAction/resolve", a["Fix with styler (line 1)"], timeout=30)
    eq(r["edit"]["changes"][uri(f)][0]["newText"], "x <- sd(1:3)\n", "styler's fix, resolved")
    eq(a["Ignore assignment_linter on this line"]["edit"]["changes"][uri(f)][0]["newText"], " # nolint: assignment_linter.", "nolint")
    ok("Write as stats::sd" in a and not any(t.startswith("Put each") for t in a), "pkg::, no split for one argument")
    ok("Add roxygen documentation for f()" in acts(1, 1), "roxygen")
    a = acts(2, 6)
    eq(a["Join arguments onto one line"]["edit"]["changes"][uri(f)][0]["newText"], "(y ~ x, data = d)", "join")
    eq(a["Put each argument on its own line"]["edit"]["changes"][uri(f)][0]["newText"], "(\n  y ~ x,\n  data = d\n)", "split")
    ok("Remove stats::" in acts(4, 12), "remove pkg::")



def project(name, files):
    """a project (a .git directory) in TMP with these files; its root"""
    root = os.path.join(TMP, name)
    os.makedirs(os.path.join(root, ".git"), exist_ok=True)
    for rel, text in files.items():
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
    return root


def decode_tokens(c, path, data):
    legend = c.init["capabilities"]["semanticTokensProvider"]["legend"]
    lines = open(path).read().split("\n")
    out, line, col = [], 0, 0
    for i in range(0, len(data), 5):
        line += data[i]
        col = data[i + 1] if data[i] else col + data[i + 1]
        mods = {m for k, m in enumerate(legend["tokenModifiers"]) if data[i + 4] >> k & 1}
        out.append((lines[line][col:col + data[i + 2]], legend["tokenTypes"][data[i + 3]], mods))
    return out


@test
def structure(c):
    f = fx("basic.R")
    c.open(f)
    td = {"textDocument": {"uri": uri(f)}}
    folds = c.request("textDocument/foldingRange", td)
    ok({"startLine": 3, "endLine": 6} in folds, f"the function's body folds: {folds}")
    ok({"startLine": 1, "endLine": 11, "kind": "region"} in folds, "the Data section folds")
    sel = c.request("textDocument/selectionRange", dict(td, positions=[{"line": 4, "character": 7}]))[0]
    chain = []
    while sel:
        chain.append(sel["range"])
        sel = sel.get("parent")
    eq(chain[0], {"start": {"line": 4, "character": 7}, "end": {"line": 4, "character": 8}}, "innermost: x")
    eq(chain[-1]["start"], {"line": 0, "character": 0}, "outermost: the document")
    ok(len(chain) >= 5, "expression, assignment, body, function, document")
    # (once stats' index is in: the cache starts empty)
    toks = wait_until(lambda: (lambda t: t if ("data.frame", "function", {"defaultLibrary"}) in t else None)(
        decode_tokens(c, f, c.request("textDocument/semanticTokens/full", td)["data"])), 30)
    ok(toks, "tokens")
    ok(("stats", "namespace", set()) in toks, "library(stats): a namespace")
    ok(("x", "parameter", {"declaration"}) in toks, "a parameter's declaration")
    ok(("data.frame", "function", {"defaultLibrary"}) in toks, "a package function")
    ok(("i", "variable", {"readonly"}) in toks, "a loop variable")
    ok(("alpha", "property", set()) in toks, "df$alpha")
    full = c.request("textDocument/semanticTokens/full", td)
    delta = c.request("textDocument/semanticTokens/full/delta", dict(td, previousResultId=full["resultId"]))
    eq(delta["edits"], [], "nothing changed: no edits")
    g = os.path.join(TMP, "links.R")
    open(os.path.join(TMP, "helpers2.R"), "w").write("h <- 1\n")
    c.open(g, 'plot(1, col = "#FF0000")\nx <- c("steelblue", "#abc", "nope")\nsource("helpers2.R")\n')
    cols = c.request("textDocument/documentColor", {"textDocument": {"uri": uri(g)}})
    eq([(x["range"]["start"]["line"], x["range"]["start"]["character"]) for x in cols], [(0, 15), (1, 8), (1, 21)], "colours")
    eq(cols[1]["color"]["red"], 70 / 255, "steelblue's red")
    pres = c.request("textDocument/colorPresentation", {"textDocument": {"uri": uri(g)}, "color": {"red": 1, "green": 0, "blue": 0, "alpha": 1},
                                                         "range": cols[0]["range"]})
    eq([p["label"] for p in pres], ["#FF0000", "red", "rgb(255, 0, 0, maxColorValue = 255)"], "presentations")
    links = c.request("textDocument/documentLink", {"textDocument": {"uri": uri(g)}})
    eq([l["target"] for l in links], [uri(os.path.join(TMP, "helpers2.R"))], "source() links")
    q = os.path.join(TMP, "t.qmd")
    c.open(q, "---\ntitle: x\n---\n\n# One\n\ntext\n\n```bash\n# not a heading\nls\n```\n\n## Two\n\n```{r}\nx <- 1\n```\n\nend\n")
    folds = c.request("textDocument/foldingRange", {"textDocument": {"uri": uri(q)}})
    ok({"startLine": 0, "endLine": 2} in folds, "the YAML header folds")
    ok({"startLine": 4, "endLine": 19, "kind": "region"} in folds, f"# One folds to the end: {folds}")
    ok(not any(fd["startLine"] == 9 for fd in folds), "a bash comment isn't a heading")


@test
def roxygen_docs(c):
    f = os.path.join(TMP, "rox.R")
    c.open(f, "#' Add two numbers\n#'\n#' Adds them, carefully.\n#'\n#' @param x the first,\n#'   a number\n"
              "#' @param y the second\n#' @return their sum\n#' @export\nadd <- function(x, y = 1, z) x + y\n"
              "add(1, )\n#' @\n#' @param \nf2 <- function(a, b) a\n")
    h = c.request("textDocument/hover", c.at(f, 10, 1))["contents"]["value"]
    ok("Add two numbers" in h and "x: the first, a number" in h and "Value:\ntheir sum" in h, h)
    sig = c.request("textDocument/signatureHelp", c.at(f, 10, 7))["signatures"][0]
    eq(sig["parameters"][1]["documentation"]["value"], "the second", "@param in signature help")
    eq(sig["documentation"]["value"], "Add two numbers", "the title")
    item = [i for i in c.request("textDocument/completion", c.at(f, 10, 7))["items"] if i["label"] == "y = "][0]
    eq(c.request("completionItem/resolve", item)["documentation"]["value"], "the second", "an argument's @param")
    tags = labels(c.request("textDocument/completion", c.at(f, 11, 4)))
    ok("param" in tags and "export" in tags, "roxygen tags")
    eq(labels(c.request("textDocument/completion", c.at(f, 12, 10))), ["a", "b"], "@param: the function's parameters")
    acts = c.request("textDocument/codeAction", {"textDocument": {"uri": uri(f)}, "range": {"start": {"line": 9, "character": 0},
                     "end": {"line": 9, "character": 0}}, "context": {"diagnostics": []}})
    add = [a for a in acts if a["title"].startswith("Add @param")]
    eq(len(add), 1, "add the missing @param")
    eq(add[0]["edit"]["changes"][uri(f)][0]["newText"], "#' @param z\n", "for z")
    eq(add[0]["edit"]["changes"][uri(f)][0]["range"]["start"]["line"], 7, "after the last @param")


@test
def navigation(c):
    root = project("nav", {
        "R/a.R": "summary_stats <- function(x, na.rm = TRUE, digits = 2) {\n  m <- helper(x)\n  round(m, digits)\n}\n"
                 "helper <- function(v) mean(v)\nsummary.myclass <- function(object, ...) \"mine\"\n"
                 "print.myclass <- function(x, ...) cat(\"x\")\nsetClass(\"Animal\", representation(name = \"character\"))\n"
                 "setClass(\"Dog\", contains = \"Animal\")\nsetGeneric(\"speak\", function(obj) standardGeneric(\"speak\"))\n"
                 "setMethod(\"speak\", \"Dog\", function(obj) \"woof\")\nBase <- R6::R6Class(\"Base\")\n"
                 "Child <- R6::R6Class(\"Child\", inherit = Base)\n",
        "R/b.R": "source(\"R/a.R\")\nrun <- function() {\n  summary_stats(c(1, 2), FALSE, 3)\n  rnorm(10, 2)\n}\n"
                 "summary_stats(1:3)\ntest_that(\"stats work\", {\n  expect_equal(1, 1)\n})\nsummary(1)\nspeak\nprint.myclass\n",
    })
    a, b = os.path.join(root, "R/a.R"), os.path.join(root, "R/b.R")
    c.open(a)
    c.open(b)
    impl = c.request("textDocument/implementation", c.at(b, 9, 2))
    eq([(uri_ := i["uri"], i["range"]["start"]["line"]) for i in impl], [(uri(a), 5)], "summary -> summary.myclass")
    impl = c.request("textDocument/implementation", c.at(b, 10, 2))
    eq([i["range"]["start"]["line"] for i in impl], [10], "speak -> setMethod")
    gen = c.request("textDocument/implementation", c.at(b, 11, 2), timeout=20)
    ok(gen and gen["uri"].endswith("/print.R"), f"print.myclass -> base's print: {gen}")
    item = c.request("textDocument/prepareCallHierarchy", c.at(a, 0, 2))[0]
    inc = c.request("callHierarchy/incomingCalls", {"item": item})
    eq(sorted((x["from"]["name"], len(x["fromRanges"])) for x in inc), [("b.R", 1), ("run", 1)], "callers")
    out = c.request("callHierarchy/outgoingCalls", {"item": item})
    eq([x["to"]["name"] for x in out], ["helper"], "callees (the project's)")
    th = c.request("textDocument/prepareTypeHierarchy", c.at(a, 8, 11))
    eq([t["name"] for t in th], ["Dog"], "a class")
    eq([t["name"] for t in c.request("typeHierarchy/supertypes", {"item": th[0]})], ["Animal"], "its parent")
    r6 = c.request("textDocument/prepareTypeHierarchy", c.at(a, 11, 1))
    eq([t["name"] for t in c.request("typeHierarchy/subtypes", {"item": r6[0]})], ["Child"], "R6 subclasses")
    eq(c.request("textDocument/codeLens", {"textDocument": {"uri": uri(a)}}), [], "no lenses on functions")
    tests = [l for l in c.request("textDocument/codeLens", {"textDocument": {"uri": uri(b)}}) if l.get("command")]
    eq(tests[0]["command"]["arguments"][1:], ["stats work", 6], "a test's lens")
    edit = c.request("workspace/willRenameFiles", {"files": [{"oldUri": uri(a), "newUri": uri(os.path.join(root, "R/alpha.R"))}]})
    eq(edit["changes"][uri(b)][0]["newText"], "R/alpha.R", "source() follows the rename")
    decl = c.request("textDocument/declaration", c.at(b, 2, 4))
    eq((decl["uri"], decl["range"]["start"]["line"]), (uri(a), 0), "declaration")
    src = c.request("textDocument/definition", c.at(b, 3, 4), timeout=20)
    ok(src and src["uri"].endswith("/stats_" + src["uri"].split("/stats_")[1].split("/")[0] + "/rnorm.R"), f"rnorm's source: {src}")
    text = open(uri_to_path(src["uri"])).read()
    ok(text.startswith("# stats::rnorm") and "rnorm <- function" in text, text[:200])


def uri_to_path(u):
    from urllib.parse import unquote
    return unquote(u[len("file://"):])


@test
def analysis_diagnostics(c):
    root = project("pkg", {
        "DESCRIPTION": "Package: mypkg\nVersion: 0.1\nDepends: R (>= 4.1)\nImports:\n    stats,\n    utils (>= 1.0)\nSuggests: testthat\n",
        "NAMESPACE": "importFrom(stats,sd)\n",
        "R/x.R": "library(dplyr)\nf <- function(a, b) {\n  unused_var <- 1\n  used <- 2\n  msg <- \"x\"\n  glue::glue(\"{msg}\")\n"
                 "  df |> filter(col > 1) |> mutate(z = col * 2)\n  lm(y ~ s(x) + Error(g), data = df)\n  undefined_fun(used)\n"
                 "  a\n}\nprint.foo <- function(x, ...) cat(\"foo\")\ng <- function() {\n  total <- 0\n"
                 "  for (i in 1:3) total <- total + i\n  quote(not_called())\n  total\n}\nlibrary(notapkg123)\n",
    })
    c.close()
    c2 = client("analysis_diagnostics2", env=c.env, options={"lint": False})
    f = os.path.join(root, "R/x.R")
    c2.open(f)
    want = {(1, "unused-parameter"), (2, "unused-variable"), (5, "missing-import"), (18, "package-not-installed")}
    got = wait_until(lambda: (lambda s: s if want <= s else None)({(d["range"]["start"]["line"], d.get("code")) for d in c2.diagnostics(f, 0.5)}), 30)
    ok(got, f"diagnostics: {c2.diagnostics(f)}")
    ok(not any(d.get("code") == "undefined-function" for d in c2.diagnostics(f)), "a missing package: no undefined-function check")
    eq({(d["severity"], tuple(d.get("tags", []))) for d in c2.diagnostics(f) if d.get("code", "").startswith("unused-")},
       {(2, (1,))}, "unused: faded warnings (as clangd)")
    c2.change(f, open(f).read().replace("library(notapkg123)\n", ""))
    got = wait_until(lambda: [d for d in c2.diagnostics(f, 0.5) if d.get("code") == "undefined-function"], 30)
    eq([(d["range"]["start"]["line"], d["message"]) for d in got], [(8, 'could not find function "undefined_fun"')], "undefined functions")
    miss = [d for d in c2.diagnostics(f) if d.get("code") == "missing-import"]
    acts = c2.request("textDocument/codeAction", {"textDocument": {"uri": uri(f)}, "range": miss[0]["range"], "context": {"diagnostics": miss}})
    fix = [a for a in acts if a["title"] == "Add glue to Imports in DESCRIPTION"]
    eq(fix[0]["edit"]["changes"][uri(os.path.join(root, "DESCRIPTION"))][0]["newText"], ",\n    glue", "the fix")
    codes = {d.get("code") for d in c2.diagnostics(f)}
    ok(codes <= {"unused-parameter", "unused-variable", "missing-import", "undefined-function"}, f"nothing else (columns, formulas, glue): {codes}")
    c2.close()


@test
def library_fixes(c):
    root = project("script", {
        "a.R": "# analysis\nlibrary(stats)\n\nx <- file_ext(\"a.csv\")\n",
        "b.R": "# header\n\n#' roxygen of f\nf <- function() file_ext(\"a.csv\")\n",
    })
    c.close()
    c2 = client("library_fixes2", env=c.env, options={"lint": False})

    def fixes(name):
        f = os.path.join(root, name)
        c2.open(f)
        und = wait_until(lambda: [d for d in c2.diagnostics(f, 0.5) if d.get("code") == "undefined-function"], 30)
        ok(und, f"{name}: undefined file_ext: {c2.diagnostics(f)}")
        acts = c2.request("textDocument/codeAction", {"textDocument": {"uri": uri(f)}, "range": und[0]["range"],
                                                       "context": {"diagnostics": und, "only": ["quickfix"]}})
        return f, {a["title"]: a for a in acts}

    f, a = fixes("a.R")
    ok("Add library(tools)" in a and "Write as tools::file_ext" in a, f"the fixes: {list(a)}")
    ed = a["Add library(tools)"]["edit"]["changes"][uri(f)][0]
    eq((ed["range"]["start"]["line"], ed["newText"]), (2, "library(tools)\n"), "after the last library()")
    ed = a["Write as tools::file_ext"]["edit"]["changes"][uri(f)][0]
    eq((ed["range"]["start"], ed["newText"]), ({"line": 3, "character": 5}, "tools::"), "pkg::")
    f, a = fixes("b.R")
    ed = a["Add library(tools)"]["edit"]["changes"][uri(f)][0]
    eq((ed["range"]["start"]["line"], ed["newText"]), (2, "library(tools)\n\n"), "no library() yet: above the code and its roxygen")
    c2.close()


@test
def completion_extras(c):
    q = os.path.join(TMP, "z.qmd")
    c.open(q, "---\ntitle: x\n---\n\n```{r}\n#| label: fig-scatter\n#| fig-cap: \"A scatter\"\n#| ec\n#| echo: \nplot(1)\n```\n\nSee @fig\n")
    ok("echo" in labels(c.request("textDocument/completion", c.at(q, 7, 5))), "#| options")
    vals = labels(c.request("textDocument/completion", c.at(q, 8, 9)))
    ok(vals[:2] == ["true", "false"] or vals == ["TRUE", "FALSE"], f"an option's values: {vals}")
    figs = c.request("textDocument/completion", c.at(q, 12, 8))["items"]
    eq([(i["label"], i.get("detail")) for i in figs], [("fig-scatter", "A scatter")], "@fig- references")
    r = os.path.join(TMP, "y.Rmd")
    c.open(r, "```{r setup, ec}\nx <- 1\n```\n\n```{r plot1, fig.cap = 'Cap'}\nplot(1)\n```\n\nSee \\@ref(fi\n")
    eq(labels(c.request("textDocument/completion", c.at(r, 0, 15))), ["echo"], "chunk header options")
    eq(labels(c.request("textDocument/completion", c.at(r, 8, 13))), ["fig:setup", "fig:plot1"], "\\@ref(")
    f = os.path.join(TMP, "pipe.R")
    c.open(f, "df <- data.frame(a = 1, b = 2)\ndf |> mutate(z = a * 2, `w w` = 1) |> count(a) |> filter()\n")
    got = [i["label"] for i in c.request("textDocument/completion", c.at(f, 1, 57))["items"]]
    ok({"a", "b", "z", "w w", "n"} <= set(got), f"columns, with the pipe's: {got}")


@test
def progress(c):
    files = {"R/f%d.R" % i: "f%d <- function() %d\n" % (i, i) for i in range(150)}
    root = project("many", files)
    c.close()
    c2 = client("progress2", env=c.env, root=root, caps={"window": {"workDoneProgress": True}})
    create = c2.wait_notification("window/workDoneProgress/create", timeout=20)
    c2.respond(create["id"], None)
    token = create["params"]["token"]
    kinds = []
    while "end" not in kinds:
        m = c2.wait_notification("$/progress", lambda m: m["params"]["token"] == token, timeout=20)
        kinds.append(m["params"]["value"]["kind"])
    eq(kinds[0], "begin", "begins")
    eq(kinds[-1], "end", "ends")
    c2.close()


@test
def refresh_requests(c):
    c.close()
    caps = {"workspace": {"semanticTokens": {"refreshSupport": True}}}
    c2 = client("refresh_requests2", env=c.env, caps=caps)
    f = os.path.join(TMP, "refresh.R")
    c2.open(f, "library(tools)\nfile_ext(\"a.R\")\n")
    # (tools' index arrives: tokens may change)
    m = c2.wait_notification("workspace/semanticTokens/refresh", timeout=30)
    c2.respond(m["id"], None)
    c2.close()


@test
def review_regressions(c):
    f = os.path.join(TMP, "rr.R")
    long = "$".join("a%d" % i + "b" * 250 for i in range(8))
    src = ("df <- data.frame(a = 1)\n"
           "f <- function() {\n  df <- df[df$a > 0, ]\n  df\n}\n"
           "count <- 1\nmake <- function() {\n  count <- 0\n  function() count <<- count + 1\n}\nprint(count)\n"
           "for (p in pkgs) library(p, character.only = TRUE)\n"
           "v <- c(" + ", ".join(str(i) for i in range(200)) + ")\n"
           + long + "$\n")
    c.open(f, src)
    # range formatting past the end: nothing, no crash
    r = c.request("textDocument/rangeFormatting", {"textDocument": {"uri": uri(f)}, "options": {},
        "range": {"start": {"line": 5000, "character": 0}, "end": {"line": 5001, "character": 0}}}, timeout=30)
    eq(r, [], "a range past the end")
    # a long a$b$...$ path: no completion, no overflow
    c.request("textDocument/completion", c.at(f, 14, len(long) + 1))
    # x <- f(x) in a function: the right side's df is the global one
    edits = c.request("textDocument/rename", c.at(f, 2, 2, newName="d2"))["changes"][uri(f)]
    eq(sorted(pos(e) for e in edits), [(2, 2), (3, 2)], "local df: its assignment and its later use only")
    # <<- sets the enclosing function's count, not the global one
    edits = c.request("textDocument/rename", c.at(f, 8, 13, newName="n"))["changes"][uri(f)]
    eq(sorted(pos(e) for e in edits), [(7, 2), (8, 13), (8, 23)], "count <<- in a closure")
    # library(p, character.only = TRUE): p is the loop variable
    edits = c.request("textDocument/rename", c.at(f, 11, 5, newName="q"))["changes"][uri(f)]
    eq(sorted(pos(e) for e in edits), [(11, 5), (11, 24)], "p in library(p, character.only = TRUE)")
    # more arguments than kept: no rewrite that would lose some
    acts = c.request("textDocument/codeAction", {"textDocument": {"uri": uri(f)}, "range": {"start": {"line": 12, "character": 6},
        "end": {"line": 12, "character": 6}}, "context": {"diagnostics": []}})
    ok(not any(a["title"].startswith("Put each") for a in acts), "no split of 200 arguments")
    # a stale styler fix is refused, not applied to other lines
    stale = {"title": "Fix with styler (line 1)", "kind": "quickfix", "data": {"uri": uri(f), "first": 0, "last": 0, "version": -5}}
    try:
        c.request("codeAction/resolve", stale)
        ok(False, "a stale resolve is an error")
    except Exception as e:
        ok("changed" in str(e), str(e))


@test
def documents(c):
    rmd = fx("doc.Rmd")
    c.open(rmd)
    d = c.request("textDocument/definition", c.at(rmd, 13, 6))
    eq(pos(d), (7, 0), "a variable from an earlier chunk")
    eq(c.request("textDocument/completion", c.at(rmd, 10, 3))["items"], [], "nothing in text")
    syms = c.request("textDocument/documentSymbol", {"textDocument": {"uri": uri(rmd)}})
    eq(syms[0]["name"], "setup", "a labelled chunk")
    eq(syms[0]["children"][0]["name"], "counts", "its variables")
    rnw = fx("doc.Rnw")
    c.open(rnw)
    d = c.request("textDocument/definition", c.at(rnw, 7, 9))
    eq(pos(d), (3, 0), "Rnw chunks")
    diags = c.wait_notification("textDocument/publishDiagnostics",
                                lambda m: m["params"]["uri"] == uri(rnw))["params"]["diagnostics"]
    eq([x for x in diags if x["source"] == "rls"], [], "LaTeX isn't a syntax error")


@test
def formatting_like_styler(c):
    f = os.path.join(TMP, "fmt.R")
    src = "f<-function(x,y){\nif(x>y){x}else{ y }\n}\nz = list(a=1,b=2)\n# keep\nok <- 1\n"
    with open(f, "w") as fh:
        fh.write(src)
    c.open(f, src)
    edits = c.request("textDocument/formatting", {"textDocument": {"uri": uri(f)}, "options": {"tabSize": 2, "insertSpaces": True}}, timeout=60)
    styled = subprocess.run(["Rscript", "-e", "cat(styler::style_text(readLines(commandArgs(TRUE)), transformers = "
                             "styler::tidyverse_style(indent_by = 2L, strict = TRUE)), sep = '\\n')", f],
                            capture_output=True, text=True).stdout
    # apply the edits
    lines = src.split("\n")
    text = src
    for e in sorted(edits, key=lambda e: (e["range"]["start"]["line"]), reverse=True):
        s, en = e["range"]["start"], e["range"]["end"]
        off = lambda p: sum(len(l) + 1 for l in lines[:p["line"]]) + p["character"]
        text = text[:off(s)] + e["newText"] + text[off(en):]
    eq(text, styled, "the same as styler")
    eq(len(edits), 1, "one edit, for the changed lines only")
    eq(edits[0]["range"]["end"]["line"], 4, "unchanged lines aren't touched")
    # a range: the second function only, keeping its indentation
    src2 = "g <- function() {\n  a<-1\n  b<-2\n}\n"
    c.change(f, src2)
    edits = c.request("textDocument/rangeFormatting", {"textDocument": {"uri": uri(f)}, "range": {
        "start": {"line": 1, "character": 0}, "end": {"line": 3, "character": 0}}, "options": {}}, timeout=60)
    eq([e["newText"] for e in edits], ["  a <- 1\n  b <- 2\n"], "range formatting")


@test
def formatting_one_argument_per_line(c):
    c.close()
    env = {k: v for k, v in c.env.items() if k in ("RLS_ID", "XDG_RUNTIME_DIR", "XDG_CACHE_HOME")}
    c2 = client("one_arg", env=env, options={"lineWidth": 80})
    try:
        f = os.path.join(TMP, "w.R")
        rest = ("x <- c(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24)\n"
                "y <- f(a = 1, b = 2)\n")
        src = ("micro <- micro_global(\n  loc = c(10, 10), timeinterval = 12, nyears = 5, soiltype = 3,\n"
               "  REFL = 1, elev = 1000, slope = 0.5, aspect = 0, lapse_max = 0.05\n)\n") + rest
        c2.open(f, src)
        edits = c2.request("textDocument/formatting", {"textDocument": {"uri": uri(f)}, "options": {"tabSize": 2, "insertSpaces": True}}, timeout=60)
        lines = src.split("\n")
        text = src
        for e in sorted(edits, key=lambda e: (e["range"]["start"]["line"]), reverse=True):
            off = lambda p: sum(len(l) + 1 for l in lines[:p["line"]]) + p["character"]
            text = text[:off(e["range"]["start"])] + e["newText"] + text[off(e["range"]["end"]):]
        eq(text, "micro <- micro_global(\n  loc = c(10, 10),\n  timeinterval = 12,\n  nyears = 5,\n  soiltype = 3,\n"
                 "  REFL = 1,\n  elev = 1000,\n  slope = 0.5,\n  aspect = 0,\n  lapse_max = 0.05\n)\n" + rest,
           "split; c(...) and short calls left alone")
    finally:
        c2.close()


@test
def formatting_chunks(c):
    rmd = os.path.join(TMP, "f.Rmd")
    src = "# Title\n\nText  with  spaces.\n\n```{r}\nx<-1\n```\n\n```{r}\ny = 2\n```\n"
    c.open(rmd, src)
    edits = c.request("textDocument/formatting", {"textDocument": {"uri": uri(rmd)}, "options": {}}, timeout=60)
    eq(sorted((pos(e), e["newText"]) for e in edits), [((5, 0), "x <- 1\n"), ((9, 0), "y <- 2\n")], "the chunks only")


@test
def console_snapshot(c):
    env = dict(c.env, TMPDIR=TMP)  # (this R is killed below: its tempdir goes with the test's)
    console = subprocess.Popen(["R", "--no-save", "--quiet", "--interactive"], stdin=subprocess.PIPE,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, text=True)
    try:
        console.stdin.write(f"source('{ROOT}/R/console.R')\n"
                            "obs <- data.frame(site = 'a', `odd name` = 2, check.names = FALSE)\n"
                            "myfun <- function(aa, bb = 3) aa\n"
                            "cfg <- list(db = list(host = 'h'), name = 'x')\n")
        console.stdin.flush()
        f = os.path.join(TMP, "c.R")
        c.open(f, "obs$\ncfg$db$\nmyfun(\nobs[[\"\nwith(obs, \n")
        got = wait_until(lambda: [i.get("insertText", i["label"]) for i in
                                  c.request("textDocument/completion", c.at(f, 0, 4))["items"]])
        eq(got, ["site", "`odd name`"], "columns, quoted when needed")
        eq(labels(c.request("textDocument/completion", c.at(f, 1, 7))), ["host"], "nested lists")
        eq(labels(c.request("textDocument/completion", c.at(f, 2, 6)))[:2], ["aa = ", "bb = "], "console functions")
        eq(labels(c.request("textDocument/completion", c.at(f, 3, 6))), ["site", "odd name"], "x[[\"")
        ok("site" in labels(c.request("textDocument/completion", c.at(f, 4, 10))), "with(df, ")
        # a change in the console shows up
        console.stdin.write("obs$extra <- 1\n")
        console.stdin.flush()
        got = wait_until(lambda: "extra" in labels(c.request("textDocument/completion", c.at(f, 0, 4))))
        ok(got, "a new column")
        # the console crashes: rls doesn't care, and its snapshot goes
        console.kill()
        console.wait()
        gone = wait_until(lambda: labels(c.request("textDocument/completion", c.at(f, 0, 4))) == [])
        ok(gone, "a dead console's snapshot is dropped")
    finally:
        if console.poll() is None:
            console.kill()


@test
def worker_crash(c):
    f = os.path.join(TMP, "w.R")
    c.open(f, "lm\n")
    h = c.request("textDocument/hover", c.at(f, 0, 1), timeout=15)
    ok(h, "hover works")
    # kill the worker R: requests still get answers, and it comes back
    out = subprocess.run(["pgrep", "-P", str(c.proc.pid)], capture_output=True, text=True).stdout.split()
    ok(out, "a worker process")
    for p in out:
        os.kill(int(p), signal.SIGKILL)
    t = time.time()
    h = c.request("textDocument/hover", c.at(f, 0, 1), timeout=5)
    ok(time.time() - t < 4, "an answer, without waiting for R")
    ok(h and h["contents"]["value"].startswith("`stats`"), "the package, from the cache")
    back = wait_until(lambda: subprocess.run(["pgrep", "-P", str(c.proc.pid)], capture_output=True, text=True).stdout.split())
    ok(back and back != out, "a new worker")
    src = "a<-1\n"
    c.change(f, src)
    edits = wait_until(lambda: _try(lambda: c.request("textDocument/formatting", {"textDocument": {"uri": uri(f)}, "options": {}}, timeout=30)))
    eq(edits[0]["newText"], "a <- 1\n", "the new worker formats")


def _try(fn):
    try:
        return fn()
    except LspError:
        return None


@test
def many_requests_while_busy(c):
    # completion and symbols are answered while the worker is busy (formatting a big file)
    f = os.path.join(TMP, "big.R")
    big = "".join(f"v{i}<-function(a,b){{a+b}}\n" for i in range(300))
    c.open(f, big + "v1\n")
    fid = c.send_request("textDocument/formatting", {"textDocument": {"uri": uri(f)}, "options": {}})
    t = time.time()
    for k in range(50):
        c.request("textDocument/completion", c.at(f, 300, 2))
    c.request("textDocument/documentSymbol", {"textDocument": {"uri": uri(f)}})
    ok(time.time() - t < 3, f"50 completions in {time.time() - t:.2f}s while R works")
    c.response(fid, timeout=120)


@test
def utf16_positions(c):
    c.close()
    c2 = client("utf16", utf8=False)
    try:
        eq(c2.init["capabilities"]["positionEncoding"], "utf-16", "negotiated")
        f = os.path.join(TMP, "u.R")
        c2.open(f, "émoji <- \"😀\"; abc <- 1\nabc\n")
        d = c2.request("textDocument/definition", c2.at(f, 1, 1))
        eq(pos(d), (0, 15), "a UTF-16 column (the emoji is two units)")
    finally:
        c2.close()


# ---------------------------------------------------------------------------------------------
# regressions


def _sel_nests(r):
    key = lambda q: (q["line"], q["character"])
    prev = None
    while r:
        g = r["range"]
        if prev:
            ok(key(g["start"]) <= key(prev["start"]) and key(g["end"]) >= key(prev["end"]), f"{g} contains {prev}")
        prev, r = g, r.get("parent")


@test
def chunks_parse_alone(c):
    rmd = os.path.join(TMP, "alone.Rmd")
    src = ("---\ntitle: t\n---\n\n```{r}\ny <- \n```\n\nSome text.\n\n```{r}\nz <- 2\n```\n\n"
           "```{r}\nf(1,\n```\n\nmore\n\n```{r}\ng <- 3\n```\n")
    c.open(rmd, src)
    diags = c.wait_notification("textDocument/publishDiagnostics", lambda m: m["params"]["uri"] == uri(rmd))
    lines = sorted(x["range"]["start"]["line"] for x in diags["params"]["diagnostics"] if x["source"] == "rls")
    eq(lines, [5, 15], "each chunk's error in that chunk")
    syms = c.request("textDocument/documentSymbol", {"textDocument": {"uri": uri(rmd)}})
    eq([(s["name"], s["range"]["start"]["line"], s["range"]["end"]["line"]) for s in syms],
       [("y", 5, 5), ("z", 11, 11), ("g", 21, 21)], "symbols stay in their chunks")
    for line, ch in ((5, 0), (11, 2), (15, 2), (21, 0)):
        r = c.request("textDocument/selectionRange", {"textDocument": {"uri": uri(rmd)}, "positions": [{"line": line, "character": ch}]})
        _sel_nests(r[0])
    # an edit inside a chunk (the trees are reused): finishing y's statement
    c.change(rmd, "1", {"start": {"line": 5, "character": 5}, "end": {"line": 5, "character": 5}})
    d = c.request("textDocument/definition", c.at(rmd, 21, 0))
    eq(pos(d), (21, 0), "g")
    diags = c.wait_notification("textDocument/publishDiagnostics", lambda m: m["params"]["uri"] == uri(rmd))
    eq(sorted(x["range"]["start"]["line"] for x in diags["params"]["diagnostics"] if x["source"] == "rls"), [15], "fixed")


def _apply(src, edits):
    lines = src.split("\n")
    off = lambda p: sum(len(l) + 1 for l in lines[:p["line"]]) + p["character"]
    for e in sorted(edits, key=lambda e: off(e["range"]["start"]), reverse=True):
        src = src[:off(e["range"]["start"])] + e["newText"] + src[off(e["range"]["end"]):]
    return src


@test
def formatting_keeps_strings_and_indents(c):
    f = os.path.join(TMP, "fs.R")
    src = 'f <- function() {\n  x <- "a\nb"\n  y<-1\n}\n'
    c.open(f, src)
    edits = c.request("textDocument/rangeFormatting", {"textDocument": {"uri": uri(f)}, "range": {
        "start": {"line": 1, "character": 0}, "end": {"line": 4, "character": 0}}, "options": {}}, timeout=60)
    eq(_apply(src, edits), 'f <- function() {\n  x <- "a\nb"\n  y <- 1\n}\n', "a string's lines aren't indented")
    # a chunk in a list item: its code stays indented as its fence is
    rmd = os.path.join(TMP, "li.Rmd")
    src = "1. Item\n\n    ```{r}\n    x<-1\n    if (x) {\n    y\n    }\n    ```\n"
    c.open(rmd, src)
    edits = c.request("textDocument/formatting", {"textDocument": {"uri": uri(rmd)}, "options": {}}, timeout=60)
    eq(_apply(src, edits), "1. Item\n\n    ```{r}\n    x <- 1\n    if (x) {\n      y\n    }\n    ```\n", "indented chunk")


@test
def restart_worker_answers_calls(c):
    f = os.path.join(TMP, "rw.R")
    c.open(f, "".join(f"v{i}<-function(a,b){{a+b}}\n" for i in range(300)))
    c.request("textDocument/hover", c.at(f, 0, 1), timeout=15)
    fid = c.send_request("textDocument/formatting", {"textDocument": {"uri": uri(f)}, "options": {}})
    c.request("workspace/executeCommand", {"command": "rls.restartWorker"})
    t = time.time()
    try:
        c.response(fid, timeout=10)
    except LspError as e:
        ok("no response" not in str(e), "answered: " + str(e))
    ok(time.time() - t < 5, "not left waiting")


@test
def empty_imports_field(c):
    root = project("emptyimp", {"DESCRIPTION": "Package: ei\nVersion: 0.1\nImports:\nSuggests: testthat\n",
                                "R/f.R": "f <- function() glue::glue(\"x\")\n"})
    f = os.path.join(root, "R/f.R")
    c.open(f)
    miss = wait_until(lambda: [d for d in c.diagnostics(f, 0.3) if d.get("code") == "missing-import"], 30)
    acts = c.request("textDocument/codeAction", {"textDocument": {"uri": uri(f)}, "range": miss[0]["range"], "context": {"diagnostics": miss}})
    fix = [a for a in acts if a["title"] == "Add glue to Imports in DESCRIPTION"][0]
    ed = fix["edit"]["changes"][uri(os.path.join(root, "DESCRIPTION"))][0]
    eq((pos(ed), ed["newText"]), ((2, 8), "\n    glue"), "no comma in an empty field")


@test
def rename_names_and_arguments(c):
    root = project("ren", {"r.R": "f <- function(a, b = 2) a + b\nf(a = 3)\nf(b = 1, a = 2)\ng <- function() {\n"
                                  "  h <- function(a) a\n  h(a = 1)\n  f(a = 9)\n}\nx <- 1\n",
                           "other.R": "f(a = 5)\n"})
    f, o = os.path.join(root, "r.R"), os.path.join(root, "other.R")
    c.open(f)
    wait_until(lambda: c.request("textDocument/references", c.at(f, 0, 0, context={"includeDeclaration": True})) and
               len(c.request("textDocument/references", c.at(f, 0, 0, context={"includeDeclaration": True}))) == 5)
    ch = c.request("textDocument/rename", c.at(f, 0, 14, newName="aa"))["changes"]
    eq(sorted(pos(e) for e in ch[uri(f)]), [(0, 14), (0, 24), (1, 2), (2, 9), (6, 4)], "the parameter, and f(a = )")
    eq([pos(e) for e in ch[uri(o)]], [(0, 2)], "in another file")
    ch = c.request("textDocument/rename", c.at(f, 4, 16, newName="z"))["changes"]
    eq(sorted(pos(e) for e in ch[uri(f)]), [(4, 16), (4, 19), (5, 4)], "a local function's parameter: its calls only")
    for bad in ("if", "TRUE", "...", "..2", "NA_real_"):
        try:
            c.request("textDocument/rename", c.at(f, 8, 0, newName=bad))
            ok(False, bad + " refused")
        except LspError as e:
            ok("reserved" in str(e), str(e))
    for name, text in ((".1x", "`.1x`"), ("_a", "`_a`"), ("ok.2", "ok.2")):
        ch = c.request("textDocument/rename", c.at(f, 8, 0, newName=name))["changes"]
        eq(ch[uri(f)][0]["newText"], text, name)


@test
def completion_quotes_local_names(c):
    f = os.path.join(TMP, "cq.R")
    c.open(f, "`my var` <- 1\n`if` <- 2\nmy\n")
    items = c.request("textDocument/completion", c.at(f, 2, 2))["items"]
    got = [(i["label"], i.get("insertText")) for i in items if i["label"] == "my var"]
    eq(got, [("my var", "`my var`")], "backticked")


@test
def symlinked_root(c):
    real = project("real7", {"main.R": "source(\"sub/h.R\")\nnot_a_real_fn_q(1)\n", "sub/h.R": "h <- 1\n"})
    link = os.path.join(TMP, "link7")
    os.symlink(real, link)
    c.close()
    c2 = client("symlinked_root", env=c.env, root=link, options={"lint": False})
    try:
        m = os.path.join(link, "main.R")
        c2.open(m)
        got = wait_until(lambda: [d for d in c2.diagnostics(m, 0.5) if d.get("code") == "undefined-function"], 30)
        ok(got, "source()d through the link: still checked")
        r = wait_until(lambda: c2.request("workspace/willRenameFiles", {"files": [{
            "oldUri": uri(os.path.join(link, "sub/h.R")), "newUri": uri(os.path.join(link, "sub/h2.R"))}]}))
        eq(r["changes"][uri(m)][0]["newText"], "sub/h2.R", "the source() path")
    finally:
        c2.close()


@test
def big_files_in_git_skipped(c):
    root = project("bigsym", {"small.R": "small_sym_q <- 1\n"})
    shutil.rmtree(os.path.join(root, ".git"))
    subprocess.run(["git", "init", "-q", root], check=True)
    with open(os.path.join(root, "big.R"), "w") as fh:
        fh.write("big_sym_q <- 1\n" + "x <- c(" + "1," * 1200000 + "1)\n")
    c.close()
    c2 = client("big_files_in_git", env=c.env, root=root, options={"worker": False})
    try:
        ok(wait_until(lambda: c2.request("workspace/symbol", {"query": "small_sym_q"})), "the small file")
        eq(c2.request("workspace/symbol", {"query": "big_sym_q"}), [], "the big one isn't indexed")
    finally:
        c2.close()


@test
def no_libraries_no_package_warnings(c):
    c.close()
    env = dict(c.env, XDG_CACHE_HOME=os.path.join(TMP, "nocache"))
    c2 = client("no_libraries", env=env, options={"worker": False})
    try:
        f = os.path.join(TMP, "nl.R")
        c2.open(f, "library(stats)\nlibrary(notapkgzz)\n")
        c2.drain(1)
        eq([d["message"] for d in c2.diagnostics(f, 0.5) if d.get("code") == "package-not-installed"], [], "nothing known: nothing said")
    finally:
        c2.close()


@test
def invalid_utf8_columns(c):
    c.close()
    c2 = client("invalid_utf8", utf8=False, options={"worker": False})
    try:
        root = project("lat", {})
        with open(os.path.join(root, "lat.R"), "wb") as fh:
            fh.write(b'x <- "\xe9t\xe9"; target_q <- 1\n')
        u = os.path.join(root, "use.R")
        with open(u, "w") as fh:
            fh.write("target_q + 1\n")
        c2.open(u)
        d = wait_until(lambda: c2.request("textDocument/definition", c2.at(u, 0, 1)))
        eq((pos(d), d["range"]["end"]["character"]), ((0, 12), 20), "a Latin-1 byte is one unit")
    finally:
        c2.close()


@test
def protocol_edges(c):
    rmd = os.path.join(TMP, "unclosed.Rmd")
    c.open(rmd, "# T\n\n```{r}\nx <- 1\ny <- 2\n")
    folds = c.request("textDocument/foldingRange", {"textDocument": {"uri": uri(rmd)}})
    ok(all(f["endLine"] <= 5 for f in folds) and any(f["startLine"] == 2 for f in folds), f"within the document: {folds}")
    # \r alone is a line break; \r\n one too
    f = os.path.join(TMP, "cr.R")
    c.open(f, "a <- 1\rb <- a\r\nb\n")
    eq(pos(c.request("textDocument/definition", c.at(f, 1, 5))), (0, 0), "a, from line 1")
    eq(pos(c.request("textDocument/definition", c.at(f, 2, 0))), (1, 0), "b, after \\r\\n")
    # \u0000 doesn't end the document
    z = os.path.join(TMP, "nul.R")
    c.open(z, "s <- \"\u0000\"\nkeep_q <- 1\nkeep_q\n")
    eq(pos(c.request("textDocument/definition", c.at(z, 2, 1))), (1, 0), "text after a NUL")
    c.change(z, "t <- 2\n\u0000\nt\n")
    eq(pos(c.request("textDocument/definition", c.at(z, 2, 0))), (0, 0), "after a change too")
    # huge numbers: no crash
    c.request("textDocument/rangeFormatting", {"textDocument": {"uri": uri(z)}, "options": {}, "range": {
        "start": {"line": 1e300, "character": 0}, "end": {"line": -1e300, "character": 1e300}}}, timeout=30)
    c.request("completionItem/resolve", {"label": "x", "data": {"uri": uri(f), "def": 1e300}})
    c.request("textDocument/codeAction", {"textDocument": {"uri": uri(f)}, "range": {"start": {"line": 0, "character": 0},
        "end": {"line": 0, "character": 0}}, "context": {"diagnostics": [{"source": "lintr", "code": "x",
        "range": {"start": {"line": 1e300, "character": 0}, "end": {"line": 0, "character": 0}}}]}})
    c.request("textDocument/hover", c.at(f, 0, 0))


@test
def test_lens_description_value(c):
    f = os.path.join(TMP, "test-lens.R")
    c.open(f, 'test_that("adds \\"q\\" \\u00e9\\x41", {\n  expect_true(TRUE)\n})\nit(\'it\\\'s\', {})\n')
    lenses = c.request("textDocument/codeLens", {"textDocument": {"uri": uri(f)}})
    eq([l["command"]["arguments"][1] for l in lenses], ['adds "q" éA', "it's"], "the strings' values")


def main():
    names = sys.argv[1:]
    failed = 0
    run_dir = os.path.join(TMP, "run")
    for t in TESTS:
        if names and t.__name__ not in names:
            continue
        env = {"RLS_ID": "test-" + t.__name__, "XDG_RUNTIME_DIR": run_dir, "XDG_CACHE_HOME": os.path.join(TMP, "cache")}
        c = client(t.__name__, env=env)
        c.env = dict(os.environ, **env)
        start = time.time()
        try:
            t(c)
            print(f"ok   {t.__name__} ({time.time() - start:.1f}s)")
        except Exception:
            failed += 1
            print(f"FAIL {t.__name__}")
            traceback.print_exc()
        finally:
            c.close()
    shutil.rmtree(TMP, ignore_errors=True)
    print("all passed" if not failed else f"{failed} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
