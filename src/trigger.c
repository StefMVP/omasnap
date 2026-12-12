/* Zero-dependency sub-millisecond client for the resident omasnap daemon.
 * Connects to $XDG_RUNTIME_DIR/omasnap/daemon.sock, sends NUL-delimited argv,
 * and waits for the daemon's single-byte acknowledgement. Falls back seamlessly
 * to execvp("omasnap", argv) with NVIDIA GLX pre-init disabled if no daemon is
 * running. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int write_all(int fd, const void *buf, size_t len) {
  const unsigned char *p = (const unsigned char *)buf;
  while (len > 0) {
    ssize_t n = write(fd, p, len);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    p += (size_t)n;
    len -= (size_t)n;
  }
  return 0;
}

static int fallback_exec(char **argv) {
  unsetenv("__GLX_VENDOR_LIBRARY_NAME");
  /* Prefer sibling `omasnap` next to this trigger binary if present. */
  char self[4096];
  ssize_t len = readlink("/proc/self/exe", self, sizeof(self) - 1);
  if (len > 0) {
    self[len] = '\0';
    char *slash = strrchr(self, '/');
    if (slash && (size_t)(slash - self) + sizeof("/omasnap") < sizeof(self)) {
      strcpy(slash + 1, "omasnap");
      if (access(self, X_OK) == 0) {
        argv[0] = self;
        execv(self, argv);
      }
    }
  }
  argv[0] = (char *)"omasnap";
  execvp("omasnap", argv);
  perror("omasnap-trigger: exec omasnap failed");
  return 1;
}

int main(int argc, char **argv) {
  const char *runtime = getenv("XDG_RUNTIME_DIR");
  char path[108];
  int n;
  if (runtime && runtime[0] != '\0')
    n = snprintf(path, sizeof(path), "%s/omasnap/daemon.sock", runtime);
  else
    n = snprintf(path, sizeof(path), "/tmp/omasnap-%u/daemon.sock",
                 (unsigned)getuid());
  if (n <= 0 || (size_t)n >= sizeof(path))
    return fallback_exec(argv);

  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return fallback_exec(argv);

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, path, (size_t)n + 1);

  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return fallback_exec(argv);
  }

  /* Frame format: 4-byte uint32 little-endian payload length, then
   * NUL-delimited strings. Optional header env tokens prefixed with '\x01'. */
  size_t total = 0;
  const char *prof = getenv("OMASNAP_PROFILE_STARTUP");
  const int send_prof = prof && prof[0] != '\0' && strcmp(prof, "0") != 0;
  const char *shot_dir = getenv("OMASNAP_SCREENSHOT_DIR");
  if (!shot_dir || !shot_dir[0])
    shot_dir = getenv("OMARCHY_SCREENSHOT_DIR");

  char prof_tok[] = "\x01PROFILE=1";
  if (send_prof)
    total += sizeof(prof_tok);

  char dir_tok[4096];
  size_t dir_tok_len = 0;
  if (shot_dir && shot_dir[0]) {
    int dn = snprintf(dir_tok, sizeof(dir_tok), "\x01SHOT_DIR=%s", shot_dir);
    if (dn > 0 && (size_t)dn < sizeof(dir_tok)) {
      dir_tok_len = (size_t)dn + 1;
      total += dir_tok_len;
    }
  }

  for (int i = 1; i < argc; ++i)
    total += strlen(argv[i]) + 1;

  uint32_t payload_len = (uint32_t)total;
  if (write_all(fd, &payload_len, sizeof(payload_len)) != 0) {
    close(fd);
    return fallback_exec(argv);
  }
  if (send_prof && write_all(fd, prof_tok, sizeof(prof_tok)) != 0) {
    close(fd);
    return fallback_exec(argv);
  }
  if (dir_tok_len > 0 && write_all(fd, dir_tok, dir_tok_len) != 0) {
    close(fd);
    return fallback_exec(argv);
  }
  for (int i = 1; i < argc; ++i) {
    if (write_all(fd, argv[i], strlen(argv[i]) + 1) != 0) {
      close(fd);
      return fallback_exec(argv);
    }
  }

  /* Wait for daemon reply: '0' = success, '1' = error, 'F' = fallback to cold. */
  char reply = 'F';
  ssize_t r;
  do {
    r = read(fd, &reply, 1);
  } while (r < 0 && errno == EINTR);
  close(fd);

  if (r == 1 && reply == '0')
    return 0;
  if (r == 1 && reply == '1')
    return 1;
  return fallback_exec(argv);
}
