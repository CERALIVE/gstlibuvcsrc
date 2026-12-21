/* Opt-in hardened control-socket tests for the libuvch264src element (Task 16).
 *
 * Same self-contained shape as test_device_select.c / test_ptz.c: the element
 * translation units, the libuvc mock, and the driver are linked into ONE
 * executable with the element type registered statically, so start()/stop() run
 * the REAL socket bind/unbind against the filesystem (the mock only stands in for
 * libuvc, not for socket(2)). Each gst-check test is its own ctest entry, and
 * each creates a private 0700 $XDG_RUNTIME_DIR so the cases never collide under
 * `ctest -j`.
 *
 * Covered:
 *   test_socket_default_off  control-socket defaults FALSE: start() binds no
 *                            socket, the path property stays NULL, the runtime
 *                            dir gains no socket file.
 *   test_socket_hardened     two enabled instances: each binds a per-instance
 *                            path under $XDG_RUNTIME_DIR, mode 0600, the two
 *                            paths differ, and both are unlinked on stop().
 *   the "ownership" cases    a silent client delays neither stop() nor the next
 *                            client; nobody else's pathname is ever removed.
 *
 * Results are captured while the pipeline is live and only asserted after
 * teardown: with CK_FORK=no a failing fail_unless longjmps out and would
 * otherwise leave the control thread keeping the process alive until the ctest
 * timeout (see test_device_select.c).
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <semaphore.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <glib/gstdio.h>
#include <gst/check/gstcheck.h>

#include "gstlibuvch264src.h"
#include "mock_libuvc.h"

static void
setup (void)
{
  /* A client that disconnects before reading its reply would otherwise drop a
   * SIGPIPE on the element's response write() and kill the whole test process;
   * ignore it so a half-closed client surfaces as a benign write() error. */
  signal (SIGPIPE, SIG_IGN);

  const gchar *core_plugin = g_getenv ("GST_COREELEMENTS_PLUGIN");
  if (core_plugin != NULL && *core_plugin != '\0') {
    GError *lerr = NULL;
    GstPlugin *p = gst_plugin_load_file (core_plugin, &lerr);
    fail_unless (p != NULL, "could not load core-elements plugin '%s': %s",
        core_plugin, lerr ? lerr->message : "(unknown)");
    gst_object_unref (p);
  }

  static gboolean registered = FALSE;
  if (!registered) {
    fail_unless (gst_element_register (NULL, "libuvch264src", GST_RANK_NONE,
            GST_TYPE_LIBUVC_H264_SRC), "failed to register libuvch264src");
    registered = TRUE;
  }

  mock_uvc_reset ();
}

/* A private runtime dir per test so the cases stay isolated; g_dir_make_tmp
 * creates it 0700, exactly the protection $XDG_RUNTIME_DIR carries in prod. */
static gchar *
make_runtime_dir (void)
{
  GError *err = NULL;
  gchar *dir = g_dir_make_tmp ("uvc-sock-XXXXXX", &err);
  fail_unless (dir != NULL, "could not create runtime dir: %s",
      err ? err->message : "(unknown)");
  g_setenv ("XDG_RUNTIME_DIR", dir, TRUE);
  return dir;
}

static int
count_sockets_in_dir (const gchar * dir)
{
  GDir *d = g_dir_open (dir, 0, NULL);
  if (d == NULL)
    return -1;

  int n = 0;
  const gchar *name;
  while ((name = g_dir_read_name (d)) != NULL) {
    gchar *full = g_build_filename (dir, name, NULL);
    GStatBuf st;
    if (g_lstat (full, &st) == 0 && S_ISSOCK (st.st_mode))
      n++;
    g_free (full);
  }
  g_dir_close (d);
  return n;
}

static GstElement *
build_pipeline (const gchar * name, GstElement ** src_out)
{
  GstElement *pipeline = gst_pipeline_new (name);
  GstElement *src = gst_element_factory_make ("libuvch264src", NULL);
  GstElement *sink = gst_element_factory_make ("fakesink", NULL);

  fail_unless (pipeline != NULL && src != NULL && sink != NULL,
      "failed to create test elements");
  g_object_set (sink, "sync", FALSE, NULL);
  g_object_set (src, "index", "0", NULL);

  gst_bin_add_many (GST_BIN (pipeline), src, sink, NULL);
  fail_unless (gst_element_link (src, sink), "failed to link src ! sink");

  *src_out = src;
  return pipeline;
}

/* Reads are bounded so a server that never answers cannot hang the run. Returns
 * -1 when nobody is listening on path. */
static int
connect_to (const gchar * path)
{
  int fd = socket (AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;

  struct timeval bound = {.tv_sec = 10 };
  setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &bound, sizeof (bound));

  struct sockaddr_un addr;
  memset (&addr, 0, sizeof (addr));
  addr.sun_family = AF_UNIX;
  g_strlcpy (addr.sun_path, path, sizeof (addr.sun_path));

  if (connect (fd, (struct sockaddr *) &addr, sizeof (addr)) < 0) {
    close (fd);
    return -1;
  }
  return fd;
}

/* Connect to the element's bound control socket, write cmd_len raw bytes of cmd
 * (so a test can send oversized/unterminated payloads verbatim), then drain the
 * reply to EOF and hand it back NUL-terminated. Returns NULL only if the connect
 * itself fails. The control thread waits for input and then reads once, so a
 * single read on its side returns whatever we wrote here; we read the reply with
 * MSG-safe writes so a torn-down server never SIGPIPEs us. */
