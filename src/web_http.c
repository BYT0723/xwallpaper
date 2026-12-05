#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <pthread.h>

#include <gio/gio.h>
#include <glib.h>

#include "web_http.h"
#include "xw_err.h"

struct XWWebHttp {
  char *root;
  GSocketService *svc; /* owned by the server thread while running */
  GMainLoop *loop;     /* owned by the server thread while running */
  GThread *thread;
  pthread_mutex_t lock;
  pthread_cond_t cond;
  int ready;
  int preferred; /* bind wish from the main thread, 0 = ephemeral */
  char fail[256];
  volatile gint port;
  volatile gint active; /* in-flight connection workers */
  char *aliases[XW_HTTP_ALIAS_MAX];
  int n_alias;
  char *dirs[XW_HTTP_DIR_MAX];
  int n_dir;
};

const char *xw_web_http_mime(const char *path) {
  static const struct {
    const char *ext, *mime;
  } kTab[] = {
    {"html", "text/html; charset=utf-8"},
    {"htm", "text/html; charset=utf-8"},
    {"css", "text/css"},
    {"js", "text/javascript"},
    {"mjs", "text/javascript"},
    {"json", "application/json"},
    {"wasm", "application/wasm"},
    {"mp4", "video/mp4"},
    {"webm", "video/webm"},
    {"ogv", "video/ogg"},
    {"mp3", "audio/mpeg"},
    {"ogg", "audio/ogg"},
    {"wav", "audio/wav"},
    {"flac", "audio/flac"},
    {"png", "image/png"},
    {"jpg", "image/jpeg"},
    {"jpeg", "image/jpeg"},
    {"gif", "image/gif"},
    {"webp", "image/webp"},
    {"svg", "image/svg+xml"},
    {"ico", "image/x-icon"},
    {"woff", "font/woff"},
    {"woff2", "font/woff2"},
    {"ttf", "font/ttf"},
    {"otf", "font/otf"},
    {"txt", "text/plain; charset=utf-8"},
    {"xml", "application/xml"},
    {"map", "application/json"},
  };
  const char *dot;
  size_t i;
  if (!path)
    return "application/octet-stream";
  dot = strrchr(path, '/');
  dot = strrchr(dot ? dot : path, '.');
  if (!dot || !dot[1])
    return "application/octet-stream";
  for (i = 0; i < sizeof(kTab) / sizeof(kTab[0]); i++)
    if (strcasecmp(dot + 1, kTab[i].ext) == 0)
      return kTab[i].mime;
  return "application/octet-stream";
}

int xw_web_http_resolve(const char *root, const char *target, char *out,
                        size_t n) {
  char *path = NULL, *dec = NULL;
  size_t need;
  int rc = -1;
  if (!root || !root[0] || !target || target[0] != '/' || !out || n == 0)
    return -1;
  path = g_strdup(target);
  if (!path)
    return -1;
  {
    char *q = strchr(path, '?');
    if (q)
      *q = '\0';
    q = strchr(path, '#');
    if (q)
      *q = '\0';
  }
  dec = g_uri_unescape_string(path, NULL);
  g_free(path);
  if (!dec || dec[0] != '/')
    goto out;
  {
    const char *p = dec;
    while (*p) {
      const char *slash;
      size_t len;
      while (*p == '/')
        p++;
      if (!*p)
        break;
      slash = strchr(p, '/');
      len = slash ? (size_t)(slash - p) : strlen(p);
      if (len == 2 && p[0] == '.' && p[1] == '.') {
        rc = -2;
        goto out;
      }
      if (!slash)
        break;
      p = slash + 1;
    }
  }
  need = strlen(root) + strlen(dec) + 16;
  if (need > n)
    goto out;
  if (strcmp(dec, "/") == 0)
    snprintf(out, n, "%s/index.html", root);
  else
    snprintf(out, n, "%s%s", root, dec);
  rc = 0;
out:
  g_free(dec);
  return rc;
}

