// The worker R: a hidden R process rls starts and owns, for what needs R itself (building package
// indexes, help pages, styler). It reads requests on fd 3 and writes responses on fd 4, framed
// (little-endian int32 lengths); its stdout/stderr go to the log, so nothing it prints can corrupt
// the protocol. One I/O thread does the pipes (poll) and posts responses to the main queue; the
// main thread never blocks on R. A worker that dies is restarted, after a growing delay.
#define _GNU_SOURCE
#include "rls.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef RLS_WORKER_FILE
#error "RLS_WORKER_FILE: the absolute path of R/worker.R"
#endif

// R/worker.R, built in
__asm__(".section .rodata\n"
        ".global rls_worker_source\n"
        "rls_worker_source:\n"
        ".incbin \"" RLS_WORKER_FILE "\"\n"
        ".byte 0\n"
        ".previous\n");
extern const char rls_worker_source[];

typedef struct {
  int id;
  WorkerCb cb;
  void *ud;
  double deadline;
  char method[32];
} Call;

static Call *calls;
static int ncalls, ccalls;
static int next_id = 1;

static pid_t pid = -1;
static int req_fd = -1, resp_fd = -1;
static int wake[2] = {-1, -1};
static double started_at, restart_at = -1, delay_ms = 500;
static bool planned_restart;
// what R is working on: the calls sent, oldest first (R answers in order; a call that timed out
// here is still worked on there), to tell a busy R from a stuck one
typedef struct {
  double sent;
  int timeout_ms;
} Inflight;
static Inflight *inflight;
static int ninflight, cinflight;
static double last_answer;
static int generation; // which worker an I/O thread belongs to

// the outgoing bytes (main thread appends; the I/O thread writes)
static pthread_mutex_t out_mu = PTHREAD_MUTEX_INITIALIZER;
static Str out;

bool worker_alive(void) { return pid > 0; }

static const char *r_command(void) {
  const char *r = json_get_str(g_init_options, "rPath", NULL);
  if (!r) r = getenv("RLS_R");
  return r && *r ? r : "R";
}

typedef struct {
  int fd, wfd, wakefd; // the thread owns these and closes them
  int gen;
} IoArgs;

static bool read_full(int fd, void *buf, size_t n) {
  char *p = buf;
  while (n > 0) {
    ssize_t r = read(fd, p, n);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    p += r;
    n -= (size_t)r;
  }
  return true;
}

// reads one response: id, status, length, payload
static bool read_response(int fd, int gen) {
  int32_t h[3];
  if (!read_full(fd, h, sizeof h)) return false;
  if (h[2] < 0 || h[2] > 256 * 1024 * 1024) return false;
  char *payload = xrealloc(NULL, (size_t)h[2] + 1);
  if (!read_full(fd, payload, (size_t)h[2])) {
    free(payload);
    return false;
  }
  payload[h[2]] = 0;
  Json *m = json_obj();
  json_set(m, "rls", json_str("worker"));
  json_set(m, "gen", json_num(gen));
  json_set(m, "id", json_num(h[0]));
  json_set(m, "status", json_num(h[1]));
  Json *r = json_obj(); // (the payload as a string without copying it twice)
  r->type = J_STR;
  r->s = payload;
  json_set(m, "result", r);
  lsp_post(m);
  return true;
}

