/* PlayHours: adds play time by having the PS5 record a session with a shifted clock. */
#include <arpa/inet.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <poll.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "sqlite3.h"

/* Embedded by src/assets.S */
extern const unsigned char ICON_PNG[], ICON_PNG_END[];
extern const char PAGE[];

#define PORT 2729
#define PORT_TRIES 30
#define OLD_PORT 7790                 /* earlier PlayHours builds */
#define DATA_DIR "/data/playhours"  /* everything the payload writes lives here */
#define PORTFILE DATA_DIR "/port.txt"
#define TILE_ID "PLHR02729"           /* home screen shortcut */
#define TILE_DIR "/user/app/" TILE_ID
#define TILE_MARK DATA_DIR "/shortcut.json"
/* the same folder as DATA_DIR, by the path the notification service can read */
#define ICON_DIR "/user/data/playhours"
#define ICON_PATH ICON_DIR "/icon.png"
#define DB "/system_data/priv/mms/app.db"
#define NAME "playhours.elf"
#define MARK DATA_DIR "/busy"  /* exists while the clock is shifted */

typedef struct { uint32_t size, user_id, app_opt; uint64_t crash_report; uint32_t flag; } launch_ctx;
typedef struct { char pad[45]; char msg[3075]; } notify_req;
int sceKernelSendNotificationRequest(int, notify_req*, size_t, int);
int sceUserServiceInitialize(void*);
int sceUserServiceGetForegroundUser(uint32_t*);
int sceUserServiceGetUserName(uint32_t, char*, size_t);
int sceSystemServiceLaunchApp(const char*, char**, launch_ctx*);
int sceSystemServiceGetAppIdOfRunningBigApp(void);
int sceSystemServiceKillApp(int, int, int, int);
int sceLncUtilInitialize(void);
int sceLncUtilLaunchApp(const char*, char**, launch_ctx*);
int sceLncUtilKillApp(int, uint32_t, void*);
int sceAppInstUtilInitialize(void);
int sceAppInstUtilAppInstallAll(void*);
int sceAppInstUtilTerminate(void);

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int busy, shifted;
static char status[256] = "Ready";
static struct timespec real0, mono0;
static char job_id[16];
static uint32_t job_user;
static long job_secs, job_hold;
static volatile int stage;
static long job_delay, job_wait;
static int job_close, job_manual, job_self;
static char logbuf[32768];
static size_t loglen;
#define LOGFILE DATA_DIR "/playhours.log"
#define KLOGFILE DATA_DIR "/klog.log"   /* kernel log and PlayHours lines, merged, for each run */
static volatile int capturing;
static volatile int game_shown;  /* the system has removed the splash screen of the game */
static char splash[40];

static void append(const char* path, const char* p, size_t n) {
  int f = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
  if (f >= 0) { if (write(f, p, n) < 0) {} close(f); }
}

/* Stamped with the monotonic clock, which the shift does not move. */
static void logline(const char* fmt, ...) {
  char line[256];
  struct timespec m;
  va_list ap;
  clock_gettime(CLOCK_MONOTONIC, &m);
  int n = snprintf(line, sizeof line, "[%8lld.%03ld] ", (long long)m.tv_sec, m.tv_nsec / 1000000);
  va_start(ap, fmt);
  vsnprintf(line + n, sizeof line - n - 1, fmt, ap);
  va_end(ap);
  strcat(line, "\n");
  size_t len = strlen(line);
  pthread_mutex_lock(&lock);
  if (loglen + len >= sizeof logbuf) {  /* drop the older half */
    memmove(logbuf, logbuf + loglen / 2, loglen - loglen / 2);
    loglen -= loglen / 2;
  }
  memcpy(logbuf + loglen, line, len);
  logbuf[loglen += len] = 0;
  pthread_mutex_unlock(&lock);
  append(LOGFILE, line, len);
  if (capturing) append(KLOGFILE, line, len);
}

/* Copies /dev/klog while a run is going. Only one reader can hold it at a time. */
static void* read_klog(void* arg) {
  char buf[4096], stamp[32];
  int fd = open("/dev/klog", O_RDONLY | O_NONBLOCK), start = 1;
  (void)arg;
  if (fd < 0) { logline("kernel log not captured (error %d); close any klog viewer", errno); return NULL; }
  for (;;) {
    int last = !capturing;
    ssize_t n = read(fd, buf, sizeof buf);
    if (n > 0) {
      struct timespec m;
      clock_gettime(CLOCK_MONOTONIC, &m);
      int sl = snprintf(stamp, sizeof stamp, "[%8lld.%03ld] klog: ", (long long)m.tv_sec, m.tv_nsec / 1000000);
      static char text[512];
      static size_t used;
      for (ssize_t i = 0; i < n; i++) {
        if (buf[i] != '\n') { if (used < sizeof text - 1) text[used++] = buf[i]; continue; }
        text[used] = 0;
        used = 0;
        if (splash[0] && strstr(text, "Unloaded") && strstr(text, splash)) game_shown = 1;
      }
      for (char *p = buf, *end = buf + n; p < end;) {
        char* nl = memchr(p, '\n', end - p);
        size_t part = (nl ? nl + 1 : end) - p;
        if (start) append(KLOGFILE, stamp, sl);
        append(KLOGFILE, p, part);
        start = nl != NULL;
        p += part;
      }
      if (!last) continue;
    }
    if (last) break;
    usleep(100000);
  }
  close(fd);
  return NULL;
}

typedef struct { pid_t pid; char name[24]; } proc;