int xw_web_http_parse_range(const char *hdr, long long size, long long *a,
                            long long *b) {
  long long lo = 0, hi = -1;
  const char *p;
  char *end, *e2;
  if (!hdr || !a || !b || size <= 0)
    return -1;
  if (strncmp(hdr, "bytes=", 6) != 0)
    return -1;
  p = hdr + 6;
  if (strchr(p, ','))
    return -1;
  if (*p == '-') {
    lo = (long long)strtoll(p + 1, &end, 10);
    if (end == p + 1 || *end || lo <= 0)
      return -1;
    if (lo > size)
      lo = size;
    *a = size - lo;
    *b = size - 1;
    return 0;
  }
  lo = (long long)strtoll(p, &end, 10);
  if (end == p || lo < 0)
    return -1;
  if (*end == '\0')
    hi = size - 1;
  else if (*end == '-') {
    if (*(end + 1) == '\0')
      hi = size - 1;
    else {
      hi = (long long)strtoll(end + 1, &e2, 10);
      if (e2 == end + 1 || *e2)
        return -1;
    }
  } else {
    return -1;
  }
  if (lo >= size || hi < lo)
    return -1;
  if (hi >= size)
    hi = size - 1;
  *a = lo;
  *b = hi;
  return 0;
}

static gboolean http_write(GOutputStream *os, const void *buf, size_t n) {
  gsize wrote = 0;
  if (n == 0)
    return TRUE;
  return g_output_stream_write_all(os, buf, n, &wrote, NULL, NULL);
}

/* Open the already-canonicalized path once and verify, through the fd, that
 * this is still the file we checked. A local writer could otherwise swap a
 * component for a symlink between realpath() and open() (or between stat()
 * and fopen() in the old code) and make the server read outside the mount.
 * Returns the fd, -1 when missing/not-a-regular-file, -2 when the check
 * failed (symlink or the opened path no longer matches). */
static int http_open_checked(const char *path, struct stat *st) {
  char proc[64], got[8192];
  ssize_t n;
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return errno == ELOOP ? -2 : -1;
  if (fstat(fd, st) != 0 || !S_ISREG(st->st_mode)) {
    close(fd);
    return -1;
  }
  snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
  n = readlink(proc, got, sizeof(got) - 1);
  if (n <= 0 || (size_t)n >= sizeof(got) - 1) {
    close(fd);
    return -1;
  }
  got[n] = '\0';
  if (strcmp(got, path) != 0) {
    close(fd);
    return -2;
  }
  return fd;
}

static void http_send_fd(GOutputStream *os, int head_only, int fd,
                         const char *name, long long size, long long lo,
                         long long hi, int partial, int keep_alive) {
  char hdr[512];
  long long len = hi - lo + 1;
  int n;
  if (partial)
    n = snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 206 Partial Content\r\n"
                 "Content-Type: %s\r\n"
                 "Content-Length: %lld\r\n"
                 "Content-Range: bytes %lld-%lld/%lld\r\n"
                 "Accept-Ranges: bytes\r\n"
                 "Connection: %s\r\n\r\n",
                 xw_web_http_mime(name), len, lo, hi, size,
                 keep_alive ? "keep-alive" : "close");
  else
    n = snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: %s\r\n"
                 "Content-Length: %lld\r\n"
                 "Accept-Ranges: bytes\r\n"
                 "Connection: %s\r\n\r\n",
                 xw_web_http_mime(name), len,
                 keep_alive ? "keep-alive" : "close");
  if (!http_write(os, hdr, (size_t)n))
    return;
  if (!head_only && lseek(fd, (off_t)lo, SEEK_SET) != (off_t)-1) {
    char buf[65536];
    while (len > 0) {
      size_t want =
          len > (long long)sizeof(buf) ? sizeof(buf) : (size_t)len;
      ssize_t nr = read(fd, buf, want);
      if (nr <= 0)
        break;
      /* The client went away (seek-abort, navigation): stop at once
       * instead of pushing the rest of the file into a dead socket. */
      if (!http_write(os, buf, (size_t)nr))
        break;
      len -= (long long)nr;
    }
  }
}