static void *io_main(void *arg) {
  IoArgs a = *(IoArgs *)arg;
  free(arg);
  int wfd = a.wfd;
  int wakefd = a.wakefd;
  for (;;) {
    pthread_mutex_lock(&out_mu);
    bool pending = out.len > 0;
    pthread_mutex_unlock(&out_mu);
    struct pollfd p[3] = {{a.fd, POLLIN, 0}, {wakefd, POLLIN, 0}, {wfd, pending ? POLLOUT : 0, 0}};
    if (poll(p, 3, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (p[1].revents & POLLIN) {
      char b[64];
      if (read(wakefd, b, sizeof b) == 0) break; // (closed: this worker is being stopped)
    }
    if (p[2].revents & POLLOUT) {
      pthread_mutex_lock(&out_mu);
      ssize_t w = write(wfd, out.s, out.len);
      if (w > 0) {
        memmove(out.s, out.s + w, out.len - (size_t)w);
        out.len -= (size_t)w;
      }
      pthread_mutex_unlock(&out_mu);
      if (w < 0 && errno != EAGAIN && errno != EINTR) break;
    }
    if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      if (!read_response(a.fd, a.gen)) break;
      if (p[0].revents & (POLLHUP | POLLERR)) { // (R is gone: what it wrote before, then EOF)
        while (read_response(a.fd, a.gen)) {}
        break;
      }
    }
    if (p[2].revents & (POLLERR | POLLHUP)) { // (R closed its end: its last answers first)
      while (read_response(a.fd, a.gen)) {}
      break;
    }
  }
  Json *m = json_obj();
  json_set(m, "rls", json_str("worker_exit"));
  json_set(m, "gen", json_num(a.gen));
  lsp_post(m);
  close(a.fd);
  close(a.wfd);
  close(a.wakefd);
  return NULL;
}

// The worker's temporary files: R puts its tempdir() (/tmp/RtmpXXXXXX) under $TMPDIR, and only
// removes it when it quits normally, which a stopped (SIGTERM, SIGKILL) worker doesn't. So each
// worker gets its own $TMPDIR, $TMPDIR/rls-<rls pid>-XXXXXX, that rls removes once the worker is
// gone; and those of an rls that died without cleaning up are removed by the next one.
static char tmp_dir[PATH_MAX];

static const char *tmp_base(void) {
  const char *t = getenv("TMPDIR");
  return t && t[0] == '/' ? t : "/tmp";
}

static int rm_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
  (void)st, (void)flag, (void)ftw;
  remove(path);
  return 0;
}

static void rm_tree(const char *dir) {
  nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static void sweep_stale_tmp(void) {
  static bool swept;
  if (swept) return;
  swept = true;
  const char *base = tmp_base();
  DIR *d = opendir(base);
  if (!d) return;
  struct dirent *e;
  while ((e = readdir(d))) {
    int owner;
    char rest[16];
    if (sscanf(e->d_name, "rls-%d-%15s", &owner, rest) != 2 || owner <= 0 || strlen(rest) != 6)
      continue;
    if (owner == getpid() || kill(owner, 0) == 0 || errno != ESRCH) continue;
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", base, e->d_name) < (int)sizeof path) rm_tree(path);
  }
  closedir(d);
}

static void tmp_make(void) {
  sweep_stale_tmp();
  if (snprintf(tmp_dir, sizeof tmp_dir, "%s/rls-%d-XXXXXX", tmp_base(), (int)getpid()) >=
          (int)sizeof tmp_dir ||
      !mkdtemp(tmp_dir))
    tmp_dir[0] = 0; // (then R's own default: a leftover on a kill, as before)
}

static void tmp_remove(void) {
  if (!tmp_dir[0]) return;
  rm_tree(tmp_dir);
  tmp_dir[0] = 0;
}

// the environment for the worker: rls's, with TMPDIR set to its own directory (built before
// fork(): after it, in the child of a threaded process, only async-signal-safe calls)
static char **worker_env(void) {
  extern char **environ;
  size_t n = 0;
  while (environ[n]) n++;
  char **env = calloc(n + 2, sizeof *env);
  if (!env) return NULL;
  size_t k = 0;
  for (size_t i = 0; i < n; i++)
    if (!tmp_dir[0] || strncmp(environ[i], "TMPDIR=", 7)) env[k++] = environ[i];
  static char var[PATH_MAX + 8];
  if (tmp_dir[0]) {
    snprintf(var, sizeof var, "TMPDIR=%s", tmp_dir);
    env[k++] = var;
  }
  env[k] = NULL;
  return env;
}

static int log_fd(void) {
  const char *path = getenv("RLS_LOG");
  if (path && *path) {
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) return fd;
  }
  return open("/dev/null", O_WRONLY | O_CLOEXEC);
}

static void on_libpaths(void *ud, bool ok, const char *result) {
  (void)ud;
  if (!ok) {
    rlog("worker: libpaths failed: %s", result ? result : "");
    return;
  }
  index_set_libpaths(result);
  static const char *pre[] = {"base", "stats", "utils", "graphics", "grDevices", "methods", "datasets", NULL};
  for (int i = 0; pre[i]; i++) index_ensure(index_package(pre[i]));
}

static void on_init(void *ud, bool ok, const char *result) {
  (void)ud;
  if (!ok) lsp_log_message(2, "rls: workerInit failed: %s", result ? result : "");
}

