#pragma once

#include <stddef.h>
#include <sync/spinlock.h>

struct task;

// Tasks which are ready to run, oldest first. They are linked through the tasks
// themselves, so that queueing one cannot fail. A task is in at most one queue.
struct run_queue {
  struct spinlock lock;
  size_t count;
  struct task* head;
  struct task* tail;
};

void run_queue_init(struct run_queue* rq);

void run_queue_push(struct run_queue* rq, struct task* task);

// Returns NULL if the queue is empty.
struct task* run_queue_pop(struct run_queue* rq);