static gchar *
socket_send_command (const gchar * path, const char *cmd, size_t cmd_len)
{
  int fd = connect_to (path);
  if (fd < 0)
    return NULL;

  size_t off = 0;
  while (off < cmd_len) {
    ssize_t n = send (fd, cmd + off, cmd_len - off, MSG_NOSIGNAL);
    if (n <= 0)
      break;
    off += (size_t) n;
  }

  GString *reply = g_string_new (NULL);
  char rbuf[512];
  ssize_t n;
  while ((n = read (fd, rbuf, sizeof (rbuf))) > 0)
    g_string_append_len (reply, rbuf, n);

  close (fd);
  return g_string_free (reply, FALSE);
}

GST_START_TEST (test_socket_default_off)
{
  gchar *runtime = make_runtime_dir ();
  mock_uvc_set_device_count (1);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline ("off", &src);

  GstStateChangeReturn sret =
      gst_element_set_state (pipeline, GST_STATE_PAUSED);

  gboolean enabled = TRUE;
  gchar *path = NULL;
  g_object_get (src, "control-socket", &enabled, "control-socket-path", &path,
      NULL);
  int sock_files = count_sockets_in_dir (runtime);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);

  fail_unless (sret != GST_STATE_CHANGE_FAILURE, "start() should have succeeded");
  fail_unless (!enabled, "control-socket must default to FALSE");
  fail_unless (path == NULL,
      "control-socket-path must be NULL when disabled, got '%s'",
      path ? path : "(null)");
  fail_unless (sock_files == 0,
      "no socket must be bound when disabled, found %d in %s", sock_files,
      runtime);

  g_free (path);
  g_rmdir (runtime);
  g_free (runtime);
}

GST_END_TEST;

GST_START_TEST (test_socket_hardened)
{
  gchar *runtime = make_runtime_dir ();
  mock_uvc_set_device_count (1);

  GstElement *srcA = NULL, *srcB = NULL;
  GstElement *pipeA = build_pipeline ("a", &srcA);
  GstElement *pipeB = build_pipeline ("b", &srcB);
  g_object_set (srcA, "control-socket", TRUE, NULL);
  g_object_set (srcB, "control-socket", TRUE, NULL);

  GstStateChangeReturn sretA =
      gst_element_set_state (pipeA, GST_STATE_PAUSED);
  GstStateChangeReturn sretB =
      gst_element_set_state (pipeB, GST_STATE_PAUSED);

  gchar *pathA = NULL, *pathB = NULL;
  g_object_get (srcA, "control-socket-path", &pathA, NULL);
  g_object_get (srcB, "control-socket-path", &pathB, NULL);

  GStatBuf stA, stB;
  int rA = (pathA != NULL) ? g_lstat (pathA, &stA) : -1;
  int rB = (pathB != NULL) ? g_lstat (pathB, &stB) : -1;
  gboolean issockA = (rA == 0) && S_ISSOCK (stA.st_mode);
  gboolean issockB = (rB == 0) && S_ISSOCK (stB.st_mode);
  unsigned int modeA = (rA == 0) ? (stA.st_mode & 0777) : 0;
  unsigned int modeB = (rB == 0) ? (stB.st_mode & 0777) : 0;
  gboolean underA = (pathA != NULL) && g_str_has_prefix (pathA, runtime);
  gboolean underB = (pathB != NULL) && g_str_has_prefix (pathB, runtime);
  gboolean distinct =
      (pathA != NULL) && (pathB != NULL) && (g_strcmp0 (pathA, pathB) != 0);

  gst_element_set_state (pipeA, GST_STATE_NULL);
  gst_element_set_state (pipeB, GST_STATE_NULL);

  GStatBuf gone;
  gboolean goneA = (pathA != NULL) && (g_lstat (pathA, &gone) != 0);
  gboolean goneB = (pathB != NULL) && (g_lstat (pathB, &gone) != 0);

  gst_object_unref (pipeA);
  gst_object_unref (pipeB);

  fail_unless (sretA != GST_STATE_CHANGE_FAILURE
      && sretB != GST_STATE_CHANGE_FAILURE,
      "start() should succeed for both instances");
  fail_unless (pathA != NULL && pathB != NULL,
      "each enabled instance must resolve a path (A='%s' B='%s')",
      pathA ? pathA : "(null)", pathB ? pathB : "(null)");
  fail_unless (underA && underB,
      "socket paths must live under $XDG_RUNTIME_DIR (%s): A='%s' B='%s'",
      runtime, pathA, pathB);
  fail_unless (issockA && issockB, "bound paths must be sockets");
  fail_unless (modeA == 0600 && modeB == 0600,
      "sockets must be mode 0600 (A=%o B=%o)", modeA, modeB);
  fail_unless (distinct,
      "two instances must not collide on one path: '%s'", pathA);
  fail_unless (goneA && goneB, "sockets must be unlinked on stop()");

  g_free (pathA);
  g_free (pathB);
  g_rmdir (runtime);
  g_free (runtime);
}

GST_END_TEST;

/* (b) Well-formed commands parse correctly under explicit framing. A line-
 * oriented client terminates each command with LF or CRLF; the parser must
 * strip the terminator before dispatch (the old parser left it inside the
 * strcmp(), so "GET_CAPABILITIES\n" fell through to "Unknown command"). A bare
 * command with no terminator (single-shot write) must still parse. Captured live
 * and asserted only after teardown, matching the other cases. */