void worker_start(void) {
  if (pid > 0) return;
  int req[2] = {-1, -1}, resp[2] = {-1, -1}, script[2] = {-1, -1};
  int lfd = -1;
  pid_t p = -1;
  char **env = NULL;
  if (pipe2(req, O_CLOEXEC) || pipe2(resp, O_CLOEXEC) || pipe2(script, O_CLOEXEC)) {
    rlog("worker: pipe: %s", strerror(errno));
  } else {
    lfd = log_fd();
    tmp_make();
    env = worker_env();
    p = fork();
    if (p < 0) rlog("worker: fork: %s", strerror(errno));
  }
  if (p < 0) { // (try again later, backing off)
    int fds[] = {req[0], req[1], resp[0], resp[1], script[0], script[1], lfd};
    for (size_t i = 0; i < sizeof fds / sizeof *fds; i++)
      if (fds[i] >= 0) close(fds[i]);
    free(env);
    tmp_remove();
    delay_ms = delay_ms * 2 > 30000 ? 30000 : delay_ms * 2;
    restart_at = now_ms() + delay_ms;
    return;
  }
  const char *r = r_command();
  if (p == 0) {
    setpgid(0, 0); // (its own process group: a Ctrl-C in a terminal doesn't reach it)
    dup2(script[0], 0);
    dup2(lfd, 1);
    dup2(lfd, 2);
    dup2(req[0], 3);
    dup2(resp[1], 4);
    for (int fd = 5; fd < 256; fd++) close(fd);
    signal(SIGPIPE, SIG_DFL);
    char *argv[] = {(char *)r, "--no-save", "--no-restore", "--no-init-file", "--no-echo", NULL};
    if (env)
      execvpe(r, argv, env);
    else
      execvp(r, argv);
    _exit(127);
  }
  free(env);
  setpgid(p, p); // (also here: so kill(-pid) works even before the child has run)
  close(lfd);
  close(script[0]);
  close(req[0]);
  close(resp[1]);
  // the script, on its stdin (it then reads requests on fd 3)
  {
    const char *s = rls_worker_source;
    size_t n = strlen(s);
    while (n > 0) {
      ssize_t w = write(script[1], s, n);
      if (w < 0 && errno == EINTR) continue;
      if (w <= 0) break;
      s += w;
      n -= (size_t)w;
    }
    close(script[1]);
  }
  fcntl(req[1], F_SETFL, fcntl(req[1], F_GETFL) | O_NONBLOCK);
  pid = p;
  req_fd = req[1];
  resp_fd = resp[0];
  if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0) wake[0] = wake[1] = -1;
  started_at = now_ms();
  restart_at = -1;
  planned_restart = false;
  ninflight = 0;
  last_answer = now_ms();
  generation++;
  pthread_mutex_lock(&out_mu);
  out.len = 0;
  pthread_mutex_unlock(&out_mu);
  IoArgs *a = malloc(sizeof *a);
  a->fd = resp_fd;
  a->wfd = req_fd;
  a->wakefd = wake[0];
  a->gen = generation;
  pthread_t t;
  pthread_create(&t, NULL, io_main, a);
  pthread_detach(t);
  rlog("worker R started (pid %d)", (int)pid);
  const char *init = json_get_str(g_init_options, "workerInit", NULL);
  if (init && *init) {
    const char *args[] = {init};
    worker_call("init", args, 1, 30000, on_init, NULL);
  }
  worker_call("libpaths", NULL, 0, 30000, on_libpaths, NULL);
}

static void put_i32(Str *b, int32_t v) { str_add(b, (const char *)&v, 4); }

void worker_call(const char *method, const char **args, int nargs, int timeout_ms, WorkerCb cb, void *ud) {
  if (pid <= 0) {
    cb(ud, false, "the worker R isn't running");
    return;
  }
  GROW(calls, ncalls, ccalls);
  Call *c = &calls[ncalls++];
  c->id = next_id++;
  c->cb = cb;
  c->ud = ud;
  c->deadline = now_ms() + timeout_ms;
  snprintf(c->method, sizeof c->method, "%s", method);
  GROW(inflight, ninflight, cinflight);
  inflight[ninflight++] = (Inflight){now_ms(), timeout_ms};
  Str b = {0};
  put_i32(&b, c->id);
  put_i32(&b, nargs + 1);
  put_i32(&b, (int32_t)strlen(method));
  str_cat(&b, method);
  for (int i = 0; i < nargs; i++) {
    put_i32(&b, (int32_t)strlen(args[i]));
    str_cat(&b, args[i]);
  }
  pthread_mutex_lock(&out_mu);
  str_add(&out, b.s, b.len);
  pthread_mutex_unlock(&out_mu);
  free(b.s);
  if (wake[1] >= 0) {
    ssize_t w = write(wake[1], "x", 1);
    (void)w;
  }
}