static int list_procs(proc* out, int max) {
  int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC }, count = 0;
  size_t size = 0;
  if (sysctl(mib, 3, NULL, &size, NULL, 0) || !size) return 0;
  size += size / 8;
  char* buf = malloc(size);
  if (buf && !sysctl(mib, 3, buf, &size, NULL, 0)) {
    for (char* p = buf; p + sizeof(int) <= buf + size && count < max;) {
      struct kinfo_proc* ki = (struct kinfo_proc*)p;
      if (ki->ki_structsize <= 0) break;
      p += ki->ki_structsize;
      out[count].pid = ki->ki_pid;
      snprintf(out[count++].name, sizeof out->name, "%s", ki->ki_comm);
    }
  }
  free(buf);
  return count;
}

/* Logs what is in a but not in b: a crashed or restarted system process shows up here. */
static void log_missing(const char* what, const proc* a, int na, const proc* b, int nb) {
  for (int i = 0, j; i < na; i++) {
    for (j = 0; j < nb && b[j].pid != a[i].pid; j++) {}
    if (j == nb) logline("process %s during run: %s (pid %d)", what, a[i].name, a[i].pid);
  }
}

static void log_clocks(const char* when) {
  static const int ids[] = { 0, 16, 17, 18 };
  long long v[4];
  for (int i = 0; i < 4; i++) {
    struct timespec t = {0};
    v[i] = syscall(SYS_clock_gettime, ids[i], &t) ? -1 : (long long)t.tv_sec;
  }
  logline("clocks %s: system=%lld user=%lld network=%lld secure=%lld", when, v[0], v[1], v[2], v[3]);
}

static void say(const char* s) {
  pthread_mutex_lock(&lock);
  snprintf(status, sizeof status, "%s", s);
  pthread_mutex_unlock(&lock);
  logline("%s", s);
}

static void notify(const char* s) {
  notify_req r;
  memset(&r, 0, sizeof r);
  snprintf(r.msg, sizeof r.msg, "%s", s);
  sceKernelSendNotificationRequest(0, &r, sizeof r, 0);
}

static int write_file(const char* path, const void* data, size_t len) {
  FILE* f = fopen(path, "wb");
  if (!f) return 0;
  int ok = fwrite(data, 1, len, f) == len;
  return fclose(f) == 0 && ok;
}

/* Banner with an icon; falls back to the plain toast. Text must not hold quotes. */
static void banner(const char* body, const char* sub) {
  static const char* const libs[] = { "libSceNotification.sprx", "/system/common/lib/libSceNotification.sprx" };
  static int (*send_json)(int, int, const char*);
  char json[2048], ts[40], plain[512];
  time_t now = time(NULL);
  struct tm tm;
  for (size_t i = 0; !send_json && i < sizeof libs / sizeof *libs; i++) {
    void* h = dlopen(libs[i], RTLD_NOW | RTLD_GLOBAL);
    if (h) send_json = (int (*)(int, int, const char*))dlsym(h, "sceNotificationSend");
  }
  gmtime_r(&now, &tm);
  strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S.000Z", &tm);
  snprintf(json, sizeof json,
    "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\",\"channelType\":\"Downloads\","
    "\"useCaseId\":\"IDC\",\"toastOverwriteType\":\"No\",\"isImmediate\":true,\"priority\":100,"
    "\"viewData\":{\"icon\":{\"type\":\"Url\",\"parameters\":{\"url\":\"%s\",\"iconSize\":\"Square\"}},"
    "\"message\":{\"body\":\"%s\"},\"subMessage\":{\"body\":\"%s\"}},"
    "\"platformViews\":{\"previewDisabled\":{\"viewData\":{"
    "\"icon\":{\"type\":\"Url\",\"parameters\":{\"url\":\"%s\",\"iconSize\":\"Square\"}},"
    "\"message\":{\"body\":\"%s\"}}}}},"
    "\"createdDateTime\":\"%s\",\"localNotificationId\":\"%ld\"}",
    ICON_PATH, body, sub, ICON_PATH, body, ts, (long)now);
  if (!send_json || send_json(0xFE, 1, json)) {
    snprintf(plain, sizeof plain, "%s\n%s", body, sub);
    notify(plain);
  }
}

/* Sets the network clock, user clock, system time and secure clock. */
static int set_clock(const struct timespec* ts) {
  pid_t pid = getpid();
  uint64_t auth = kernel_get_ucred_authid(pid);
  uint8_t caps[16], old[16];
  int ok, fd;

  kernel_get_ucred_caps(pid, old);
  memset(caps, 0xff, sizeof caps);
  if (kernel_set_ucred_authid(pid, 0x4800000000010003ULL) ||
      kernel_set_ucred_caps(pid, caps)) { logline("could not raise privileges"); return 0; }

  int e17 = syscall(SYS_clock_settime, 17, ts) ? errno : 0;
  int e16 = syscall(SYS_clock_settime, 16, ts) ? errno : 0;
  struct timeval tv = { ts->tv_sec, ts->tv_nsec / 1000 };
  int etv = settimeofday(&tv, NULL) ? errno : 0;
  ok = !e17 && !e16 && !etv;
  logline("set %lld: network=%d user=%d system=%d (0 = ok)", (long long)ts->tv_sec, e17, e16, etv);

  kernel_set_ucred_authid(pid, 0x4801000000000013ULL);
  if ((fd = open("/dev/srtc", O_RDWR)) >= 0) {
    struct { uint64_t sec; uint32_t pad, status; } q = { ts->tv_sec - 1325376000LL, 0, 0 };
    int rc = ioctl(fd, 0xC0105301, &q);
    logline("secure clock: rc=%d status=%#x", rc, q.status);
    close(fd);
  }
  kernel_set_ucred_authid(pid, auth);
  kernel_set_ucred_caps(pid, old);
  return ok;
}

