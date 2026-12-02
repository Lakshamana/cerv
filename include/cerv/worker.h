#ifndef CERV_WORKER_H
#define CERV_WORKER_H

#include <stdint.h>
#include <unistd.h>

typedef struct {
  void (*init)    ();
  void (*run)     (int stop_r_fd);
  void (*teardown)();
} CervUserWorkerVtable;

typedef struct {
  int                  count;
  CervUserWorkerVtable vtable;
} CervWorkerConfig;

typedef struct {
  int      busy_count;
  int      idle_count;
  int      queue_depth;
  pid_t    worker_pid;
  uint64_t timestamp_ms;
} CervHeartbeat;

#endif // !CERV_WORKER_H