GST_START_TEST (test_socket_command_framing)
{
  gchar *runtime = make_runtime_dir ();
  mock_uvc_set_device_count (1);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline ("framing", &src);
  g_object_set (src, "control-socket", TRUE, NULL);

  GstStateChangeReturn sret =
      gst_element_set_state (pipeline, GST_STATE_PAUSED);

  gchar *path = NULL;
  g_object_get (src, "control-socket-path", &path, NULL);

  gboolean live = (sret != GST_STATE_CHANGE_FAILURE) && (path != NULL);
  gchar *caps = live
      ? socket_send_command (path, "GET_CAPABILITIES\n", 17) : NULL;
  gchar *pos_crlf = live
      ? socket_send_command (path, "GET_POSITION\r\n", 14) : NULL;
  gchar *pos_bare = live
      ? socket_send_command (path, "GET_POSITION", 12) : NULL;

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);

  fail_unless (sret != GST_STATE_CHANGE_FAILURE, "start() should have succeeded");
  fail_unless (path != NULL, "enabled instance must resolve a path");
  fail_unless (caps != NULL && g_str_equal (caps,
          "CAPABILITIES: pan=[-180000,180000] tilt=[-90000,90000] zoom=[0,100]"),
      "LF-terminated GET_CAPABILITIES must parse, got '%s'",
      caps ? caps : "(null)");
  fail_unless (pos_crlf != NULL && g_str_equal (pos_crlf, "OK pan=0 tilt=0 zoom=0"),
      "CRLF-terminated GET_POSITION must parse, got '%s'",
      pos_crlf ? pos_crlf : "(null)");
  fail_unless (pos_bare != NULL && g_str_equal (pos_bare, "OK pan=0 tilt=0 zoom=0"),
      "unterminated GET_POSITION must still parse, got '%s'",
      pos_bare ? pos_bare : "(null)");

  g_free (caps);
  g_free (pos_crlf);
  g_free (pos_bare);
  g_free (path);
  g_rmdir (runtime);
  g_free (runtime);
}

GST_END_TEST;

/* (a) Oversized / garbage input is rejected cleanly: no crash, no wrong command
 * executed. An oversized blob whose PREFIX is a valid sscanf command ("PAN_TILT
 * 10 20 ...") would make the old parser latch the two ints and drive the device;
 * the framed parser must reject it (buffer fills with no terminator) and never
 * touch the device. Pure garbage with a terminator must frame to "Unknown
 * command". A normal command after the bad ones proves the thread survived. */
GST_START_TEST (test_socket_command_oversized)
{
  gchar *runtime = make_runtime_dir ();
  mock_uvc_set_device_count (1);
  /* Wide ranges so the injected 10/20 are unambiguously in-range: were the
   * oversized PAN_TILT dispatched (old parser), the device WOULD latch them. */
  mock_uvc_set_ptz_range (-648000, 648000, -648000, 648000, 0, 65535);

  GstElement *src = NULL;
  GstElement *pipeline = build_pipeline ("oversized", &src);
  g_object_set (src, "control-socket", TRUE, NULL);

  GstStateChangeReturn sret =
      gst_element_set_state (pipeline, GST_STATE_PAUSED);

  gchar *path = NULL;
  g_object_get (src, "control-socket-path", &path, NULL);
  gboolean live = (sret != GST_STATE_CHANGE_FAILURE) && (path != NULL);

  /* 600 bytes >> the element's 256 B read buffer, no terminator anywhere. */
  const gsize big_len = 600;
  char *big = g_malloc (big_len);
  memset (big, 'X', big_len);
  memcpy (big, "PAN_TILT 10 20 ", 15);
  gchar *big_resp = live ? socket_send_command (path, big, big_len) : NULL;

  gchar *garbage_resp = live
      ? socket_send_command (path, "\x01\x02\x03 not-a-command\n", 19) : NULL;

  gchar *ok_resp = live
      ? socket_send_command (path, "GET_POSITION\n", 13) : NULL;

  /* Did the oversized PAN_TILT reach the device? It must not have. */
  int32_t last_pan = 0, last_tilt = 0;
  mock_uvc_get_last_pantilt (&last_pan, &last_tilt);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);

  fail_unless (sret != GST_STATE_CHANGE_FAILURE, "start() should have succeeded");
  fail_unless (path != NULL, "enabled instance must resolve a path");
  fail_unless (big_resp != NULL && !g_str_has_prefix (big_resp, "OK pan="),
      "oversized PAN_TILT must NOT be dispatched, got '%s'",
      big_resp ? big_resp : "(null)");
  fail_unless (big_resp != NULL && g_str_equal (big_resp, "ERROR: command too long"),
      "oversized command must be rejected with an ERROR, got '%s'",
      big_resp ? big_resp : "(null)");
  fail_unless (last_pan != 10 && last_tilt != 20,
      "oversized PAN_TILT must not drive the device (pan=%d tilt=%d)",
      (int) last_pan, (int) last_tilt);
  fail_unless (garbage_resp != NULL && g_str_equal (garbage_resp, "ERROR: Unknown command"),
      "framed garbage must be rejected cleanly, got '%s'",
      garbage_resp ? garbage_resp : "(null)");
  fail_unless (ok_resp != NULL && g_str_equal (ok_resp, "OK pan=0 tilt=0 zoom=0"),
      "control thread must survive bad input and still serve, got '%s'",
      ok_resp ? ok_resp : "(null)");

  g_free (big);
  g_free (big_resp);
  g_free (garbage_resp);
  g_free (ok_resp);
  g_free (path);
  g_rmdir (runtime);
  g_free (runtime);
}

GST_END_TEST;

/* Stop wakes poll on either the listener or client and joins the control
 * thread before unbind closes the descriptors. */