/* Real time, tracked with the monotonic clock so it survives the shift. */
static int restore_clock(void) {
  struct timespec m, t = real0;
  if (!shifted) return 1;
  clock_gettime(CLOCK_MONOTONIC, &m);
  t.tv_sec += m.tv_sec - mono0.tv_sec;
  if (!set_clock(&t)) return 0;
  shifted = 0;
  unlink(MARK);
  return 1;
}

static void on_fatal(int sig) {
  restore_clock();
  _exit(128 + sig);
}

static uint32_t active_user(void) {
  uint32_t user = 0;
  sceUserServiceGetForegroundUser(&user);
  return user;
}

/* Loads a copy of app.db into memory. SQLite never opens the real file, so it
 * cannot write to it or hold a lock on it. */
static sqlite3* open_copy(void) {
  sqlite3* db = NULL;
  unsigned char* buf = NULL;
  struct stat st;
  off_t got = 0;
  ssize_t n;
  int f = open(DB, O_RDONLY);
  if (f < 0) return NULL;
  if (!fstat(f, &st) && st.st_size > 0 && (buf = sqlite3_malloc64(st.st_size)))
    while (got < st.st_size && (n = read(f, buf + got, st.st_size - got)) > 0) got += n;
  close(f);
  if (!buf || got != st.st_size || sqlite3_open(":memory:", &db) != SQLITE_OK) {
    sqlite3_free(buf);
    sqlite3_close(db);
    return NULL;
  }
  if (sqlite3_deserialize(db, "main", buf, got, got,
                          SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY) != SQLITE_OK) {
    sqlite3_close(db);
    return NULL;
  }
  return db;
}

static sqlite3_stmt* query(sqlite3** db, uint32_t user, const char* fmt) {
  char table[40], sql[512];
  sqlite3_stmt* st = NULL;
  snprintf(table, sizeof table, "tbl_iconinfo_%010u", user);
  snprintf(sql, sizeof sql, fmt, table);
  if (!(*db = open_copy())) return NULL;
  if (sqlite3_prepare_v2(*db, sql, -1, &st, NULL) != SQLITE_OK) return NULL;
  return st;
}

static long long column(uint32_t user, const char* id, const char* fmt) {
  sqlite3* db = NULL;
  long long v = -1;
  sqlite3_stmt* st = query(&db, user, fmt);
  if (st) {
    sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
  }
  sqlite3_finalize(st);
  sqlite3_close(db);
  return v;
}

static long long played(uint32_t user, const char* id) {
  return column(user, id, "SELECT gltTotalPlayedTime FROM %s WHERE titleId=?1");
}

static long long on_console(uint32_t user, const char* id) {
  return column(user, id, "SELECT playedTimeOnConsole FROM %s WHERE titleId=?1");
}

/* A run that was killed leaves MARK behind. The monotonic clock is still valid
 * until a reboot, so the real time can be worked out. Only ever moves forward. */
static void recover(void) {
  long long r, m;
  struct timespec now, mono;
  FILE* f = fopen(MARK, "r");
  if (!f) return;
  int ok = fscanf(f, "%lld %lld", &r, &m) == 2;
  fclose(f);
  clock_gettime(CLOCK_REALTIME, &now);
  clock_gettime(CLOCK_MONOTONIC, &mono);
  if (ok && mono.tv_sec >= m && mono.tv_sec - m < 86400 && now.tv_sec < r + (mono.tv_sec - m) - 60) {
    real0.tv_sec = r;
    mono0.tv_sec = m;
    shifted = 1;
    say(restore_clock() ? "The last run was interrupted. System time has been restored."
                        : "The last run was interrupted. Set the date and time in Settings.");
  } else {
    say("The last run was interrupted. Sync the time in PlayHours Settings.");
    unlink(MARK);
  }
  notify(status);
}

/* Pid of a system process, 0 while it is not running. */
static pid_t pid_of(const char* name) {
  static proc list[512];
  for (int i = 0, n = list_procs(list, 512); i < n; i++)
    if (!strcmp(list[i].name, name)) return list[i].pid;
  return 0;
}