static void http_send_status(GOutputStream *os, int code, const char *phrase,
                             const char *extra, int keep_alive) {
  char hdr[512];
  int n = snprintf(hdr, sizeof(hdr),
                   "HTTP/1.1 %d %s\r\n"
                   "Content-Length: 0\r\n"
                   "%s"
                   "Connection: %s\r\n\r\n",
                   code, phrase, extra ? extra : "",
                   keep_alive ? "keep-alive" : "close");
  http_write(os, hdr, (size_t)n);
}

int xw_web_http_alias(XWWebHttp *h, const char *abs_path) {
  struct stat st;
  char *canon;
  int i, id = -1;
  if (!h || !abs_path || abs_path[0] != '/')
    return -1;
  canon = realpath(abs_path, NULL);
  if (!canon)
    return -1;
  if (stat(canon, &st) != 0 || !S_ISREG(st.st_mode)) {
    free(canon);
    return -1;
  }
  pthread_mutex_lock(&h->lock);
  for (i = 0; i < h->n_alias; i++) {
    if (strcmp(h->aliases[i], canon) == 0) {
      id = i;
      break;
    }
  }
  if (id < 0 && h->n_alias < XW_HTTP_ALIAS_MAX) {
    id = h->n_alias;
    h->aliases[id] = canon;
    h->n_alias++;
    canon = NULL;
  }
  pthread_mutex_unlock(&h->lock);
  free(canon);
  return id;
}

/* Alias route: /_xw/file/<id> maps to a registered absolute path.
 * The path is copied to the caller's buffer under the lock; entries
 * themselves are immutable and freed only at stop (after all workers
 * drained). */
static int http_alias_lookup(XWWebHttp *h, const char *target,
                             char *out, size_t n) {
  static const char *kPre = "/_xw/file/";
  const char *p;
  char *end;
  long id;
  const char *path = NULL;
  if (!h || !target || !out || n == 0)
    return -1;
  if (strncmp(target, kPre, strlen(kPre)) != 0)
    return -1;
  p = target + strlen(kPre);
  if (*p < '0' || *p > '9')
    return -1;
  id = strtol(p, &end, 10);
  if (*end != '\0' && *end != '?' && *end != '#')
    return -1;
  pthread_mutex_lock(&h->lock);
  if (id >= 0 && id < h->n_alias)
    path = h->aliases[id];
  if (path && snprintf(out, n, "%s", path) >= (int)n)
    path = NULL;
  pthread_mutex_unlock(&h->lock);
  return path ? 0 : -1;
}

int xw_web_http_mount_dir(XWWebHttp *h, const char *abs_dir) {
  struct stat st;
  char *canon;
  int i, id = -1;
  if (!h || !abs_dir || abs_dir[0] != '/')
    return -1;
  canon = realpath(abs_dir, NULL);
  if (!canon)
    return -1;
  if (stat(canon, &st) != 0 || !S_ISDIR(st.st_mode)) {
    free(canon);
    return -1;
  }
  pthread_mutex_lock(&h->lock);
  for (i = 0; i < h->n_dir; i++) {
    if (strcmp(h->dirs[i], canon) == 0) {
      id = i;
      break;
    }
  }
  if (id < 0 && h->n_dir < XW_HTTP_DIR_MAX) {
    h->dirs[h->n_dir] = canon;
    id = h->n_dir++;
    canon = NULL;
  }
  pthread_mutex_unlock(&h->lock);
  free(canon);
  return id;
}

/* Directory route: /_xw/dir/<id>/<rel> -> canonical path inside that root.
 * The candidate (including any ".." or symlinks) is canonicalized and then
 * prefix-checked, so nothing outside the mounted root can be served.
 * Returns 0 on success, -2 when the target escapes the root, -1 otherwise. */