GST_START_TEST (test_socket_close_during_select)
{
  gchar *runtime = make_runtime_dir ();
  mock_uvc_set_device_count (1);

  gboolean all_started = TRUE;
  gboolean all_gone = TRUE;

  for (int i = 0; i < 6; i++) {
    GstElement *src = NULL;
    GstElement *pipeline = build_pipeline ("race", &src);
    g_object_set (src, "control-socket", TRUE, NULL);

    GstStateChangeReturn sret =
        gst_element_set_state (pipeline, GST_STATE_PAUSED);
    if (sret == GST_STATE_CHANGE_FAILURE)
      all_started = FALSE;

    gchar *path = NULL;
    g_object_get (src, "control-socket-path", &path, NULL);

    /* Race a short command with Stop. The client stays open until after join. */
    int cfd = -1;
    if (path != NULL) {
      cfd = socket (AF_UNIX, SOCK_STREAM, 0);
      if (cfd >= 0) {
        struct sockaddr_un addr;
        memset (&addr, 0, sizeof (addr));
        addr.sun_family = AF_UNIX;
        g_strlcpy (addr.sun_path, path, sizeof (addr.sun_path));
        if (connect (cfd, (struct sockaddr *) &addr, sizeof (addr)) == 0)
          send (cfd, "GET_PO", 6, MSG_NOSIGNAL);
      }
    }

    gst_element_set_state (pipeline, GST_STATE_NULL);

    if (cfd >= 0)
      close (cfd);

    GStatBuf st;
    if (path != NULL && g_lstat (path, &st) == 0)
      all_gone = FALSE;

    gst_object_unref (pipeline);
    g_free (path);
  }

  fail_unless (all_started, "every enabled instance must start");
  fail_unless (all_gone, "every socket must be unlinked after stop()");

  g_rmdir (runtime);
  g_free (runtime);
}

GST_END_TEST;

/* --- Ownership cases ------------------------------------------------------ *
 * The wraps (see add_socket_variant) exist in this executable only. Semaphores,
 * not GLib locks, so the TSan variant sees the ordering. */
static sem_t accepted, frames, finished;
static gint exhausted, backed_off, listener_flags, client_flags, client_timeout;
static gboolean watch_accept;
/* The linked cache code also calls lstat. Only the socket under test may
 * consume a fault or advance the start/stop handshake. */
static const gchar *watched_path;
static __thread int listener = -1;
static __thread int accepted_fd = -1;
static gboolean check_owner, checked_open;
static sem_t checking, edited;
static gboolean edit_path;
static __thread const gchar *change_dir_after_bind;
static __thread const gchar *bind_path;
static __thread gboolean changed_dir;
static gboolean wait_for (sem_t * sem);
static gboolean no_timeouts;    /* only the stop channel may end a wait */
static const char *fault;       /* the next such call fails, once */
static gint path_warnings;
static gchar *runtime_dir;
static GstElement *bin, *camera;        /* socket on, stopped by teardown */
#define IN_RUNTIME_DIR(name) g_build_filename (runtime_dir, name, NULL)

/* Somebody else's pathname, as it looked when they took it. */
typedef struct
{
  const char *kind;
  gchar *path;
  int fd;
  struct stat st;
} Owner;

/* Inject resource errors without exhausting descriptors in the test process.
 * The build wraps accept; interpose accept4 here in the test executable. */
static int
accept_client (int fd, struct sockaddr *addr, socklen_t * len, int flags)
{
  if (watch_accept && exhausted > 0) {
    errno = exhausted-- == 2 ? EMFILE : ENFILE;
    return -1;
  }
  int client = syscall (SYS_accept4, fd, addr, len, flags);
  if (client >= 0) {
    if (watch_accept) {
      listener_flags = fcntl (fd, F_GETFD);
      client_flags = fcntl (client, F_GETFD);
      accepted_fd = client;
    }
    sem_post (&accepted);
  }
  return client;
}

int
__wrap_accept (int fd, struct sockaddr *addr, socklen_t * len)
{
  return accept_client (fd, addr, len, 0);
}

int
accept4 (int fd, struct sockaddr *addr, socklen_t * len, int flags)
{
  return accept_client (fd, addr, len, flags);
}

/* Change cwd after the kernel has bound the node but before the element can
 * identify it. Both the binding and subsequent path operations are real. */
int
bind (int fd, const struct sockaddr *addr, socklen_t len)
{
  int result = syscall (SYS_bind, fd, addr, len);
  if (result != 0 || !bind_path || len != sizeof (struct sockaddr_un)
      || addr->sa_family != AF_UNIX)
    return result;
  const struct sockaddr_un *un = (const struct sockaddr_un *) addr;
  gboolean matches = strncmp (un->sun_path, bind_path, sizeof (un->sun_path)) == 0;
  if (change_dir_after_bind) {
    /* Also exercise a regression that passes the unresolved name to bind. */
    if (!matches && strncmp (un->sun_path, "ptz", sizeof (un->sun_path)) != 0)
      return result;
    changed_dir = chdir (change_dir_after_bind) == 0;
    change_dir_after_bind = NULL;
  } else if (matches) {
    listener = fd;
  }
  return result;
}

int __real_poll (struct pollfd *, nfds_t, int);
int
__wrap_poll (struct pollfd *fds, nfds_t n, int timeout)
{
  if (watch_accept && n == 2 && fds[1].fd < 0 && timeout > 0 && timeout <= 1000)
    backed_off++;
  if (watch_accept && n == 2 && fds[1].fd >= 0 && fds[1].fd == accepted_fd
      && client_timeout == 0)
    client_timeout = timeout;
  return __real_poll (fds, n, no_timeouts ? -1 : timeout);
}