static void* run(void* arg) {
  char msg[256];
  launch_ctx ctx = {0};
  char* argv[] = { NULL };
  struct timespec past;
  int app = 0, i;
  long long before, after, local, added = 0;
  (void)arg;

  logline("--- %s, +%ld s, hold %ld s, user %08x, start %s, close %s ---", job_id, job_secs, job_hold,
          job_user, job_self == 1 ? "manual" : job_self == 2 ? "launcher" : "automatic", job_manual == 1 ? "manual" : job_manual == 2 ? "force" : "system");
  logline("wait before launch: %ld s, wait before closing: %ld s", job_wait, job_delay);
  if ((app = sceSystemServiceGetAppIdOfRunningBigApp()) > 0) {
    if (!job_close) { say("Close the running game first"); goto done; }
    stage = 1; say("Closing the running game");
    sceLncUtilKillApp(app, 0, NULL);
    for (i = 0; i < 30 && sceSystemServiceGetAppIdOfRunningBigApp() > 0; i++) sleep(1);
    if (sceSystemServiceGetAppIdOfRunningBigApp() > 0) { say("The running game could not be closed"); goto done; }
    sleep(10);  /* let its session save */
    app = 0;
  }
  before = after = played(job_user, job_id);
  local = on_console(job_user, job_id);
  if (before < 0) { say("Play time could not be read"); goto done; }
  logline("before: total=%lld counter=%lld", before, local);

  clock_gettime(CLOCK_REALTIME, &real0);
  clock_gettime(CLOCK_MONOTONIC, &mono0);
  past = real0;
  past.tv_sec -= job_secs;

  stage = 1; say("Preparing session");
  shifted = 1;
  FILE* mark = fopen(MARK, "w");
  if (mark) {
    fprintf(mark, "%lld %lld\n", (long long)real0.tv_sec, (long long)mono0.tv_sec);
    fclose(mark);
  }
  log_clocks("before");
  pid_t jscd = pid_of("SceJSCd"), now_pid = 0;
  struct timespec start, m;
  clock_gettime(CLOCK_MONOTONIC, &start);
  if (!set_clock(&past)) { say("System time could not be changed"); goto done; }
  notify("PlayHours: clock changed");
  for (i = 0; i < job_wait; i++) sleep(1);
  log_clocks("shifted");

  int rc;
  app = 0;
  if (job_self == 1) {
    stage = 2; say("Start the game from the Home screen");
  } else {
    stage = 2; say("Launching game");
    game_shown = 0;
    snprintf(splash, sizeof splash, "SplashScreen.%s", job_id);
    ctx.user_id = job_user;
    rc = job_self == 2 ? sceLncUtilLaunchApp(job_id, argv, &ctx) : sceSystemServiceLaunchApp(job_id, argv, &ctx);
    logline("launch returned %#x", rc);
    if (rc < 0) { say("The game did not start"); goto done; }
  }
  for (i = 0; i < (job_self == 1 ? 180 : 60) && (app = sceSystemServiceGetAppIdOfRunningBigApp()) <= 0; i++) sleep(1);
  if (app <= 0) { say("The game did not start"); goto done; }

  logline("game is running, app id %#x", app);
  /* The app id exists before the game is up. Count the session from when its splash screen goes. */
  if (job_self != 1) {
    for (i = 0; i < 150 && !game_shown && sceSystemServiceGetAppIdOfRunningBigApp() == app; i++) usleep(100000);
    logline(game_shown ? "game has finished launching" : "launch end not seen in the kernel log, continuing");
  }
  log_clocks("in game");
  stage = 3; say("Session in progress. Do not close the game.");
  for (i = 0; i < job_hold; i++) {
    sleep(1);
    if (sceSystemServiceGetAppIdOfRunningBigApp() != app) { say("The game was closed early. Session stopped."); goto done; }
  }

  log_clocks("before restore");
  stage = 4; say("Restoring system time");
  for (i = 0; i < 3 && !restore_clock(); i++) sleep(1);
  if (shifted) { say("System time was not restored. Set the date and time in Settings before closing the game."); goto out; }
  log_clocks("restored");
  notify("PlayHours: clock restored");
  /* The clock change freezes SceJSCd; the system kills it about 31 s later (CE-108262-9)
     and starts a new one. Close the game only after that. */
  say("Waiting for the system error (CE-108262-9). Do not close the game.");
  for (;;) {
    now_pid = pid_of("SceJSCd");
    clock_gettime(CLOCK_MONOTONIC, &m);
    if ((now_pid && now_pid != jscd) || m.tv_sec - start.tv_sec >= 50) break;
    if (sceSystemServiceGetAppIdOfRunningBigApp() != app) break;
    sleep(1);
  }
  if (now_pid && now_pid != jscd) {
    logline("SceJSCd restarted %lld s after the clock change", (long long)(m.tv_sec - start.tv_sec));
    sleep(5);
  } else logline("SceJSCd did not restart");
  if (job_manual != 1) {
    say("Waiting before closing the game");
    for (i = 0; i < job_delay && sceSystemServiceGetAppIdOfRunningBigApp() == app; i++) sleep(1);
  }
  log_clocks("at close");

  if (job_manual == 1) {
    stage = 5; say("Close the game from the Control Center");
    for (i = 0; i < 180 && sceSystemServiceGetAppIdOfRunningBigApp() == app; i++) sleep(1);
    if (sceSystemServiceGetAppIdOfRunningBigApp() == app) { say("The game is still open. Close it manually."); goto done; }
    logline("game closed by user");
  } else {
    stage = 5; say("Closing game");
    rc = job_manual == 2 ? sceSystemServiceKillApp(app, -1, 0, 0) : sceLncUtilKillApp(app, 0, NULL);
    logline("close returned %#x", rc);
    if (rc) { say("The game could not be closed. Close it manually."); goto done; }
  }
  say("Checking play time");
  for (i = 0; i < 16 && after <= before && added <= 0; i++) {
    usleep(500000);
    after = played(job_user, job_id);
    added = on_console(job_user, job_id) - local;
  }

  logline("after: total=%lld counter=%lld", after, on_console(job_user, job_id));
  if (after > before)
    snprintf(msg, sizeof msg, "Completed. Total: %lldh %lldm", after / 3600, after / 60 % 60);
  else if (added >= job_secs)
    snprintf(msg, sizeof msg, "Added %lldh %lldm. Start the game again normally to apply it.", added / 3600, added / 60 % 60);
  else if (added > 0)
    snprintf(msg, sizeof msg, "Only %lld seconds were registered. The added time was not counted.", added);
  else
    snprintf(msg, sizeof msg, "Session finished, but no play time was registered. Check the log.");
  say(msg);

done:
  if (!restore_clock()) say("System time was not restored. Set the date and time in Settings.");
out:
  notify(status);
  return NULL;
}

/* One run, wrapped in the diagnostics for it. */
static void* job(void* arg) {
  static proc before[512], after[512];
  static int runs;
  struct stat st;
  struct timespec m;
  pthread_t reader;
  uint32_t fw = 0;
  size_t len = sizeof fw;

  if (!stat(KLOGFILE, &st) && st.st_size > 4 * 1024 * 1024) rename(KLOGFILE, KLOGFILE ".old");
  capturing = 1;
  int reading = !pthread_create(&reader, NULL, read_klog, NULL);
  sysctlbyname("kern.sdk_version", &fw, &len, NULL, 0);
  clock_gettime(CLOCK_MONOTONIC, &m);
  logline("system: firmware %x.%02x, up %lld s, run %d since PlayHours started, built " __DATE__ " " __TIME__,
          fw >> 24, (fw >> 16) & 0xff, (long long)m.tv_sec, ++runs);
  int nb = list_procs(before, 512);

  run(arg);

  sleep(1);  /* catch errors that show up just after */
  int na = list_procs(after, 512);
  log_missing("ended", before, nb, after, na);
  log_missing("started", after, na, before, nb);
  capturing = 0;
  if (reading) pthread_join(reader, NULL);
  busy = 0;
  return NULL;
}

