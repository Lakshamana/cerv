#include "cerv/worker.h"
#include "cerv/arena.h"
#include "cerv/cerv.h"
#include "cerv/defs.h"
#include "cerv/supervisor.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

void cerv_worker_main(Cerv *s, int worker_index) {
  CervWorkerEntry *we = &s->internal_workers[worker_index];
  close(we->work_queue.w_fd);
  close(we->heartbeat.r_fd);

  while (1) {
    CervJobPacket packet = {0};
    if (chan_recv(we->work_queue, &packet, sizeof(packet)) == 0) {
      // if worker received EOF, that could be shutdown
      return;
    }

    Arena *arena = arena_new(CERV_DEF_ARENA_DEFAULT_SIZE);
    Allocator a = arena_allocator(arena);

    char *slot = (char *)s->s_region->arena_slots +
                 packet.slot_index * CERV_DEF_ARENA_SLOT_SIZE;
    CervRequest *req = parse_req(slot, packet.len, a);

    if (req == NULL) {
      fprintf(stderr, "malformed request\n");
      arena_destroy(arena);
      continue;
    }

    CervResponse *res = cerv_response_new(a);

    CervHandler *handler = cerv_router_match(s->router, req->method, req->path);
    if (handler != NULL) {
      handler->handle(handler, req, res);
    } else {
      cerv_response_set_status(res, 404);
      cerv_response_set_body(res, "");
    }

    char *outbuf = cerv_response_serialize(res);
    int len = strlen(outbuf);

    // retrieve job
    CervJobEntry* job = &s->pending_jobs[packet.slot_index];

    // rewrite slot with actual response data
    memcpy(slot, outbuf, len);

    // send response packet metadata
    CervResponsePacket r = {.job_id=job->job_id, .len=len, .slot_index=job->slot_index};
    chan_send(s->response_pipe, &r, sizeof(r));

    we->active_jobs--;
    arena_destroy(arena);
  }
}
