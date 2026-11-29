// Small static ARM helper for CMUs without a sha256sum applet.
// Keep the executable below startup_diagnostics.sh's 1 MiB tool limit.
#include "../runtime/sha256.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
const size_t report_cap = 1024 * 1024;
const size_t copy_cap = 131072;
const size_t max_reports = 64;
const size_t max_name = 64;

bool read_stable(int dir, const char *name, size_t cap, struct stat &st, char *body) {
  int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
  if (fd < 0) return false;
  bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 &&
            static_cast<unsigned long long>(st.st_size) <= cap;
  if (ok) {
    size_t size = static_cast<size_t>(st.st_size);
    for (size_t at = 0; at < size;) {
      ssize_t n = read(fd, body + at, size - at);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) { ok = false; break; }
      at += static_cast<size_t>(n);
    }
  }
  struct stat after;
  ok = ok && fstatat(dir, name, &after, AT_SYMLINK_NOFOLLOW) == 0 &&
       st.st_dev == after.st_dev && st.st_ino == after.st_ino && st.st_mode == after.st_mode &&
       st.st_size == after.st_size &&
       st.st_mtim.tv_sec == after.st_mtim.tv_sec && st.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
       st.st_ctim.tv_sec == after.st_ctim.tv_sec && st.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
  close(fd);
  return ok;
}

int name_order(const void *left, const void *right) {
  return strcmp(static_cast<const char *>(left), static_cast<const char *>(right));
}

bool archived_prefix_matches(int stage, const char *name, const struct stat &source, char *body) {
  if (source.st_size <= static_cast<off_t>(copy_cap)) return false;
  char staged_name[max_name + sizeof ".txt"];
  snprintf(staged_name, sizeof staged_name, "%s.txt", name);
  struct stat staged;
  char *prefix = body + report_cap;
  return read_stable(stage, staged_name, copy_cap, staged, prefix) &&
         staged.st_size == static_cast<off_t>(copy_cap) && memcmp(body, prefix, copy_cap) == 0;
}

// Reproduce the installed guard's mx5dr-reports-v1 wire format at SAVE.
// The guard hashes up to 1 MiB per report. Decline files beyond that bound,
// nonregular entries, or prefixes that differ from the bytes we archived.
bool sm_report_fingerprint(DIR *data, int stage, char **truncated, int count, char *body, char digest[65]) {
  char names[max_reports][max_name + 1];
  size_t found = 0;
  for (unsigned seen = 0;; ++seen) {
    if (seen >= 4096) return false;
    errno = 0;
    dirent *entry = readdir(data);
    if (!entry) {
      if (errno) return false;
      break;
    }
    size_t len = strlen(entry->d_name);
    if (len < 5 || len > max_name || strcmp(entry->d_name + len - 4, ".out")) continue;
    if (found >= max_reports) return false;
    memcpy(names[found++], entry->d_name, len + 1);
  }
  qsort(names, found, sizeof names[0], name_order);
  char list[sizeof "mx5dr-reports-v1\n" + max_reports * (max_name + 160 + 65)] = "mx5dr-reports-v1\n";
  size_t used = strlen(list);
  int matched = 0;
  for (size_t i = 0; i < found; ++i) {
    const char *name = names[i];
    struct stat st;
    if (!read_stable(dirfd(data), name, report_cap, st, body)) return false;
    for (int j = 0; j < count; ++j) {
      if (strcmp(name, truncated[j])) continue;
      if (!archived_prefix_matches(stage, name, st, body)) return false;
      ++matched;
      break;
    }
    char body_hash[65];
    mx5_sha256_bytes(body, static_cast<size_t>(st.st_size), body_hash);
    int n = snprintf(list + used, sizeof list - used, "%s\t%o %lld %llu %lld.%09ld %s\n",
                     name, static_cast<unsigned>(st.st_mode & S_IFMT), static_cast<long long>(st.st_size),
                     static_cast<unsigned long long>(st.st_ino), static_cast<long long>(st.st_mtim.tv_sec),
                     static_cast<long>(st.st_mtim.tv_nsec), body_hash);
    if (n < 0 || static_cast<size_t>(n) >= sizeof list - used) return false;
    used += static_cast<size_t>(n);
  }
  if (matched != count) return false;
  mx5_sha256_bytes(list, used, digest);
  return true;
}
}

int main(int argc, char **argv) {
  if (argc >= 5 && strcmp(argv[1], "--sm-report-fingerprint") == 0) {
    DIR *data = opendir(argv[2]);
    if (!data) return 1;
    int stage = open(argv[3], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    char *body = static_cast<char *>(malloc(report_cap + copy_cap));
    char digest[65];
    bool ok = stage >= 0 && body && sm_report_fingerprint(data, stage, argv + 4, argc - 4, body, digest);
    free(body);
    if (stage >= 0) close(stage);
    closedir(data);
    return !ok || printf("%s\n", digest) < 0 || fflush(stdout) ? 1 : 0;
  }
  if (argc != 2) {
    fprintf(stderr, "Usage: mx5dr-sha256 FILE\n");
    return 2;
  }
  char digest[65];
  if (!mx5_sha256_file(argv[1], digest)) {
    fprintf(stderr, "mx5dr-sha256: cannot read %s\n", argv[1]);
    return 1;
  }
  return printf("%s  %s\n", digest, argv[1]) < 0 || fflush(stdout) ? 1 : 0;
}