static int http_dir_lookup(XWWebHttp *h, const char *target, char *out,
                           size_t n) {
  static const char *kPre = "/_xw/dir/";
  const char *p;
  const char *rel;
  char *end, *dec = NULL, *cand = NULL, *rp = NULL, *root = NULL;
  long id;
  int rc = -1;
  if (!h || !target || !out || n == 0)
    return -1;
  if (strncmp(target, kPre, strlen(kPre)) != 0)
    return -1;
  p = target + strlen(kPre);
  if (*p < '0' || *p > '9')
    return -1;
  id = strtol(p, &end, 10);
  if (*end != '/')
    return -1;
  rel = end + 1;
  if (!*rel)
    return -1;
  {
    char *tmp = g_strdup(rel);
    char *q;
    if (!tmp)
      return -1;
    q = strpbrk(tmp, "?#");
    if (q)
      *q = '\0';
    dec = g_uri_unescape_string(tmp, NULL);
    g_free(tmp);
  }
  /* Signed char check: a decoded NUL or an absolute path never escapes. */
  if (!dec || !dec[0] || dec[0] == '/')
    goto out;
  pthread_mutex_lock(&h->lock);
  if (id >= 0 && id < h->n_dir)
    root = g_strdup(h->dirs[id]);
  pthread_mutex_unlock(&h->lock);
  if (!root)
    goto out;
  cand = g_build_filename(root, dec, NULL);
  if (!cand)
    goto out;
  rp = realpath(cand, NULL);
  if (!rp) {
    rc = -1;
    goto out;
  }
  {
    size_t rl = strlen(root);
    if (strncmp(rp, root, rl) != 0 ||
        (rp[rl] != '/' && rp[rl] != '\0')) {
      rc = -2;
      goto out;
    }
    if (rp[rl] == '\0') /* the root itself is not a file */
      goto out;
  }
  if (snprintf(out, n, "%s", rp) >= (int)n)
    goto out;
  rc = 0;
out:
  g_free(root);
  g_free(cand);
  free(rp);
  g_free(dec);
  return rc;
}

/* Connection worker: blocking I/O runs here so an idle peer (TCP
 * preconnect, half-open socket) can never stall the server thread, let
 * alone the daemon's GTK main loop. */
typedef struct {
  XWWebHttp *h;
  GSocketConnection *conn;
} XWConnTask;