int __real_chmod (const char *, mode_t);
int
__wrap_chmod (const char *path, mode_t mode)
{
  if (g_strcmp0 (path, watched_path) != 0 || g_strcmp0 (fault, "chmod") != 0)
    return __real_chmod (path, mode);
  fault = NULL;
  errno = EIO;
  return -1;
}

int __real_lstat (const char *, struct stat *);
int
__wrap_lstat (const char *path, struct stat *st)
{
  if (g_strcmp0 (path, watched_path) != 0)
    return __real_lstat (path, st);
  if (g_strcmp0 (fault, "lstat") == 0) {
    fault = NULL;
    errno = EIO;
    return -1;
  }
  if (check_owner)
    checked_open = fcntl (listener, F_GETFD) >= 0;
  if (edit_path) {
    sem_post (&checking);
    if (!wait_for (&edited))
      return -1;
  }
  return __real_lstat (path, st);
}

int __real_listen (int, int);
int
__wrap_listen (int fd, int backlog)
{
  if (fd == listener && g_strcmp0 (fault, "listen") == 0) {
    fault = NULL;
    errno = EIO;
    return -1;
  }
  return __real_listen (fd, backlog);
}

/* "live" and "prelisten" hold a socket open; "stale" is a crash leftover. */
static Owner
take_path (const char *kind, gchar * path)
{
  Owner o = {.kind = kind,.path = path,.fd = -1 };
  if (g_str_equal (kind, "file")) {
    fail_unless (g_file_set_contents (path, "keep", 4, NULL));
  } else if (g_str_equal (kind, "symlink")) {
    fail_unless (symlink ("missing", path) == 0);
  } else {
    struct sockaddr_un addr = {.sun_family = AF_UNIX };
    g_strlcpy (addr.sun_path, path, sizeof (addr.sun_path));
    o.fd = socket (AF_UNIX, SOCK_STREAM, 0);
    fail_unless (bind (o.fd, (struct sockaddr *) &addr, sizeof (addr)) == 0);
    if (g_str_equal (kind, "live"))
      listen (o.fd, 4);
    if (g_str_equal (kind, "stale")) {
      close (o.fd);
      o.fd = -1;
    }
  }
  fail_unless (lstat (path, &o.st) == 0);
  return o;
}

/* Same node, untouched, and an open owner can still be reached on it. */
static gboolean
still_owned (Owner * o)
{
  struct stat now;
  if (lstat (o->path, &now) != 0 || now.st_ino != o->st.st_ino
      || now.st_dev != o->st.st_dev || now.st_mode != o->st.st_mode
      || now.st_size != o->st.st_size
      || now.st_mtim.tv_sec != o->st.st_mtim.tv_sec
      || now.st_mtim.tv_nsec != o->st.st_mtim.tv_nsec)
    return FALSE;
  if (o->fd < 0)
    return TRUE;
  listen (o->fd, 4);            /* a "prelisten" owner finishes its setup */
  int client = connect_to (o->path);
  int server = client >= 0 ? accept (o->fd, NULL, NULL) : -1;
  close (client);
  close (server);
  return server >= 0;
}

static gboolean
release_path (Owner * o)
{
  gboolean kept = still_owned (o);
  if (o->fd >= 0)
    close (o->fd);
  g_unlink (o->path);
  g_free (o->path);
  return kept;
}

static gboolean
wait_for (sem_t * sem)
{
  struct timespec until;
  clock_gettime (CLOCK_REALTIME, &until);
  until.tv_sec += 10;
  while (sem_timedwait (sem, &until) != 0)
    if (errno != EINTR)
      return FALSE;
  return TRUE;
}

static GstPadProbeReturn
count_frame (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  sem_post (&frames);
  return GST_PAD_PROBE_OK;
}

/* Three more pictures leave the element. */
static gboolean
plays (void)
{
  sem_init (&frames, 0, 0);
  return gst_element_set_state (bin, GST_STATE_PLAYING)
      != GST_STATE_CHANGE_FAILURE
      && wait_for (&frames) && wait_for (&frames) && wait_for (&frames);
}

static gboolean
answers (const gchar * path)
{
  g_autofree gchar *reply =
      path ? socket_send_command (path, "GET_POSITION", 12) : NULL;
  return reply != NULL && g_str_equal (reply, "OK pan=0 tilt=0 zoom=0");
}

static gchar *
socket_path (GstElement * src)
{
  gchar *path = NULL;
  g_object_get (src, "control-socket-path", &path, NULL);
  return path;
}

static gpointer
pause_element (gpointer pipeline)
{
  return GINT_TO_POINTER (gst_element_set_state (pipeline, GST_STATE_PAUSED)
      != GST_STATE_CHANGE_FAILURE);
}

static gpointer
stop_element (gpointer pipeline)
{
  gst_element_set_state (pipeline, GST_STATE_NULL);
  sem_post (&finished);
  return NULL;
}

static void
setup_ownership (void)
{
  setup ();
  runtime_dir = make_runtime_dir ();
  sem_init (&accepted, 0, 0);
  sem_init (&finished, 0, 0);
  bin = build_pipeline ("ownership", &camera);
  g_object_set (camera, "control-socket", TRUE, NULL);
  GstPad *pad = gst_element_get_static_pad (camera, "src");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER, count_frame, NULL, NULL);
  gst_object_unref (pad);
}

/* Every case must leave the directory empty: nothing of ours stays behind. */
static void
teardown_ownership (void)
{
  no_timeouts = FALSE;
  gst_element_set_state (bin, GST_STATE_NULL);
  gst_object_unref (bin);
  fail_unless (g_rmdir (runtime_dir) == 0, "a control socket was left behind");
  g_free (runtime_dir);
}

