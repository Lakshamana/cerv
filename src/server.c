#include "cerv/cerv.h"
#include "cerv/defs.h"
#include "cerv/process.h"
#include "cerv/request.h"
#include "cerv/router.h"
#include "cerv/supervisor.h"
#include "cerv/worker.h"
#include <asm-generic/errno-base.h>
#include <bits/types/struct_timeval.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CERV_EXITONERROR(msg, result, socket_d)                                     \
  do {                                                                         \
    const char *_m = (msg);                                                    \
    struct addrinfo *_r = (result);                                            \
    int _sd = (socket_d);                                                      \
                                                                               \
    fprintf(stderr, _m, errno);                                                \
    freeaddrinfo(_r);                                                          \
    close(_sd);                                                                \
    return CERV_DEF_RET_ERROR;                                                 \
  } while (0)

typedef struct {
  Cerv *s;
  int worker_index;
} CervWorkerCtx;

typedef struct {
  Cerv *s;
  int worker_index;
  CervUserWorkerVtable vtable;
} UserWorkerCtx;

// statics
static uint64_t now() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int sig_pipe_w_fd = -1;

static void cerv_worker_cb(void *ctx) {
  CervWorkerCtx *c = (CervWorkerCtx *)ctx;
  cerv_worker_main(c->s, c->worker_index);
}

Cerv *cerv_new(int port) {
  Cerv *s = calloc(1, sizeof(Cerv));
  CervRouter *r = cerv_router_new();
  s->workers = CERV_DEF_MIN_WORKERS;
  s->port = port;
  s->router = r;

  for (int i = 0; i < CERV_DEF_MAX_WORKERS; i++)
    s->user_workers[i].stop_w_fd = -1;

  return s;
}