static void send_all(int fd, const char* p, size_t n) {
  while (n) {
    ssize_t w = send(fd, p, n, 0);
    if (w <= 0) return;
    p += w;
    n -= w;
  }
}

static void header(int fd, const char* type, size_t len) {
  char h[160];
  int n = snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                   "Content-Length: %zu\r\nConnection: close\r\n\r\n", type, len);
  send_all(fd, h, n);
}

static void reply(int fd, const char* type, const char* body) {
  header(fd, type, strlen(body));
  send_all(fd, body, strlen(body));
}

static void icon(int fd, const char* id) {
  char path[64], buf[8192];
  struct stat st;
  ssize_t n;
  int f;
  snprintf(path, sizeof path, "/user/appmeta/%s/icon0.png", id);
  if ((f = open(path, O_RDONLY)) < 0 || fstat(f, &st)) {
    if (f >= 0) close(f);
    send_all(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", 64);
    return;
  }
  header(fd, "image/png", st.st_size);
  while ((n = read(f, buf, sizeof buf)) > 0) send_all(fd, buf, n);
  close(f);
}

/* app.db keeps rows for games that are not installed. */
static int installed(const char* id) {
  static const char* const roots[] = { "/user/app", "/system_ex/app", "/mnt/ext0/user/app", "/mnt/ext1/user/app" };
  char path[96];
  struct stat st;
  for (size_t i = 0; i < sizeof roots / sizeof *roots; i++) {
    snprintf(path, sizeof path, "%s/%.15s", roots[i], id);
    if (!stat(path, &st) && S_ISDIR(st.st_mode)) return 1;
  }
  return 0;
}

/* Appends a JSON-safe copy of a string. */
static void escape(char* out, size_t n, const char* p) {
  size_t j = 0;
  for (; *p && j + 2 < n; p++) {
    if (*p == '"' || *p == '\\') out[j++] = '\\';
    if ((unsigned char)*p >= 32) out[j++] = *p;
  }
  out[j] = 0;
}

/* Every console user that has a play time table. */
static void users(int fd) {
  char out[4096] = "[";
  size_t n = 1;
  sqlite3* db = NULL;
  sqlite3_stmt* st = NULL;
  uint32_t active = active_user();
  if ((db = open_copy()))
    sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table' AND name GLOB 'tbl_iconinfo_*'", -1, &st, NULL);
  while (st && sqlite3_step(st) == SQLITE_ROW && n < sizeof out - 256) {
    uint32_t user = strtoul((const char*)sqlite3_column_text(st, 0) + 13, NULL, 10);
    char name[64] = {0}, esc[128], sql[128];
    sqlite3_stmt* sum = NULL;
    long long secs = 0;
    snprintf(sql, sizeof sql, "SELECT SUM(gltTotalPlayedTime) FROM tbl_iconinfo_%010u", user);
    if (sqlite3_prepare_v2(db, sql, -1, &sum, NULL) == SQLITE_OK && sqlite3_step(sum) == SQLITE_ROW)
      secs = sqlite3_column_int64(sum, 0);
    sqlite3_finalize(sum);
    if (sceUserServiceGetUserName(user, name, sizeof name - 1) || !name[0])
      snprintf(name, sizeof name, "User %08x", user);
    escape(esc, sizeof esc, name);
    n += snprintf(out + n, sizeof out - n, "%s{\"id\":\"%u\",\"name\":\"%s\",\"secs\":%lld,\"active\":%s}",
                  n > 1 ? "," : "", user, esc, secs, user == active ? "true" : "false");
  }
  sqlite3_finalize(st);
  sqlite3_close(db);
  snprintf(out + n, sizeof out - n, "]");
  reply(fd, "application/json", out);
}

static void games(int fd, uint32_t user) {
  static char out[262144];
  size_t n = 1;
  sqlite3* db = NULL;
  sqlite3_stmt* st = query(&db, user,
    "SELECT i.titleId, (SELECT MAX(titleName) FROM tbl_contentinfo c WHERE c.titleId=i.titleId),"
    " i.gltTotalPlayedTime, i.playedTimeOnConsole FROM %s i WHERE i.titleId GLOB 'PPSA*' OR i.titleId GLOB 'CUSA*'"
    " ORDER BY 2 COLLATE NOCASE");
  out[0] = '[';
  while (st && sqlite3_step(st) == SQLITE_ROW && n < sizeof out - 1024) {
    const char* id = (const char*)sqlite3_column_text(st, 0);
    const char* name = (const char*)sqlite3_column_text(st, 1);
    char esc[256];
    if (!id || !installed(id)) continue;
    escape(esc, sizeof esc, name ? name : id);
    n += snprintf(out + n, sizeof out - n, "%s{\"id\":\"%.15s\",\"name\":\"%s\",\"secs\":%lld,\"pending\":%lld}",
                  n > 1 ? "," : "", id, esc, (long long)sqlite3_column_int64(st, 2), (long long)sqlite3_column_int64(st, 3));
  }
  sqlite3_finalize(st);
  sqlite3_close(db);
  snprintf(out + n, sizeof out - n, "]");
  reply(fd, "application/json", out);
}

/* SNTP query. Uses server addresses directly, so no DNS is needed. */
static int internet_time(struct timespec* ts) {
  static const char* const servers[] = { "162.159.200.1", "216.239.35.0", "162.159.200.123", "216.239.35.4" };
  for (size_t i = 0; i < sizeof servers / sizeof *servers; i++) {
    unsigned char p[48] = { 0x23 };  /* version 4, client */
    struct sockaddr_in a = {0};
    struct timeval tv = { 2, 0 };
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return 0;
    a.sin_family = AF_INET;
    a.sin_port = htons(123);
    a.sin_addr.s_addr = inet_addr(servers[i]);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ssize_t n = -1;
    if (!connect(s, (struct sockaddr*)&a, sizeof a) && send(s, p, sizeof p, 0) == sizeof p)
      n = recv(s, p, sizeof p, 0);
    close(s);
    if (n != sizeof p || (p[0] & 7) != 4 || !p[1] || p[1] > 15) continue;
    uint32_t sec = (uint32_t)p[40] << 24 | p[41] << 16 | p[42] << 8 | p[43];
    if (sec < 2208988800U + 1700000000U) continue;
    ts->tv_sec = sec - 2208988800U;
    ts->tv_nsec = 0;
    logline("time received from %s", servers[i]);
    return 1;
  }
  return 0;
}

static int handle(int fd) {
  char req[2048], id[16] = {0};
  long hours = 0 /* seconds */, hold = 0, delay = 0, wait = 0;
  int stop = 0, manual = 0, self = 0;
  unsigned user = 0;
  ssize_t n = recv(fd, req, sizeof req - 1, 0);
  if (n <= 0) return 0;
  req[n] = 0;

  if (!strncmp(req, "GET / ", 6)) reply(fd, "text/html", PAGE);
  else if (!strncmp(req, "GET /icon.png ", 14)) {
    header(fd, "image/png", ICON_PNG_END - ICON_PNG);
    send_all(fd, (const char*)ICON_PNG, ICON_PNG_END - ICON_PNG);
  }
  else if (!strncmp(req, "GET /users ", 11)) users(fd);
  else if (sscanf(req, "GET /games?user=%u ", &user) == 1) games(fd, user);
  else if (sscanf(req, "GET /icon?id=%9[A-Z0-9] ", id) == 1) icon(fd, id);
  else if (!strncmp(req, "GET /status ", 12)) {
    char s[288];
    pthread_mutex_lock(&lock);
    snprintf(s, sizeof s, "%d|%d|%s", busy, stage, status);
    pthread_mutex_unlock(&lock);
    reply(fd, "text/plain", s);
  } else if (!strncmp(req, "GET /report ", 12)) {
    static const char head[] = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
      "Content-Disposition: attachment; filename=playhours-report.txt\r\nConnection: close\r\n\r\n";
    static const char* const files[] = { LOGFILE, KLOGFILE ".old", KLOGFILE };
    char part[4096];
    send_all(fd, head, sizeof head - 1);
    for (int i = 0; i < 3; i++) {
      int f = open(files[i], O_RDONLY);
      if (f < 0) continue;
      send_all(fd, "\n===== ", 7);
      send_all(fd, files[i], strlen(files[i]));
      send_all(fd, " =====\n", 7);
      for (ssize_t n; (n = read(f, part, sizeof part)) > 0;) send_all(fd, part, n);
      close(f);
    }
  } else if (!strncmp(req, "GET /log ", 9)) {
    static char copy[sizeof logbuf];
    pthread_mutex_lock(&lock);
    memcpy(copy, logbuf, loglen + 1);
    pthread_mutex_unlock(&lock);
    reply(fd, "text/plain; charset=utf-8", copy);
  } else if (!strncmp(req, "GET /time ", 10)) {
    char s[32];
    snprintf(s, sizeof s, "%lld", (long long)time(NULL));
    reply(fd, "text/plain", s);
  } else if (sscanf(req, "POST /sync?ts=%ld ", &hours) == 1) {
    struct timespec t = { hours, 0 };
    if (busy) reply(fd, "text/plain", "Wait until the session finishes");
    else if (hours < 1700000000L) reply(fd, "text/plain", "This device's clock is not valid");
    else if (!set_clock(&t)) reply(fd, "text/plain", "The time could not be set");
    else {
      shifted = 0;
      unlink(MARK);
      logline("time synced from web interface");
      reply(fd, "text/plain", "ok");
    }
  } else if (!strncmp(req, "POST /ntp ", 10)) {
    struct timespec t;
    if (busy) reply(fd, "text/plain", "Wait until the session finishes");
    else if (!internet_time(&t)) reply(fd, "text/plain", "No time server answered. Check the console's internet access.");
    else if (!set_clock(&t)) reply(fd, "text/plain", "The time could not be set");
    else {
      shifted = 0;
      unlink(MARK);
      logline("time synced from internet");
      reply(fd, "text/plain", "ok");
    }
  } else if (!strncmp(req, "POST /note?m=1 ", 15)) {
    notify("PlayHours: clock changed. Start the game.");
    reply(fd, "text/plain", "ok");
  } else if (!strncmp(req, "POST /note?m=2 ", 15)) {
    notify("PlayHours: clock restored. Close the game.");
    reply(fd, "text/plain", "ok");
  } else if (!strncmp(req, "GET /running ", 13)) {
    reply(fd, "text/plain", sceSystemServiceGetAppIdOfRunningBigApp() > 0 ? "1" : "0");
  } else if (sscanf(req, "POST /run?id=%9[A-Z0-9]&secs=%ld&hold=%ld&user=%u&manual=%d&self=%d&close=%d&delay=%ld&wait=%ld ", id, &hours, &hold, &user, &manual, &self, &stop, &delay, &wait) == 9) {
    pthread_t t;
    if (busy) reply(fd, "text/plain", "A session is already running");
    else if (shifted) reply(fd, "text/plain", "System time was not restored. Sync the time in Settings first.");
    else if (!installed(id)) reply(fd, "text/plain", "This game is not installed");
    else if (hours < 60) reply(fd, "text/plain", "Enter at least 1 minute");
    else if (hours >= time(NULL)) reply(fd, "text/plain", "That goes back further than the clock can");
    else if (!stop && sceSystemServiceGetAppIdOfRunningBigApp() > 0) reply(fd, "text/plain", "Close the running game first");
    else if (user != active_user()) reply(fd, "text/plain", "Switch to this user on the console first");
    else if (played(user, id) < 0) reply(fd, "text/plain", "Game not found");
    else {
      busy = 1;
      job_user = user;
      job_close = stop == 1;
      job_manual = manual == 1 || manual == 2 ? manual : 0;
      job_delay = delay < 5 ? 5 : delay > 120 ? 120 : delay;
      job_self = self == 1 || self == 2 ? self : 0;
      job_wait = wait < 2 ? 2 : wait > 60 ? 60 : wait;
      strcpy(job_id, id);
      job_secs = hours;
      job_hold = hold < 5 ? 5 : hold > 30 ? 30 : hold;
      say("Starting");
      if (pthread_create(&t, NULL, job, NULL)) { busy = 0; say("The session could not be started"); }
      else pthread_detach(t);
      reply(fd, "text/plain", "Starting");
    }
  } else if (!strncmp(req, "POST /quit ", 11)) {
    if (busy) reply(fd, "text/plain", "Wait until it finishes");
    else { reply(fd, "text/plain", "PlayHours stopped"); return 1; }
  } else reply(fd, "text/plain", "Not found");
  return 0;
}

static int listen_on(const struct sockaddr_in* a) {
  int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (bind(s, (const struct sockaddr*)a, sizeof *a) || listen(s, 8)) {
    close(s);
    return -1;
  }
  return s;
}

/* One request to a copy on this console. Returns 1 if it answered. */
static int ask(int port, const char* req, char* out, size_t n) {
  struct sockaddr_in a = {0};
  struct timeval tv = { 2, 0 };
  size_t got = 0;
  ssize_t r;
  int s = socket(AF_INET, SOCK_STREAM, 0);
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  if (!connect(s, (struct sockaddr*)&a, sizeof a)) {
    send_all(s, req, strlen(req));
    while (got + 1 < n && (r = recv(s, out + got, n - 1 - got, 0)) > 0) got += r;
  }
  close(s);
  out[got] = 0;
  return got > 0;
}

/* Signals every other process named like this one. Returns how many there were. */
static int signal_others(int sig) {
  int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC }, count = 0;
  size_t size = 0;
  if (sysctl(mib, 3, NULL, &size, NULL, 0) || !size) return 0;
  size += size / 8;
  char* buf = malloc(size);
  if (buf && !sysctl(mib, 3, buf, &size, NULL, 0)) {
    for (char* p = buf; p + sizeof(int) <= buf + size;) {
      struct kinfo_proc* ki = (struct kinfo_proc*)p;
      if (ki->ki_structsize <= 0) break;
      p += ki->ki_structsize;
      if (ki->ki_pid != getpid() && !strcmp(ki->ki_tdname, NAME)) {
        kill(ki->ki_pid, sig);
        count++;
      }
    }
  }
  free(buf);
  return count;
}