static gint
descriptor_count (void)
{
  GDir *dir = g_dir_open ("/proc/self/fd", 0, NULL);
  fail_unless (dir != NULL);
  gint count = 0;
  while (g_dir_read_name (dir))
    count++;
  g_dir_close (dir);
  return count;
}

/* Stop must end both waits itself: idle in the listener (even rounds), or held
 * by an accepted client that sends nothing (odd). No wait can time out here. */
GST_START_TEST (test_socket_stop_silent_client)
{
  gboolean reached = TRUE, joined = TRUE, hung_up = TRUE;
  gint before = descriptor_count ();
  no_timeouts = TRUE;
  for (int round = 0; round < 4; round++) {
    pause_element (bin);
    g_autofree gchar *path = socket_path (camera);
    int client = round % 2 ? connect_to (path) : -1;
    reached = reached && (!(round % 2) || (client >= 0 && wait_for (&accepted)));
    GThread *stop = g_thread_new ("stop", stop_element, bin);
    joined = wait_for (&finished) && joined;
    char byte;
    hung_up = hung_up
        && (client < 0 || recv (client, &byte, 1, MSG_DONTWAIT) == 0);
    close (client);
    g_thread_join (stop);
  }
  g_print ("stop: reached=%d joined=%d hung_up=%d\n", reached, joined, hung_up);
  fail_unless (reached && joined && hung_up, "a silent client delayed stop()");
  fail_unless (descriptor_count () == before, "restart leaked descriptors");
}

GST_END_TEST;

GST_START_TEST (test_socket_silent_client_bound)
{
  exhausted = 2;
  watch_accept = TRUE;
  pause_element (bin);
  g_autofree gchar *path = socket_path (camera);
  int silent = connect_to (path);
  gboolean reached = wait_for (&accepted);
  gint64 start = g_get_monotonic_time ();
  gboolean served = answers (path);
  gint64 elapsed = g_get_monotonic_time () - start;
  close (silent);
  gst_element_set_state (bin, GST_STATE_NULL);
  watch_accept = FALSE;
  g_print ("bound: reached=%d served=%d\n", reached, served);
  fail_unless (reached && served, "the next client was not served");
  g_print ("backoffs=%d listener=%d client=%d timeout=%d elapsed=%" G_GINT64_FORMAT "\n",
      backed_off, listener_flags, client_flags, client_timeout, elapsed);
  fail_unless (backed_off == 2 && exhausted == 0, "busy retry on descriptor exhaustion");
  fail_unless (listener_flags == FD_CLOEXEC && client_flags == FD_CLOEXEC);
  fail_unless (client_timeout > 0 && client_timeout <= 1000
      && elapsed < 2 * G_TIME_SPAN_SECOND, "silent client exceeded one-second policy");
}

GST_END_TEST;

/* The number in this instance's automatic name. */
static guint
automatic_number (void)
{
  pause_element (bin);
  g_autofree gchar *path = socket_path (camera);
  gst_element_set_state (bin, GST_STATE_NULL);
  return (guint) g_ascii_strtoull (strrchr (path, '-') + 1, NULL, 10);
}

static gchar *
automatic_path (guint number)
{
  return g_strdup_printf ("%s/libuvch264src-%d-%u.sock", runtime_dir,
      (int) getpid (), number);
}

/* Two starts on two threads with a crash leftover and a live owner in the way.
 * The first instance keeps its name across a restart while the name is free. */
GST_START_TEST (test_socket_auto_names)
{
  guint number = automatic_number ();
  gboolean reused = automatic_number () == number;
  Owner stale = take_path ("stale", automatic_path (number));
  Owner live = take_path ("live", automatic_path (number + 1));
  GstElement *src = NULL;
  GstElement *other = build_pipeline ("other", &src);
  g_object_set (src, "control-socket", TRUE, NULL);
  GThread *second = g_thread_new ("second", pause_element, other);
  gboolean started = GPOINTER_TO_INT (pause_element (bin));
  started = GPOINTER_TO_INT (g_thread_join (second)) && started;

  g_autofree gchar *a = socket_path (camera), *b = socket_path (src);
  gboolean served = g_strcmp0 (a, b) != 0 && answers (a) && answers (b);
  stop_element (other);
  gst_object_unref (other);
  served = served && answers (a);
  gst_element_set_state (bin, GST_STATE_NULL);
  gboolean kept_stale = release_path (&stale), kept_live = release_path (&live);
  g_print ("auto: started=%d served=%d stale=%d live=%d reused=%d\n", started,
      served, kept_stale, kept_live, reused);
  fail_unless (started && served && reused, "both starts must be served");
  fail_unless (kept_stale && kept_live, "an automatic name was taken over");
}

GST_END_TEST;

/* Fifteen occupied names leave the sixteenth candidate; sixteen leave none. */
GST_START_TEST (test_socket_auto_exhausted)
{
  for (guint blocked = 15; blocked <= 16; blocked++) {
    guint number = automatic_number ();
    Owner owner[16];
    for (guint i = 0; i < blocked; i++)
      owner[i] = take_path ("file", automatic_path (number + i));
    gboolean video = plays (), kept = TRUE;
    g_autofree gchar *path = socket_path (camera);
    g_autofree gchar *last = automatic_path (number + 15);
    gst_element_set_state (bin, GST_STATE_NULL);
    for (guint i = 0; i < blocked; i++)
      kept = release_path (&owner[i]) && kept;
    g_print ("exhausted: blocked=%u path=%s video=%d kept=%d\n", blocked,
        path ? path : "(null)", video, kept);
    fail_unless (video && kept, "an occupied name was taken over");
    fail_unless (g_strcmp0 (path, blocked == 15 ? last : NULL) == 0);
  }
}

