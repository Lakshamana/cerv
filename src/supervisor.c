#include "cerv/supervisor.h"
#include "cerv/cerv.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

void supervisor_process_heartbeat(Cerv *s, int worker_index) {
  CervHeartbeat beat = {0};
  CervWorkerEntry *entry = &s->internal_workers[worker_index];
  int r = chan_recv(entry->heartbeat, &beat, sizeof(beat));
  if (r == -1) {
    return;
  }

  if (r == 0) {
    entry->alive = 0;
    return;
  }

  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t now_ms = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
  entry->last_heartbeat_ms = now_ms;
  entry->missed_heartbeat_count = 0;
}