/* Stops older copies. Returns 0 if one of them is in the middle of a session. */
static int take_over(void) {
  int ports[3] = { 0, PORT, OLD_PORT };
  char res[512];
  FILE* f = fopen(PORTFILE, "r");
  if (f) { if (fscanf(f, "%d", &ports[0]) != 1) ports[0] = 0; fclose(f); }
  for (int i = 0; i < 3; i++) {
    if (ports[i] <= 0 || (i && ports[i] == ports[0])) continue;
    if (!ask(ports[i], "GET /status HTTP/1.1\r\n\r\n", res, sizeof res)) continue;
    char* body = strstr(res, "\r\n\r\n");
    if (!body || (body[4] != '0' && body[4] != '1') || body[5] != '|') continue;  /* not PlayHours */
    if (body[4] == '1') return 0;
    ask(ports[i], "POST /quit HTTP/1.1\r\n\r\n", res, sizeof res);
    sleep(1);
  }
  /* SIGTERM first, so a copy that is stuck restores the clock on its way out */
  if (signal_others(SIGTERM)) {
    sleep(2);
    signal_others(SIGKILL);
    sleep(1);
  }
  return 1;
}

/* First IPv4 address that is not loopback; 0 when there is no network. */
static uint32_t net_address(void) {
  struct ifaddrs* list = NULL;
  uint32_t ip = 0;
  if (getifaddrs(&list)) return 0;
  for (struct ifaddrs* i = list; i && !ip; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !strncmp(i->ifa_name, "lo", 2)) continue;
    ip = ((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr;
  }
  freeifaddrs(list);
  return ip;
}

static void where(char* out, size_t n, uint32_t ip, int port) {
  struct in_addr in = { ip };
  if (ip) snprintf(out, n, "Web interface: %s:%d", inet_ntoa(in), port);
  else snprintf(out, n, "Web interface: port %d", port);
}

/* Adds a home screen shortcut that opens the web interface in the console browser:
 * param.json and icon0.png only, registered through the system installer. */
static void* install_tile(void* arg) {
  int port = (int)(intptr_t)arg, rc = -1;
  char json[512], seen[512] = "";
  struct stat st;
  snprintf(json, sizeof json,
    "{\"titleId\":\"" TILE_ID "\",\"applicationCategoryType\":65536,"
    "\"deeplinkUri\":\"http://127.0.0.1:%d/\","
    "\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"PlayHours\"}}}", port);
  FILE* m = fopen(TILE_MARK, "r");
  if (m) { seen[fread(seen, 1, sizeof seen - 1, m)] = 0; fclose(m); }
  if (!strcmp(seen, json) && !stat(TILE_DIR "/sce_sys/param.json", &st)) return NULL;

  pid_t pid = getpid();
  intptr_t root = kernel_get_proc_rootdir(pid), jail = kernel_get_proc_jaildir(pid), top = kernel_get_root_vnode();
  if (top) { kernel_set_proc_rootdir(pid, top); kernel_set_proc_jaildir(pid, 0); }

  if (!(rc = sceAppInstUtilInitialize())) {
    mkdir(TILE_DIR, 0755);
    mkdir(TILE_DIR "/sce_sys", 0755);
    rc = -1;
    if (write_file(TILE_DIR "/sce_sys/param.json", json, strlen(json)) &&
        write_file(TILE_DIR "/sce_sys/icon0.png", ICON_PNG, ICON_PNG_END - ICON_PNG)) {
      int (*add)(const char*, const char*, void*) = NULL;
      uint32_t h = 0;
      if (!kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &h))
        add = (int (*)(const char*, const char*, void*))kernel_dynlib_resolve(-1, h, "Wudg3Xe3heE");  /* AppInstallTitleDir */
      rc = add ? add(TILE_ID, "/user/app/", 0) : sceAppInstUtilAppInstallAll(0);
    }
    sceAppInstUtilTerminate();
  }

  if (top) { kernel_set_proc_rootdir(pid, root); kernel_set_proc_jaildir(pid, jail); }
  logline("home screen shortcut: %#x", rc);
  if (!rc) write_file(TILE_MARK, json, strlen(json));
  else banner("Home screen shortcut was not added", "PlayHours");
  return NULL;
}

