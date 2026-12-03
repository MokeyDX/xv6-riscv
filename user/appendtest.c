#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "user/user.h"

#define BIG_SIZE 8192
#define SMALL_SIZE 16
#define BIG_COUNT 12
#define SMALL_COUNT 200
#define ROUNDS 3

// Keep record buffers off the small xv6 user stack.
static char record[BIG_SIZE];
static char check[BIG_SIZE];

// Read a complete record even if read returns fewer bytes than requested.
static int
read_exact(int fd, char *buf, int n)
{
  int total = 0;
  while (total < n) {
    int r = read(fd, buf + total, n - total);
    if (r <= 0)
      return -1;
    total += r;
  }
  return 0;
}

// Start two independent appenders and verify whole records in file order.
static int
run_case(char *label, char *path, int mixed, int round)
{
  int gate[2], fd, status1, status2;
  int expected = BIG_COUNT * BIG_SIZE +
                 (mixed ? SMALL_COUNT * SMALL_SIZE : BIG_COUNT * BIG_SIZE);
  struct stat st;

  // Give both children an empty file and a shared starting signal.
  fd = open(path, O_CREATE | O_TRUNC | O_WRONLY);
  if (fd < 0)
    return -1;
  close(fd);
  if (pipe(gate) < 0)
    return -1;

  for (int child = 0; child < 2; child++) {
    int pid = fork();
    if (pid < 0)
      return -1;
    if (pid == 0) {
      char signal;
      int size = child == 1 && mixed ? SMALL_SIZE : BIG_SIZE;
      int count = child == 1 && mixed ? SMALL_COUNT : BIG_COUNT;
      char fill = child == 0 ? 'A' : (mixed ? 's' : 'B');

      close(gate[1]);
      if (read(gate[0], &signal, 1) != 1)
        exit(1);
      close(gate[0]);

      // Each child owns a separate O_APPEND file descriptor.
      fd = open(path, O_WRONLY | O_APPEND);
      if (fd < 0)
        exit(1);
      memset(record, fill, size);
      for (int i = 0; i < count; i++) {
        if (write(fd, record, size) != size)
          exit(1);
      }
      close(fd);
      exit(0);
    }
  }

  close(gate[0]);
  if (write(gate[1], "go", 2) != 2)
    return -1;
  close(gate[1]);
  wait(&status1);
  wait(&status2);

  // Scan variable-length records to detect a split large append.
  int bad = status1 != 0 || status2 != 0;
  int seen_a = 0, seen_other = 0, offset = 0;
  if (stat(path, &st) < 0 || st.size != (uint64)expected)
    bad = 1;
  fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  while (offset < expected && !bad) {
    if (read_exact(fd, check, 1) < 0) {
      bad = 1;
      break;
    }
    char fill = check[0];
    int size;
    if (fill == 'A') {
      size = BIG_SIZE;
      seen_a++;
    } else if (fill == (mixed ? 's' : 'B')) {
      size = mixed ? SMALL_SIZE : BIG_SIZE;
      seen_other++;
    } else {
      bad = 1;
      break;
    }
    if (offset + size > expected ||
        read_exact(fd, check + 1, size - 1) < 0) {
      bad = 1;
      break;
    }
    for (int i = 1; i < size; i++) {
      if (check[i] != fill) {
        bad = 1;
        break;
      }
    }
    offset += size;
  }
  close(fd);
  unlink(path);

  if (seen_a != BIG_COUNT ||
      seen_other != (mixed ? SMALL_COUNT : BIG_COUNT) ||
      offset != expected)
    bad = 1;
  printf("%s round %d: %s (large=%d, other=%d, bytes=%d/%d)\n",
         label, round, bad ? "FAIL" : "PASS",
         seen_a, seen_other, offset, expected);
  return bad ? -1 : 0;
}

int
main(void)
{
  int failed = 0;

  // Multiple rounds make scheduler-dependent interleaving easier to observe.
  for (int round = 1; round <= ROUNDS; round++) {
    if (run_case("large-large", "app_ll", 0, round) < 0)
      failed = 1;
    if (run_case("large-small", "app_ls", 1, round) < 0)
      failed = 1;
  }
  exit(failed);
}