static void http_serve(XWWebHttp *h, GSocketConnection *conn) {
  const char *root = h ? h->root : NULL;
  GInputStream *is = g_io_stream_get_input_stream(G_IO_STREAM(conn));
  GOutputStream *os = g_io_stream_get_output_stream(G_IO_STREAM(conn));
  char req[65536];
  gsize total = 0;
  if (!root)
    return;
  g_socket_set_timeout(g_socket_connection_get_socket(conn), 10);
  for (;;) {
    char *eoh, *line_end, *method, *target, *sp, *ver;
    char full[8192];
    char abuf[4096];
    const char *serve = full;
    struct stat st;
    int head_only = 0;
    int keep_alive = 0, is_11 = 0;
    int eoh_len = 0;
    for (;;) {
      gssize nr;
      if (total > 0 && (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")))
        break;
      if (total >= sizeof(req) - 1) {
        http_send_status(os, 400, "Bad Request", NULL, 0);
        goto done;
      }
      nr = g_input_stream_read(is, req + total,
                                      sizeof(req) - 1 - total, NULL, NULL);
      if (nr <= 0)
        goto done;
      total += (gsize)nr;
      req[total] = '\0';
    }
    eoh = strstr(req, "\r\n\r\n");
    if (eoh)
      eoh_len = 4;
    else if ((eoh = strstr(req, "\n\n")))
      eoh_len = 2;
    else {
      http_send_status(os, 400, "Bad Request", NULL, 0);
      goto done;
    }
    line_end = strstr(req, "\r\n");
    if (!line_end)
      line_end = strchr(req, '\n');
    *line_end = '\0';
    method = req;
    target = strchr(method, ' ');
    if (!target) {
      http_send_status(os, 400, "Bad Request", NULL, 0);
      goto done;
    }
    *target++ = '\0';
    sp = strchr(target, ' ');
    ver = NULL;
    if (sp) {
      *sp = '\0';
      ver = sp + 1;
      while (*ver == ' ' || *ver == '\t')
        ver++;
    }
    is_11 = ver && strncmp(ver, "HTTP/1.1", 8) == 0;
    if (strcasecmp(method, "GET") == 0)
      head_only = 0;
    else if (strcasecmp(method, "HEAD") == 0)
      head_only = 1;
    else {
      http_send_status(os, 405, "Method Not Allowed",
                       "Allow: GET, HEAD\r\n", 0);
      goto done;
    }
    {
      long long size, a = 0, b = 0;
      int partial = 0;
      char *val = NULL;
      int conn_close = 0, conn_keep = 0;
      char *l = line_end + 1;
      while (l < eoh) {
        char *nl = strchr(l, '\n');
        char *name = l;
        char *end;
        if (!nl || nl > eoh + 1)
          break;
        end = nl;
        while (end > name && (end[-1] == '\r' || end[-1] == ' ' ||
                              end[-1] == '\t'))
          end--;
        while (*name == ' ' || *name == '\t')
          name++;
        if (strncasecmp(name, "Range:", 6) == 0) {
          val = name + 6;
          while (*val == ' ' || *val == '\t')
            val++;
          *end = '\0';
        } else if (strncasecmp(name, "Connection:", 11) == 0) {
          char *v = name + 11;
          while (*v == ' ' || *v == '\t')
            v++;
          *end = '\0';
          if (strcasecmp(v, "close") == 0)
            conn_close = 1;
          else if (strcasecmp(v, "keep-alive") == 0)
            conn_keep = 1;
        }
        l = nl + 1;
      }
      keep_alive = conn_close ? 0 : (conn_keep ? 1 : is_11);
      if (http_alias_lookup(h, target, abuf, sizeof(abuf)) == 0) {
        serve = abuf;
      } else {
        int drc = http_dir_lookup(h, target, abuf, sizeof(abuf));
        int is_dir_route = strncmp(target, "/_xw/dir/", 9) == 0;
        if (drc == 0) {
          serve = abuf;
        } else if (drc == -2 || is_dir_route) {
          /* -2: canonical path escaped the mounted root. A malformed or
           * unknown /_xw/dir/ target is a 404, never a root-relative hit. */
          http_send_status(os, drc == -2 ? 403 : 404,
                           drc == -2 ? "Forbidden" : "Not Found", NULL,
                           keep_alive);
          if (!keep_alive)
            goto done;
          goto next;
        } else {
          int rc = xw_web_http_resolve(root, target, full, sizeof(full));
          if (rc == -2) {
            http_send_status(os, 403, "Forbidden", NULL, keep_alive);
            if (!keep_alive)
              goto done;
            goto next;
          }
          if (rc != 0) {
            http_send_status(os, 400, "Bad Request", NULL, keep_alive);
            if (!keep_alive)
              goto done;
            goto next;
          }
          {
            char *rp = realpath(full, NULL);
            size_t rl = strlen(root);
            int inside;
            if (!rp) {
              http_send_status(os, 404, "Not Found", NULL, keep_alive);
              if (!keep_alive)
                goto done;
              goto next;
            }
            inside = strncmp(rp, root, rl) == 0 &&
                     (rp[rl] == '/' || rp[rl] == '\0');
            if (!inside) {
              free(rp);
              http_send_status(os, 403, "Forbidden", NULL, keep_alive);
              if (!keep_alive)
                goto done;
              goto next;
            }
            /* Keep the canonical path: http_open_checked() compares the
             * opened fd back against it. */
            if (snprintf(full, sizeof(full), "%s", rp) >= (int)sizeof(full)) {
              free(rp);
              http_send_status(os, 404, "Not Found", NULL, keep_alive);
              if (!keep_alive)
                goto done;
              goto next;
            }
            free(rp);
          }
        }
      }
      {
        int sfd = http_open_checked(serve, &st);
        if (sfd < 0) {
          http_send_status(os, sfd == -2 ? 403 : 404,
                           sfd == -2 ? "Forbidden" : "Not Found", NULL,
                           keep_alive);
          if (!keep_alive)
            goto done;
          goto next;
        }
        size = (long long)st.st_size;
        if (val && xw_web_http_parse_range(val, size, &a, &b) == 0)
          partial = 1;
        else {
          a = 0;
          b = size - 1;
        }
        if (size == 0)
          http_send_fd(os, head_only, sfd, serve, 0, 0, -1, 0, keep_alive);
        else
          http_send_fd(os, head_only, sfd, serve, size, a, b, partial,
                       keep_alive);
        close(sfd);
      }
      if (!keep_alive)
        goto done;
    }
next:
    {
      gsize used = (gsize)(eoh - req) + (gsize)eoh_len;
      if (used < total)
        memmove(req, req + used, total - used);
      total = total > used ? total - used : 0;
      req[total] = '\0';
    }
  }
done:
  g_socket_close(g_socket_connection_get_socket(conn), NULL);
}

static gpointer http_worker(gpointer ud) {
  XWConnTask *t = (XWConnTask *)ud;
  http_serve(t->h, t->conn);
  g_object_unref(t->conn);
  g_atomic_int_dec_and_test(&t->h->active);
  free(t);
  return NULL;
}

/* Runs in the server thread: never blocks, just hands the connection to a
 * worker. GSocketService serializes nothing for us; one idle peer must not
 * starve the page's other subresources. */
static gboolean http_incoming(GSocketService *svc, GSocketConnection *conn,
                              GObject *src, gpointer ud) {
  XWWebHttp *h = (XWWebHttp *)ud;
  XWConnTask *t;
  GThread *th;
  (void)svc;
  (void)src;
  /* Incoming runs on the server thread only, so check+inc is serialized;
   * workers only decrement. Excess peers are closed without a worker. */
  if (g_atomic_int_get(&h->active) >= XW_HTTP_MAX_CONN) {
    g_socket_close(g_socket_connection_get_socket(conn), NULL);
    return TRUE;
  }
  t = malloc(sizeof(*t));
  if (!t)
    return TRUE;
  t->h = h;
  t->conn = g_object_ref(conn);
  g_atomic_int_inc(&h->active);
  th = g_thread_new("xw-http-conn", http_worker, t);
  if (th)
    g_thread_unref(th);
  else {
    g_object_unref(t->conn);
    g_atomic_int_dec_and_test(&h->active);
    free(t);
  }
  return TRUE;
}

/* The saved port is what keeps the page's origin (and WebKit storage)
 * stable across restarts. When it cannot be bound, fall back inside a
 * deterministic range below the kernel's ephemeral ports instead of letting
 * the kernel choose one: an outbound connection can hold an ephemeral-range
 * port at startup, and a random replacement silently moves the origin. */
#define XW_HTTP_FALLBACK_PROBES 128

static void http_stable_port_range(int *lo, int *hi) {
  FILE *f;
  int first = 32768;
  *lo = 20000;
  *hi = 29999;
  f = fopen("/proc/sys/net/ipv4/ip_local_port_range", "r");
  if (f) {
    int last = 0;
    if (fscanf(f, "%d %d", &first, &last) != 2 || first <= 1024)
      first = 32768;
    fclose(f);
  }
  *hi = first - 1;
  *lo = *hi - 9999;
  if (*lo < 1024)
    *lo = 1024;
  if (*hi < *lo) {
    *lo = 20000;
    *hi = 29999;
  }
}

static guint32 http_port_hash(const char *s) {
  guint32 h = 2166136261u;
  while (s && *s) {
    h ^= (guint8)*s++;
    h *= 16777619u;
  }
  return h;
}

/* Bind the preferred port when it is usable, then probe a deterministic
 * range seeded by the wallpaper root, and bind an ephemeral port only as a
 * last resort. Returns 0 on success, -1 when nothing could be bound. */
static int http_bind_loopback(GSocket *sock, GInetAddress *loop,
                              const char *root, int want, GError **err) {
  int lo, hi, span, base, probe;
  int has_want = (want > 0 && want <= 65535) ? 1 : 0;
  http_stable_port_range(&lo, &hi);
  span = hi - lo + 1;
  base = lo + (int)(http_port_hash(root) % (guint32)span);
  for (probe = -has_want; probe < XW_HTTP_FALLBACK_PROBES; probe++) {
    int port = probe < 0 ? want : lo + ((base - lo + probe) % span);
    GSocketAddress *addr = g_inet_socket_address_new(loop, (guint16)port);
    gboolean ok = g_socket_bind(sock, addr, TRUE, err);
    g_object_unref(addr);
    if (ok)
      return 0;
    g_clear_error(err);
  }
  {
    GSocketAddress *addr = g_inet_socket_address_new(loop, 0);
    gboolean ok = g_socket_bind(sock, addr, TRUE, err);
    g_object_unref(addr);
    return ok ? 0 : -1;
  }
}

/* The service lives on its own thread with a private main context, so no
 * blocking socket work ever runs on the daemon's GTK main loop. */
static gpointer http_server_thread(gpointer ud) {
  XWWebHttp *h = (XWWebHttp *)ud;
  GMainContext *mctx = g_main_context_new();
  GInetAddress *loop = NULL;
  GError *gerr = NULL;
  g_main_context_push_thread_default(mctx);
  h->svc = g_socket_service_new();
  if (h->svc) {
    GSocket *sock =
        g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
                     G_SOCKET_PROTOCOL_TCP, &gerr);
    if (!sock) {
      pthread_mutex_lock(&h->lock);
      snprintf(h->fail, sizeof(h->fail), "socket new failed: %s",
               gerr ? gerr->message : "?");
      pthread_mutex_unlock(&h->lock);
      g_clear_error(&gerr);
      g_object_unref(h->svc);
      h->svc = NULL;
    } else {
      /* SO_REUSEADDR (via allow_reuse) so a restart rebinds its stable
       * port despite TIME_WAIT leftovers. */
      loop = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
      if (http_bind_loopback(sock, loop, h->root, h->preferred, &gerr) < 0) {
        pthread_mutex_lock(&h->lock);
        snprintf(h->fail, sizeof(h->fail), "bind 127.0.0.1 failed: %s",
                 gerr ? gerr->message : "?");
        pthread_mutex_unlock(&h->lock);
        g_clear_error(&gerr);
        g_object_unref(h->svc);
        h->svc = NULL;
      }
      g_object_unref(loop);
      loop = NULL;
      if (!h->svc) {
        /* already failed above */
      } else if (!g_socket_listen(sock, &gerr)) {
        pthread_mutex_lock(&h->lock);
        snprintf(h->fail, sizeof(h->fail), "listen failed: %s",
                 gerr ? gerr->message : "?");
        pthread_mutex_unlock(&h->lock);
        g_clear_error(&gerr);
        g_object_unref(h->svc);
        h->svc = NULL;
      } else if (!g_socket_listener_add_socket(G_SOCKET_LISTENER(h->svc),
                                               sock, NULL, &gerr)) {
        pthread_mutex_lock(&h->lock);
        snprintf(h->fail, sizeof(h->fail), "add socket failed: %s",
                 gerr ? gerr->message : "?");
        pthread_mutex_unlock(&h->lock);
        g_clear_error(&gerr);
        g_object_unref(h->svc);
        h->svc = NULL;
      } else {
        GSocketAddress *local = g_socket_get_local_address(sock, &gerr);
        if (!local) {
          pthread_mutex_lock(&h->lock);
          snprintf(h->fail, sizeof(h->fail), "local address failed: %s",
                   gerr ? gerr->message : "?");
          pthread_mutex_unlock(&h->lock);
          g_clear_error(&gerr);
          g_object_unref(h->svc);
          h->svc = NULL;
        } else {
          g_atomic_int_set(&h->port,
                           g_inet_socket_address_get_port(
                               G_INET_SOCKET_ADDRESS(local)));
          g_object_unref(local);
        }
      }
      g_object_unref(sock);
    }
  } else {
    pthread_mutex_lock(&h->lock);
    snprintf(h->fail, sizeof(h->fail), "service new failed");
    pthread_mutex_unlock(&h->lock);
  }
  if (h->svc && g_atomic_int_get(&h->port) > 0) {
    g_signal_connect(h->svc, "incoming", G_CALLBACK(http_incoming), h);
    g_socket_service_start(h->svc);
    pthread_mutex_lock(&h->lock);
    h->loop = g_main_loop_new(mctx, FALSE);
    pthread_mutex_unlock(&h->lock);
  }
  pthread_mutex_lock(&h->lock);
  h->ready = 1;
  pthread_cond_broadcast(&h->cond);
  pthread_mutex_unlock(&h->lock);
  if (h->loop)
    g_main_loop_run(h->loop);
  if (h->svc) {
    /* Stop first so failed accepts are not re-armed, then close to fail
     * the one pending async accept, then drain its completion on this
     * context: without a running loop the GTask and its sources would
     * never complete and leak per wallpaper switch. */
    int i;
    g_socket_service_stop(h->svc);
    g_socket_listener_close(G_SOCKET_LISTENER(h->svc));
    for (i = 0; i < 1000 && g_main_context_pending(mctx); i++)
      g_main_context_iteration(mctx, FALSE);
    g_object_unref(h->svc);
    h->svc = NULL;
  }
  pthread_mutex_lock(&h->lock);
  if (h->loop) {
    g_main_loop_unref(h->loop);
    h->loop = NULL;
  }
  pthread_mutex_unlock(&h->lock);
  g_main_context_pop_thread_default(mctx);
  g_main_context_unref(mctx);
  return NULL;
}

XWWebHttp *xw_web_http_start(const char *root, int preferred_port,
                             XWError *err) {
  XWWebHttp *h = NULL;
  char *abs = NULL;
  struct stat st;
  if (!root || !root[0]) {
    XW_ERROR_SET(err, 1, "web http: empty root");
    return NULL;
  }
  abs = realpath(root, NULL);
  if (!abs || stat(abs, &st) != 0 || !S_ISDIR(st.st_mode)) {
    XW_ERROR_SET(err, 1, "web http: bad root '%.100s'", root);
    free(abs);
    return NULL;
  }
  h = calloc(1, sizeof(*h));
  if (!h) {
    XW_ERROR_SET(err, 1, "out of memory");
    free(abs);
    return NULL;
  }
  h->root = abs;
  h->preferred = preferred_port;
  pthread_mutex_init(&h->lock, NULL);
  pthread_cond_init(&h->cond, NULL);
  h->thread = g_thread_new("xw-http", http_server_thread, h);
  if (!h->thread) {
    XW_ERROR_SET(err, 1, "web http: thread spawn failed");
    pthread_cond_destroy(&h->cond);
    pthread_mutex_destroy(&h->lock);
    free(h->root);
    free(h);
    return NULL;
  }
  pthread_mutex_lock(&h->lock);
  while (!h->ready)
    pthread_cond_wait(&h->cond, &h->lock);
  {
    int port = g_atomic_int_get(&h->port);
    char fail[256];
    snprintf(fail, sizeof(fail), "%s", h->fail);
    pthread_mutex_unlock(&h->lock);
    if (!fail[0] && port <= 0)
      snprintf(fail, sizeof(fail), "no port");
    if (fail[0]) {
      XW_ERROR_SET(err, 1, "web http: %.200s", fail);
      g_thread_join(h->thread);
      pthread_cond_destroy(&h->cond);
      pthread_mutex_destroy(&h->lock);
      free(h->root);
      free(h);
      return NULL;
    }
  }
  return h;
}

int xw_web_http_port(const XWWebHttp *h) {
  return h ? g_atomic_int_get(&h->port) : -1;
}

void xw_web_http_stop(XWWebHttp *h) {
  GMainLoop *loop;
  int i;
  if (!h)
    return;
  pthread_mutex_lock(&h->lock);
  loop = h->loop;
  pthread_mutex_unlock(&h->lock);
  if (loop)
    g_main_loop_quit(loop);
  if (h->thread)
    g_thread_join(h->thread);
  for (i = 0; i < 30000 && g_atomic_int_get(&h->active) > 0; i++)
    g_usleep(1000);
  for (i = 0; i < h->n_alias; i++)
    free(h->aliases[i]);
  for (i = 0; i < h->n_dir; i++)
    free(h->dirs[i]);
  pthread_cond_destroy(&h->cond);
  pthread_mutex_destroy(&h->lock);
  free(h->root);
  free(h);
}