static time_t monotonic(void) {
  struct timespec m;
  clock_gettime(CLOCK_MONOTONIC, &m);
  return m.tv_sec;
}

/* Moves a file an older build left under another name; an existing file wins. */
static void adopt(const char* old, const char* path) {
  struct stat st;
  if (stat(old, &st)) return;
  if (stat(path, &st)) rename(old, path);
  else unlink(old);
}

int main(void) {
  struct sockaddr_in a = {0};
  struct stat st;
  int s = -1, c, quit = 0, port;
  char line[96], num[16];
  pthread_t t;

  syscall(SYS_thr_set_name, -1, NAME);
  signal(SIGPIPE, SIG_IGN);
  signal(SIGSEGV, on_fatal);
  signal(SIGABRT, on_fatal);
  signal(SIGBUS, on_fatal);
  signal(SIGILL, on_fatal);
  signal(SIGFPE, on_fatal);
  signal(SIGINT, on_fatal);
  signal(SIGHUP, on_fatal);
  signal(SIGTERM, on_fatal);
  mkdir(DATA_DIR, 0755);
  adopt(DATA_DIR "/port", PORTFILE);
  adopt("/data/playhours.port", PORTFILE);
  if (!stat(LOGFILE, &st) && st.st_size > 262144) rename(LOGFILE, LOGFILE ".old");
  mkdir(ICON_DIR, 0755);
  write_file(ICON_PATH, ICON_PNG, ICON_PNG_END - ICON_PNG);
  if (!take_over()) {
    banner("A session is running. Try again when it finishes.", "PlayHours");
    return 1;
  }
  adopt("/data/playhours.log", LOGFILE);
  adopt("/data/playhours.log.old", LOGFILE ".old");
  adopt(DATA_DIR "/tile", TILE_MARK);
  adopt("/data/playhours.tile", TILE_MARK);
  unlink(ICON_DIR "/icon_v1.png");
  adopt("/data/playhours.busy", MARK);
  sceUserServiceInitialize(0);
  sceLncUtilInitialize();
  kernel_set_ucred_authid(getpid(), 0x4801000000000013ULL);

  a.sin_family = AF_INET;
  for (port = PORT; port < PORT + PORT_TRIES; port++) {
    a.sin_port = htons(port);
    if ((s = listen_on(&a)) >= 0) break;
  }
  if (s < 0) {
    banner("No free port. Restart the console.", "PlayHours");
    return 1;
  }
  write_file(PORTFILE, num, snprintf(num, sizeof num, "%d\n", port));

  uint32_t ip = net_address();
  where(line, sizeof line, ip, port);
  logline("%s", line);
  banner("Welcome to PlayHours", line);
  recover();
  if (!pthread_create(&t, NULL, install_tile, (void*)(intptr_t)port)) pthread_detach(t);

  time_t seen = monotonic(), told = 0;
  while (!quit) {
    struct pollfd p = { s, POLLIN, 0 };
    int ready = poll(&p, 1, 1000);
    uint32_t now_ip = net_address();
    time_t now = monotonic();
    /* sockets do not survive rest mode or a network change: open the port again */
    if (s < 0 || now_ip != ip || now - seen > 15) {
      int woke = now_ip != ip || now - seen > 15;
      if (s >= 0) close(s);
      ip = now_ip;
      seen = now;
      if ((s = listen_on(&a)) < 0) { sleep(1); continue; }
      if (woke && ip && !busy && now - told > 10) {
        told = now;
        where(line, sizeof line, ip, port);
        banner("PlayHours is ready", line);
      }
      continue;
    }
    seen = now;
    if (ready <= 0) continue;
    if ((c = accept(s, NULL, NULL)) < 0) {
      if (errno != EINTR && errno != EAGAIN) { close(s); s = -1; sleep(1); }
      continue;
    }
    struct timeval tv = { 1, 0 };
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    quit = handle(c);
    close(c);
    seen = monotonic();
  }
  restore_clock();
  close(s);
  return 0;
}