GST_END_TEST;

static void
count_warning (GstDebugCategory * cat, GstDebugLevel level, const gchar * file,
    const gchar * function, gint line, GObject * object,
    GstDebugMessage * message, gpointer path)
{
  if (level == GST_LEVEL_WARNING
      && strstr (gst_debug_message_get (message), path) != NULL)
    g_atomic_int_inc (&path_warnings);
}

GST_START_TEST (test_socket_occupied)
{
  Owner owner = take_path (g_getenv ("SOCKET_CASE"), IN_RUNTIME_DIR ("ptz"));
  int sockets = count_sockets_in_dir (runtime_dir);
  gst_debug_set_active (TRUE);
  gst_debug_set_threshold_for_name ("libuvch264src", GST_LEVEL_WARNING);
  gst_debug_add_log_function (count_warning, owner.path, NULL);
  g_object_set (camera, "control-socket-path", owner.path, NULL);

  gboolean video = plays (), kept = still_owned (&owner);
  g_autofree gchar *requested = socket_path (camera);
  gboolean unchanged = g_strcmp0 (requested, owner.path) == 0;
  gboolean redirected = count_sockets_in_dir (runtime_dir) != sockets;
  gint pan = 0;
  g_object_set (camera, "pan", 3600, NULL);
  g_object_get (camera, "pan", &pan, NULL);
  gst_element_set_state (bin, GST_STATE_NULL);
  gst_debug_remove_log_function (count_warning);
  kept = release_path (&owner) && kept;
  g_print ("occupied %s: video=%d pan=%d kept=%d redirected=%d warnings=%d\n",
      owner.kind, video, pan, kept, redirected, path_warnings);
  fail_unless (kept && !redirected, "an explicit path was taken over or moved");
  fail_unless (unchanged, "a failed bind changed the configured path");
  fail_unless (path_warnings == 1, "one warning must name the path");
  fail_unless (video && pan == 3600, "video and native controls must run on");
}

GST_END_TEST;

/* Somebody else holds the name when stop() runs: "replaced" while serving, or
 * after the named call failed behind bind(). That failure removes the node at
 * once, except after lstat, when nothing proves whose it is. */
GST_START_TEST (test_socket_release)
{
  const char *scenario = g_getenv ("SOCKET_CASE");
  listener = -1;
  gboolean replaced = g_str_equal (scenario, "replaced");
  gboolean unknown = g_str_equal (scenario, "lstat");
  gchar *path = IN_RUNTIME_DIR ("ptz");
  g_object_set (camera, "control-socket-path", path, NULL);
  bind_path = watched_path = path;
  fault = replaced ? NULL : scenario;
  gboolean video = plays (), served = answers (path), reached = fault == NULL;
  bind_path = NULL;             /* take_path must not replace the original fd */
  fault = NULL;
  gboolean left = count_sockets_in_dir (runtime_dir) == 1;
  Owner next = {.kind = "stale",.path = path,.fd = -1 };
  if (unknown) {
    fail_unless (lstat (path, &next.st) == 0);
  } else {
    g_unlink (path);
    next = take_path (replaced ? "live" : "file", path);
  }
  check_owner = replaced;
  gst_element_set_state (bin, GST_STATE_NULL);
  check_owner = FALSE;
  watched_path = NULL;
  gboolean kept = release_path (&next);
  fail_unless (!replaced || checked_open, "ownership checked after listener close");
  g_print ("release %s: reached=%d video=%d served=%d left=%d kept=%d\n",
      scenario, reached, video, served, left, kept);
  fail_unless (reached && video && served == replaced, "only PTZ may stay off");
  fail_unless (left == (replaced || unknown), "wrong node left behind");
  fail_unless (kept, "stop() removed a path this element no longer held");
}

GST_END_TEST;

static gboolean
check_bind_directory (gboolean relative)
{
  g_autofree gchar *a = IN_RUNTIME_DIR ("A"), *b = IN_RUNTIME_DIR ("B");
  g_autofree gchar *ours = g_build_filename (a, "ptz", NULL);
  g_autofree gchar *other = g_build_filename (b, "ptz", NULL);
  int saved = open (".", O_DIRECTORY | O_CLOEXEC);
  fail_unless (saved >= 0 && g_mkdir (a, 0700) == 0 && g_mkdir (b, 0700) == 0);
  GstElement *peer;
  GstElement *second = build_pipeline ("peer", &peer);
  g_object_set (peer, "control-socket", TRUE, "control-socket-path", other, NULL);
  g_object_set (camera, "control-socket", TRUE, "control-socket-path",
      relative ? "ptz" : ours, NULL);
  gboolean ready = pause_element (second) && chmod (other, 0700) == 0
      && chdir (a) == 0;
  g_autofree gchar *cwd = getcwd (NULL, 0);
  g_autofree gchar *physical = cwd ? g_build_filename (cwd, "ptz", NULL) : NULL;
  bind_path = relative ? physical : ours;
  changed_dir = FALSE;
  change_dir_after_bind = b;
  gboolean started = ready && pause_element (bin);
  change_dir_after_bind = NULL;
  bind_path = NULL;
  g_autofree gchar *published = socket_path (camera);
  /* getcwd resolves symlinks in TMPDIR only for the relative request. */
  g_autofree gchar *expected = relative ? realpath (ours, NULL) : g_strdup (ours);
  struct stat st;
  gboolean both = started && changed_dir && answers (ours) && answers (other);
  gboolean private = stat (ours, &st) == 0 && (st.st_mode & 0777) == 0600;
  gboolean untouched = stat (other, &st) == 0 && (st.st_mode & 0777) == 0700;
  gst_element_set_state (bin, GST_STATE_NULL);
  gboolean kept = answers (other);
  gboolean removed = lstat (ours, &st) < 0 && errno == ENOENT;
  gst_element_set_state (second, GST_STATE_NULL);
  gst_object_unref (second);
  fail_unless (fchdir (saved) == 0);
  close (saved);
  g_print ("%s: both=%d private=%d untouched=%d B reachable after A stop=%d "
      "A removed=%d published=%s\n", relative ? "relative" : "absolute",
      both, private, untouched, kept, removed, published ? published : "-");
  if (!removed)
    g_unlink (ours);
  gboolean clean = g_rmdir (a) == 0 && g_rmdir (b) == 0;
  return both && private && untouched && kept && removed && clean
      && expected != NULL && g_strcmp0 (published, expected) == 0;
}

