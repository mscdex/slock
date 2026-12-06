#define _GNU_SOURCE

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/prctl.h>

#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <paths.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_LOCK_NAME 107
#define RETRY_NS      10000000L
#define DEFAULT_EXIT  1

static void usage(FILE* out) {
  fprintf(
    out,
    "Usage: slock [OPTIONS] NAME [COMMAND [ARG...]]\n"
    "       slock [OPTIONS] -c COMMAND NAME\n"
    "\n"
    "Acquire an exclusive abstract Unix socket lock.\n"
    "If COMMAND is omitted, remain alive until terminated or until parent \n"
    "thread terminates.\n"
    "\n"
    "Options:\n"
    "  -n, --nonblock              Fail immediately if locked\n"
    "  -w, --wait SECONDS          Wait up to SECONDS for lock\n"
    "  -E, --conflict-exit-code N  Exit status on conflict\n"
    "  -c, --command COMMAND       Execute COMMAND using the shell\n"
    "  -h, --help                  Display this help\n"
    "\n"
    "Lock names must contain 1 to 107 bytes.\n"
  );
}

const char* get_default_shell() {
	const char* shell = getenv("SHELL");
  return ((shell && *shell) ?  shell : _PATH_BSHELL);
}

/*
 * Configure parent-death handling.
 *
 * Capture the original parent PID, install the parent-death
 * signal, and verify that the parent has not disappeared
 * during the installation.
 *
 * SIGTERM is explicitly made unblocked and its disposition
 * is reset to the default so inherited signal state cannot
 * prevent parent-death termination.
 */
static int setup_parent_death(void) {
  pid_t parent = getppid();

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_DFL;
  sigemptyset(&sa.sa_mask);

  if (sigaction(SIGTERM, &sa, NULL) < 0)
    return -1;

  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGTERM);

  if (sigprocmask(SIG_UNBLOCK, &set, NULL) < 0)
    return -1;

  if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0)
    return -1;

  /*
   * Detect parent death during the prctl() race window.
   * Also detect reparenting to a subreaper.
   */
  if (getppid() == 1 || getppid() != parent) {
    errno = ESRCH;
    return 1;
  }

  return 0;
}

/*
 * Bind an abstract Unix datagram socket using the original
 * lock name directly.
 *
 * Returns an open descriptor on success, -1 on failure.
 */
static int make_socket(const char* name) {
  struct sockaddr_un addr;
  size_t name_len = strlen(name);

  if (name_len == 0 || name_len > MAX_LOCK_NAME) {
    errno = EINVAL;
    return -1;
  }

  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;

  /*
   * Abstract namespace:
   *   sun_path[0]    = NUL
   *   sun_path[1..N] = lock name
   */
  memcpy(addr.sun_path + 1, name, name_len);

  socklen_t addr_len = offsetof(struct sockaddr_un, sun_path) + 1 + name_len;

  /*
   * Do not set SOCK_CLOEXEC: the descriptor must survive exec.
   */
  int fd = socket(AF_UNIX, SOCK_DGRAM, 0);

  if (fd < 0)
    return -1;

  if (bind(fd, (struct sockaddr*)&addr, addr_len) < 0) {
    int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return -1;
  }

  return fd;
}

static int timespec_cmp(const struct timespec* a, const struct timespec* b) {
  if (a->tv_sec < b->tv_sec)
    return -1;
  if (a->tv_sec > b->tv_sec)
    return 1;
  if (a->tv_nsec < b->tv_nsec)
    return -1;
  if (a->tv_nsec > b->tv_nsec)
    return 1;
  return 0;
}

/*
 * Returns:
 *   >= 0 : acquired socket descriptor
 *   -1   : system error
 *   -2   : lock unavailable / timeout
 */
static int acquire_lock(const char* name, double timeout, int nonblock) {
  struct timespec deadline = {0};

  if (timeout >= 0.0) {
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) < 0)
      return -1;

    time_t seconds = (time_t)timeout;
    long nanoseconds = (long)((timeout - (double)seconds) * 1e9);

    deadline.tv_sec += seconds;
    deadline.tv_nsec += nanoseconds;

    if (deadline.tv_nsec >= 1000000000L) {
      deadline.tv_sec++;
      deadline.tv_nsec -= 1000000000L;
    }
  }

  for (;;) {
    int fd = make_socket(name);

    if (fd >= 0)
      return fd;

    if (errno != EADDRINUSE)
      return -1;

    if (nonblock)
      return -2;

    struct timespec timer;

    if (clock_gettime(CLOCK_MONOTONIC, &timer) < 0)
      return -1;

    if (timeout >= 0.0 && timespec_cmp(&timer, &deadline) >= 0)
      return -2;

    /*
     * Schedule the next retry.
     */
    timer.tv_nsec += RETRY_NS;

    if (timer.tv_nsec >= 1000000000L) {
      timer.tv_sec++;
      timer.tv_nsec -= 1000000000L;
    }

    /*
     * Never sleep beyond the overall timeout.
     */
    if (timeout >= 0.0 && timespec_cmp(&timer, &deadline) > 0)
      timer = deadline;

    int ret;
    do {
      ret = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &timer, NULL);
    } while (ret == EINTR);

    if (ret != 0) {
      errno = ret;
      return -1;
    }
  }
}