static CervSharedRegion *supervisor_shm_alloc(int n_workers) {
  size_t n_slots = n_workers * CERV_DEF_MAX_FIBERS_PER_WORKER;
  size_t size = sizeof(CervSharedRegion) +
                n_workers * sizeof(CervWorkerStatus) + n_slots +
                n_slots * CERV_DEF_ARENA_SLOT_SIZE +
                n_slots * sizeof(CervFiberCheckpoint);

  void *base = mmap(NULL, size, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  CervSharedRegion *r = (CervSharedRegion *)base;
  uint8_t *cursor = (uint8_t *)base + sizeof(CervSharedRegion);

  // set base and size headers
  r->base = base;
  r->n_slots = n_slots;
  r->total_size = size;

  // set worker status list
  r->worker_status = (CervWorkerStatus *)cursor;
  cursor += n_workers * sizeof(CervWorkerStatus);

  // set free slots
  r->free_list = cursor;
  cursor += n_slots;

  // set checkpoints
  r->checkpoints = (CervFiberCheckpoint *)cursor;
  cursor += n_slots * sizeof(CervFiberCheckpoint);

  r->arena_slots = cursor;

  return r;
}

static void supervisor_shm_free(CervSharedRegion *region) {
  munmap(region, region->total_size);
}

static int fork_cerv_worker(Cerv *s, int worker_index) {
  CervWorkerEntry *entry = &s->internal_workers[worker_index];
  entry->worker_index = worker_index;

  Chan heartbeat = chan_open();
  if (!is_chan_ok(heartbeat)) {
    return CERV_DEF_RET_ERROR;
  }

  Chan queue = chan_open();
  if (!is_chan_ok(queue)) {
    chan_close(heartbeat);
    return CERV_DEF_RET_ERROR;
  }

  entry->work_queue = queue;
  entry->heartbeat = heartbeat;
  entry->last_heartbeat_ms = 0;
  entry->alive = 1;
  entry->active_jobs = 0;

  Process spawned = spawn(
      &(CervWorkerCtx){.s = s, .worker_index = worker_index}, cerv_worker_cb);
  if (!is_process_ok(&spawned)) {
    chan_close(heartbeat);
    chan_close(queue);
    entry->alive = 0;
    return CERV_DEF_RET_ERROR;
  }

  // supervisor doesn't read work queue (it writes to it)
  close(entry->work_queue.r_fd);
  entry->work_queue.r_fd = -1;

  // supervisor doesn't write heartbeat (it reads to it)
  close(entry->heartbeat.w_fd);
  entry->heartbeat.w_fd = -1;

  entry->worker_pid = spawned.pid;

  return CERV_DEF_RET_OK;
}

static int get_max_fd(int *fds, ...) {
  va_list args;
  va_start(args, fds);

  int max = *fds;
  int *fd;

  while ((fd = va_arg(args, int *)) != NULL) {
    if (*fd > max)
      max = *fd;
  }

  va_end(args);
  return max;
}

static int get_max_heartbeat_fd(Cerv *s) {
  int max_hb_fd = s->internal_workers[0].heartbeat.r_fd;
  for (int i = 1; i < s->workers; i++) {
    int hb = s->internal_workers[i].heartbeat.r_fd;
    if (hb > max_hb_fd)
      max_hb_fd = hb;
  }

  return max_hb_fd;
}

static void supervisor_sigchld_handler(int sig) {
  write(sig_pipe_w_fd, &(uint8_t){1}, 1);
}

static uint64_t get_free_slot_idx(CervSharedRegion *shm) {
  for (int i = 0; i < shm->n_slots; i++) {
    if (shm->free_list[i] == 0) {
      return i;
    }
  }

  return -1;
}

static CervWorkerEntry *supervisor_pick_worker(Cerv *s) {
  CervWorkerEntry *best = NULL;
  for (int i = 0; i < s->workers; i++) {
    CervWorkerEntry *w = &s->internal_workers[i];

    // filter out dead or quarantined workers
    if (!w->alive ||
        w->missed_heartbeat_count >= CERV_DEF_WORKER_QUARANTINE_MISSES) {
      continue;
    }

    if (best == NULL || w->active_jobs < best->active_jobs) {
      best = w;
    }
  }

  return best;
}

static void supervisor_accept_and_enqueue(Cerv *s, int socket_d) {
  int clfd;
  if ((clfd = accept(socket_d, NULL, NULL)) < 0) {
    fprintf(stderr, "could not accept request: %d", errno);
    return;
  }

  // 1. search for first free slot
  uint64_t slot_idx;
  if ((slot_idx = get_free_slot_idx(s->s_region)) == (uint64_t)-1) {
    close(clfd);
    return;
  }

  // 2. claim it
  s->s_region->free_list[slot_idx] = (uint8_t){1};

  // 3. recv loop bytes into shm region
  uint8_t *slot =
      s->s_region->arena_slots + slot_idx * CERV_DEF_ARENA_SLOT_SIZE;

  int n_bytes;
  int done = 0;
  size_t buf_s = 0;
  size_t remaining = CERV_DEF_READ_CHUNK;
  do {
    n_bytes = recv(clfd, slot + buf_s, remaining, 0);
    if (n_bytes < 1) {
      if (n_bytes == -1 && errno == EINTR)
        continue;
      s->s_region->free_list[slot_idx] = 0;
      close(clfd);
      return;
    }
    buf_s += n_bytes;
    check_done((char *)slot, buf_s, &done);

    if (done || buf_s >= CERV_DEF_ARENA_SLOT_SIZE)
      break;

    remaining = CERV_DEF_READ_CHUNK < CERV_DEF_ARENA_SLOT_SIZE - buf_s
                    ? CERV_DEF_READ_CHUNK
                    : CERV_DEF_ARENA_SLOT_SIZE - buf_s;
  } while (n_bytes > 0);

  // 4. pick a worker
  CervWorkerEntry *worker = NULL;
  if ((worker = supervisor_pick_worker(s)) == NULL) {
    s->s_region->free_list[slot_idx] = 0;
    close(clfd);
    return;
  }

  // 5. send job packet into worker work_queue
  CervJobPacket packet = {
      .is_resume = 0, .len = buf_s, .job_id = 0, .slot_index = slot_idx};

  CervJobEntry job_entry = {.slot_index = slot_idx,
                            .job_id = 0,
                            .retry_count = 0,
                            .clfd = clfd,
                            .active = 1,
                            .len = buf_s,
                            .worker_pid = worker->worker_pid};
  s->pending_jobs[slot_idx] = job_entry;

  // 6. send work to worker queue channel
  chan_send(worker->work_queue, &packet, sizeof(packet));
  worker->active_jobs++;
}

static CervWorkerEntry *get_worker_by_pid(Cerv *s, int pid) {
  for (int i = 0; i < s->workers; i++) {
    CervWorkerEntry *w = &s->internal_workers[i];
    if (w->worker_pid == pid) {
      return w;
    }
  }

  return NULL;
}

static void reject_job(Cerv *s, CervJobEntry *job) {
  close(job->clfd);
  job->active = 0;

  // free slot
  s->s_region->free_list[job->slot_index] = 0;
}

static void requeue_job(Cerv *s, CervJobEntry *job) {
  uint64_t slot_idx;
  if ((slot_idx = get_free_slot_idx(s->s_region)) == (uint64_t)-1) {
    close(job->clfd);
    job->active = 0;
    return;
  }

  s->s_region->free_list[slot_idx] = (uint8_t){1};

  CervWorkerEntry *worker = NULL;
  if ((worker = supervisor_pick_worker(s)) == NULL) {
    reject_job(s, job);
    return;
  }

  CervJobPacket packet = {
      .is_resume = 1, .len = job->len, .job_id = 0, .slot_index = slot_idx};

  chan_send(worker->work_queue, &packet, sizeof(packet));

  // update job descriptors
  job->retry_count++;
  job->worker_pid = worker->worker_pid;

  // update worker active_jobs
  // it should be a "veteran" worker, i.e.,
  // a worker that was already in the pool, rather than the new one
  worker->active_jobs++;
}

static void supervisor_reap_and_recover(Cerv *s) {
  int res;
  // EAGAIN = EWOULDBLOCK for most unix based systems
  // drain the pipe first
  while ((res = read(s->sig_pipe.r_fd, &(uint8_t){1}, 1)) > 0 &&
         errno == EAGAIN) {
  }

  // iterate through all dead workers and decide whether rejecting the request
  // or retrying request job
  pid_t dead_pid;
  while ((dead_pid = waitpid(-1, NULL, WNOHANG)) > 0) {
    // find worker
    CervWorkerEntry *we;
    if ((we = get_worker_by_pid(s, dead_pid)) == NULL) {
      continue;
    }

    // reap
    we->alive = 0;
    close(we->work_queue.w_fd);
    close(we->heartbeat.r_fd);
    we->work_queue.w_fd = -1;
    we->heartbeat.r_fd = -1;

    // recover
    for (int i = 0; i < CERV_DEF_MAX_PENDING_JOBS; i++) {
      CervJobEntry *j = &s->pending_jobs[i];
      if (j->active == 1 && j->worker_pid == dead_pid) {
        if (j->retry_count >= CERV_DEF_JOB_MAX_RETRIES) {
          reject_job(s, j);
        } else {
          requeue_job(s, j);
        }
      }
    }
  }
}

static void dispatch_response(Cerv *s) {
  // retrieve packet
  CervResponsePacket packet = {0};
  int recvd = chan_recv(s->response_pipe, &packet, sizeof(packet));
  if (recvd < 1) {
    return;
  }

  // read response bytes from slot
  char *p_bytes = (char *)s->s_region->arena_slots +
                  packet.slot_index * CERV_DEF_ARENA_SLOT_SIZE;

  CervJobEntry *job = &s->pending_jobs[packet.slot_index];
  send(job->clfd, p_bytes, packet.len, 0);

  // decrement worker active jobs count
  // this will be done to avoid CoW that could happen
  // if we did the same on each worker - this is our source of truth
  CervWorkerEntry *we = get_worker_by_pid(s, job->worker_pid);
  we->active_jobs--;

  // job cleanup
  close(job->clfd);
  s->s_region->free_list[packet.slot_index] = 1;
  *job = (CervJobEntry){0};
}

/*
 * Pre-fork supervisor. This will fork() `s->workers` worth stateless to process
incoming requests.
 *
 * The bootstrap flow consists of a few steps:
 * 1. socket setup flow (getaddrinfo, socket, bind, listen)
 * 2. shared memory allocation: this creates a shared memory region, where all
      the forked workers share the same physical pages as the parent supervisor
process
 * 3. Call user-defined bootstrap function: at this point no workers where
      forked yet,
 * so use this as a hook to define file descriptors to whatever external data
 * source you need. For example, you may define a struct to be passed via
s->deps (void*):
 *
   // 1. Concrete deps struct
   typedef struct {
       Conn *db;
   } MyDeps;

   // 2. Handler that casts deps and uses it
   typedef struct {
       CervHandler vtable;
   } UsersHandler;

   void users_handle(void* self, CervRequest* req, CervResponse* res, void*
deps) { MyDeps* d = (MyDeps*)deps;

       DBResult* r = DBexec(d->db, "SELECT count(*) FROM users");
       // ... build response from r ...
       DBclear(r);

       cerv_response_set_status(res, 200);
       cerv_response_set_body(res, "ok");
   }

   static UsersHandler users_h = { .vtable = { users_handle, NULL } };

   // 3. Bootstrap: called before workers are forked
   void my_bootstrap(Cerv *s) {
       MyDeps *d = calloc(1, sizeof(MyDeps));
       d->db = connectdb("host=localhost dbname=myapp");
       s->deps = d;   // workers inherit this via fork()
   }

   // 4. Teardown: called after all workers exit
   void my_teardown(Cerv *s) {
       MyDeps *d = s->deps;
       DBfinish(d->db);
       free(d);
   }
 *
 * the idea behind this is that `MyDeps` is opaque to Cerv, it doesn't need to
know
 * the specific type, but user-defined handlers should know how to `(void*)
deps`
 * into a concrete struct.
 */
int cerv_run(Cerv *s, CervBootstrapFn bootstrap, CervTeardownFn teardown) {
  // 1. socket setup
  int status, socket_d;
  struct addrinfo hint;
  struct addrinfo *result;

  memset(&hint, 0, sizeof(hint));
  hint.ai_family = AF_UNSPEC;
  hint.ai_socktype = SOCK_STREAM;
  hint.ai_flags = AI_PASSIVE;

  char port_str[6];
  snprintf(port_str, sizeof(port_str), "%d", s->port);
  if ((status = getaddrinfo(NULL, port_str, &hint, &result)) != 0) {
    fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(status));
    return CERV_DEF_RET_ERROR;
  }

  socket_d =
      socket(result->ai_family, result->ai_socktype, result->ai_protocol);
  if (socket_d == -1) {
    CERV_EXITONERROR("error allocating socket: %d", result, socket_d);
  }

  int opt = 1;
  setsockopt(socket_d, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  if ((bind(socket_d, result->ai_addr, result->ai_addrlen)) != 0) {
    CERV_EXITONERROR("error binding to socket err: %d\n", result, socket_d);
  }

  if (listen(socket_d, CERV_DEF_MAX_BACKLOG) == -1) {
    fprintf(stderr, "error listening to the port=%d: %d", s->port, errno);
    return CERV_DEF_RET_ERROR;
  }

  // 2. allocate shared memory
  s->s_region = supervisor_shm_alloc(s->workers);

  // 3. call bootstrap hook
  bootstrap(s);

  // 4. fork cerv-space workers
  uint64_t now_ms = now();
  for (int i = 0; i < s->workers; i++) {
    if (fork_cerv_worker(s, i) == CERV_DEF_RET_OK) {
      s->internal_workers[i].last_heartbeat_ms = now_ms;
    }
  }

  // 5. Create the response channel
  s->response_pipe = chan_open();
  if (!is_chan_ok(s->response_pipe)) {
    CERV_EXITONERROR("error opening response chan, err: %d\n", result, socket_d);
  }

  // 6. setup self-pipe SIGCHLD
  struct sigaction act;
  s->sig_pipe = chan_open();
  chan_set_noblock(s->sig_pipe);
  if (!is_chan_ok(s->sig_pipe)) {
    CERV_EXITONERROR("error opening sig_pipe chan, err: %d\n", result, socket_d);
  }
  sig_pipe_w_fd = s->sig_pipe.w_fd;

  act.sa_restorer = NULL;
  act.sa_handler = supervisor_sigchld_handler;
  sigaction(SIGCHLD, &act, NULL);

  // 7. Supervisor event loop
  fd_set rfds;
  while (1) {
    // define fd sets
    FD_ZERO(&rfds);
    FD_SET(socket_d, &rfds);
    FD_SET(s->response_pipe.r_fd, &rfds);
    FD_SET(s->sig_pipe.r_fd, &rfds);
    for (int i = 0; i < s->workers; i++) {
      FD_SET(s->internal_workers[i].heartbeat.r_fd, &rfds);
    }

    // get MAX nfds bit
    int max_hearbeats = get_max_heartbeat_fd(s);
    int nfds = get_max_fd(&socket_d, &s->response_pipe.r_fd, &s->sig_pipe.r_fd,
                          &max_hearbeats, NULL) +
               1;

    // select
    struct timeval timeout = {.tv_sec = 2};
    int n = select(nfds, &rfds, NULL, NULL, &timeout);
    if (n < 0) {
      // if no chan yielded, go on
      if (errno == EINTR) {
        continue;
      } else {
        // teardown
        break;
      }
    } else if (n == 0) {
      // check for heartbeat staleness
      uint64_t now_ms = now();
      for (int i = 0; i < s->workers; i++) {
        CervWorkerEntry *w = &s->internal_workers[i];
        if (now_ms - w->last_heartbeat_ms >= CERV_DEF_HEARTBEAT_TIMEOUT_MS) {
          w->missed_heartbeat_count++;
        }
      }
    } else {
      // 7.1 check readable socket_d
      if (FD_ISSET(socket_d, &rfds)) {
        supervisor_accept_and_enqueue(s, socket_d);
      }

      // 7.2 check dead workers
      if (FD_ISSET(s->sig_pipe.r_fd, &rfds)) {
        supervisor_reap_and_recover(s);
      }

      if (FD_ISSET(s->response_pipe.r_fd, &rfds)) {
        // worker has responded, dispatch
        dispatch_response(s);
      }
    }
  }

  // TODO: implement teardown flow
  freeaddrinfo(result);
  close(socket_d);
  supervisor_shm_free(s->s_region);

  return CERV_DEF_RET_OK;
}

///
/// User-space worker implementation
///

/* this is the wrapper for user-space worker callback, here we handle user-space
 * specific lifecycle hooks.
 *
 * This function runs under user-space workers process
 */
static void user_worker_cb(void *c, Chan ready, Chan stop) {
  UserWorkerCtx *ctx = (UserWorkerCtx *)c;

  // call init hook
  ctx->vtable.init();

  // send 1 byte for ready channel
  if ((chan_send(ready, &(uint8_t){1}, 1)) == 0) {
    // ready byte never sent
    _exit(1);
    return;
  }

  // call run hook - pass stop_r_fd so users know when calling return
  ctx->vtable.run(stop.r_fd);

  // call teardown hook
  ctx->vtable.teardown();

  _exit(0);
}

static int fork_user_worker(Cerv *s, int index, CervUserWorkerVtable vtable) {
  CervUserWorkerEntry *entry = &s->user_workers[index];

  Process p = supervise(
      &(UserWorkerCtx){.s = s, .worker_index = index, .vtable = vtable},
      user_worker_cb);
  if (!is_process_ok(&p)) {
    return CERV_DEF_RET_ERROR;
  }

  entry->alive = 1;
  entry->pid = p.pid;
  entry->vtable = vtable;
  entry->stop_w_fd = p.stop_w_fd;

  return CERV_DEF_RET_OK;
}

int cerv_supervise(Cerv *s, CervWorkerConfig cfg) {
  for (int i = 0; i < cfg.count; i++) {
    if (fork_user_worker(s, i, cfg.vtable) == CERV_DEF_RET_ERROR) {
      return CERV_DEF_RET_ERROR;
    }
  }
  return CERV_DEF_RET_OK;
}