/* The properties describe the next start. Neither a disabled socket nor an edit
 * while running gives this element a claim on the configured path. */
GST_START_TEST (test_socket_configuration)
{
  gboolean absolute = check_bind_directory (FALSE);
  gboolean relative = check_bind_directory (TRUE);
  fail_unless (absolute && relative, "cwd redirected socket ownership");
  g_autofree gchar *bound = IN_RUNTIME_DIR ("bound");
  Owner off = take_path ("file", IN_RUNTIME_DIR ("off"));
  Owner edit = take_path ("file", IN_RUNTIME_DIR ("edit"));
  const char *name = "control-socket-path";
  g_object_set (camera, "control-socket", FALSE, name, off.path, NULL);
  pause_element (bin);
  gst_element_set_state (bin, GST_STATE_NULL);
  g_object_set (camera, "control-socket", TRUE, name, bound, NULL);
  sem_init (&checking, 0, 0);
  sem_init (&edited, 0, 0);
  watched_path = bound;
  edit_path = TRUE;
  GThread *start = g_thread_new ("start", pause_element, bin);
  gboolean reached = wait_for (&checking);
  g_object_set (camera, name, off.path, NULL);
  sem_post (&edited);
  g_thread_join (start);
  g_object_set (camera, "control-socket", FALSE, name, edit.path, NULL);
  g_autofree gchar *running = socket_path (camera);
  gboolean served = answers (bound);
  GThread *stop = g_thread_new ("stop", stop_element, bin);
  reached = wait_for (&checking) && reached;
  g_autofree gchar *stopping = socket_path (camera);
  g_object_set (camera, name, off.path, NULL);
  sem_post (&edited);
  g_thread_join (stop);
  edit_path = FALSE;
  watched_path = NULL;
  g_autofree gchar *stopped = socket_path (camera);
  gboolean reads = g_strcmp0 (running, bound) == 0
      && g_strcmp0 (stopping, edit.path) == 0
      && g_strcmp0 (stopped, off.path) == 0;
  gboolean removed = g_unlink (bound) != 0;
  gboolean kept_off = release_path (&off), kept_edit = release_path (&edit);
  g_print ("configuration: off=%d edit=%d removed=%d served=%d reads=%d\n",
      kept_off, kept_edit, removed, served, reads);
  fail_unless (kept_off, "a disabled socket removed the configured path");
  fail_unless (kept_edit && removed, "stop() must remove the path it bound");
  fail_unless (reached && served && reads, "the bound path must outlive an edit");
}

GST_END_TEST;

/* Unset, empty, relative: there is no safe automatic location. */
GST_START_TEST (test_socket_runtime_dir)
{
  g_unsetenv ("XDG_RUNTIME_DIR");
  for (int i = 0; i < 3; i++) {
    gboolean video = plays ();
    g_autofree gchar *path = socket_path (camera);
    gst_element_set_state (bin, GST_STATE_NULL);
    g_print ("runtime %d: path=%s video=%d\n", i, path ? path : "-", video);
    fail_unless (path == NULL && video, "bound outside a runtime directory");
    g_setenv ("XDG_RUNTIME_DIR", i ? "." : "", TRUE);
  }
}

GST_END_TEST;

static Suite *
socket_suite (void)
{
  Suite *s = suite_create ("libuvch264src-socket");
  TCase *tc = tcase_create ("socket");

  tcase_set_timeout (tc, 60);
  tcase_add_checked_fixture (tc, setup, NULL);
  suite_add_tcase (s, tc);

  tcase_add_test (tc, test_socket_default_off);
  tcase_add_test (tc, test_socket_hardened);
  tcase_add_test (tc, test_socket_command_framing);
  tcase_add_test (tc, test_socket_command_oversized);
  tcase_add_test (tc, test_socket_close_during_select);

  tc = tcase_create ("ownership");
  tcase_set_timeout (tc, 60);
  tcase_add_checked_fixture (tc, setup_ownership, teardown_ownership);
  suite_add_tcase (s, tc);
  tcase_add_test (tc, test_socket_stop_silent_client);
  tcase_add_test (tc, test_socket_silent_client_bound);
  tcase_add_test (tc, test_socket_auto_names);
  tcase_add_test (tc, test_socket_auto_exhausted);
  tcase_add_test (tc, test_socket_occupied);
  tcase_add_test (tc, test_socket_release);
  tcase_add_test (tc, test_socket_configuration);
  tcase_add_test (tc, test_socket_runtime_dir);

  return s;
}

GST_CHECK_MAIN (socket);