static int parse_timeout(const char* arg, double* result) {
  char* end;

  errno = 0;
  double value = strtod(arg, &end);

  if (errno || end == arg || *end != '\0' || !isfinite(value) || value < 0.0
      || value > 1.0e9) {
    return -1;
  }

  *result = value;
  return 0;
}

static int parse_exit_code(const char* arg, int* result) {
  char* end;

  errno = 0;
  long value = strtol(arg, &end, 10);

  if (errno || end == arg || *end != '\0' || value < 0 || value > 255)
    return -1;

  *result = (int)value;
  return 0;
}

int main(int argc, char** argv) {
  /*
   * This must happen before argument processing and lock
   * acquisition, so the lock cannot outlive its parent.
   */
  int parent_result = setup_parent_death();

  if (parent_result != 0) {
    if (parent_result < 0) {
      fprintf(stderr, "slock: parent-death setup: %s\n", strerror(errno));
      return 2;
    }

    return 1;
  }

  int nonblock = 0;
  int conflict_exit = DEFAULT_EXIT;
  double timeout = -1.0;
  const char* shell = get_default_shell();
  const char* shell_command = NULL;

  static const struct option long_opts[] = {
    { "nonblock", no_argument, NULL, 'n' },
    { "wait", required_argument, NULL, 'w' },
    { "conflict-exit-code", required_argument, NULL, 'E' },
    { "command", required_argument, NULL, 'c' },
    { "help", no_argument, NULL, 'h' },
    { NULL, 0, NULL, 0 }
  };

  int opt;

  /*
   * '+' stops option parsing at the first non-option argument.
   */
  while ((opt = getopt_long(argc, argv, "+nw:E:c:h", long_opts, NULL)) != -1) {
    switch (opt) {
      case 'n':
        nonblock = 1;
        timeout = 0.0;
        break;
      case 'w':
        nonblock = 0;
        if (parse_timeout(optarg, &timeout) < 0) {
          fprintf(stderr, "slock: invalid timeout: %s\n", optarg);
          return 2;
        }
        break;
      case 'E':
        if (parse_exit_code(optarg, &conflict_exit) < 0) {
          fprintf(stderr, "slock: invalid exit code: %s\n", optarg);
          return 2;
        }
        break;
      case 'c':
        shell_command = optarg;
        break;
      case 'h':
        usage(stdout);
        return 0;
      default:
        usage(stderr);
        return 2;
    }
  }

  if (optind >= argc) {
    usage(stderr);
    return 2;
  }

  const char* lock_name = argv[optind++];
  size_t name_len = strlen(lock_name);

  if (name_len == 0 || name_len > MAX_LOCK_NAME) {
    fprintf(
      stderr,
      "slock: lock name must contain 1 to %d bytes\n",
      MAX_LOCK_NAME
    );
    return 2;
  }

  int fd = acquire_lock(lock_name, timeout, nonblock);

  if (fd == -2)
    return conflict_exit;

  if (fd < 0) {
    fprintf(
      stderr,
      "slock: cannot acquire lock '%s': %s\n",
      lock_name,
      strerror(errno)
    );
    return 2;
  }

  /*
   * No command supplied: hold the lock until terminated.
   *
   * SIGTERM from PR_SET_PDEATHSIG terminates this process,
   * closing the socket and releasing the lock.
   */
  if (!shell_command && optind >= argc) {
    for (;;)
      pause();
  }

  /*
   * A command was supplied. Replace this process with it.
   * The lock descriptor remains open across exec.
   */
  if (shell_command)
    execl(shell, shell, "-c", shell_command, (char*)NULL);
  else
    execvp(argv[optind], &argv[optind]);

  int saved_errno = errno;

  fprintf(
    stderr,
    "slock: exec: %s: %s\n",
    (shell_command ? shell : argv[optind]),
    strerror(saved_errno)
  );

  close(fd);

  return saved_errno == ENOENT ? 127 : 126;
}