static void fail_all(const char *why) {
  // (callbacks may add calls: take the list first)
  Call *list = calls;
  int n = ncalls;
  calls = NULL;
  ncalls = ccalls = 0;
  for (int i = 0; i < n; i++) list[i].cb(list[i].ud, false, why);
  free(list);
}

static void reap(void) {
  if (pid <= 0) return;
  int st;
  if (waitpid(pid, &st, WNOHANG) == 0) {
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL); // (in case it has no group yet)
    waitpid(pid, &st, 0);
  }
  kill(-pid, SIGKILL); // (what it started, still running: a system() that outlived it)
  tmp_remove();
  pid = -1;
  req_fd = resp_fd = -1; // (the I/O thread closes them)
  if (wake[1] >= 0) close(wake[1]); // (ends the I/O thread, if it's still in poll())
  wake[0] = wake[1] = -1;
}

void worker_handle(Json *m) {
  const char *kind = json_get_str(m, "rls", "");
  if ((int)json_get_num(m, "gen", 0) != generation) return; // (from a worker that's gone)
  if (!strcmp(kind, "worker_exit")) {
    double ran = now_ms() - started_at;
    reap();
    if (planned_restart) {
      delay_ms = 500;
      restart_at = now_ms();
    } else {
      delay_ms = ran > 60000 ? 500 : delay_ms * 2 > 30000 ? 30000 : delay_ms * 2;
      restart_at = now_ms() + delay_ms;
      rlog("worker R exited after %.0f ms; restarting in %.0f ms", ran, delay_ms);
    }
    fail_all("the worker R exited");
    return;
  }
  int id = (int)json_get_num(m, "id", 0);
  int status = (int)json_get_num(m, "status", 1);
  if (ninflight > 0) memmove(inflight, inflight + 1, sizeof *inflight * (size_t)--ninflight);
  last_answer = now_ms();
  if (status == 2) planned_restart = true; // (ok, and it's about to restart itself)
  for (int i = 0; i < ncalls; i++) {
    if (calls[i].id != id) continue;
    Call c = calls[i];
    memmove(calls + i, calls + i + 1, sizeof *calls * (size_t)(ncalls - i - 1));
    ncalls--;
    c.cb(c.ud, status != 1, json_get_str(m, "result", ""));
    return;
  }
}

void worker_tick(void) {
  double now = now_ms();
  for (int i = 0; i < ncalls;) {
    if (calls[i].deadline > now) {
      i++;
      continue;
    }
    Call c = calls[i];
    memmove(calls + i, calls + i + 1, sizeof *calls * (size_t)(ncalls - i - 1));
    ncalls--;
    rlog("worker: %s timed out", c.method);
    c.cb(c.ud, false, "timeout");
  }
  // stuck (an endless loop, a prompt): R has worked on its current call for much longer than
  // that call allows; killed, it restarts as after a crash
  if (pid > 0 && ninflight > 0) {
    double began = inflight[0].sent > last_answer ? inflight[0].sent : last_answer;
    if (now - began > inflight[0].timeout_ms + 10000) {
      rlog("worker R is stuck (%.0f ms on one call): killing it", now - began);
      kill(-pid, SIGKILL);
      kill(pid, SIGKILL);
      ninflight = 0;
    }
  }
  if (pid <= 0 && restart_at >= 0 && now >= restart_at) worker_start();
}

void worker_stop(void) {
  if (pid > 0) {
    kill(-pid, SIGTERM);
    usleep(50000);
  }
  reap();
  // its calls won't be answered (its I/O thread's messages are from a worker that's gone):
  // failed now, so whoever waits on them (a formatting, the linter, an index) isn't left waiting
  ninflight = 0;
  fail_all("the worker R was stopped");
}
