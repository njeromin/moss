#include <sched/run_queue.h>

#include <sync/spinlock.h>
#include <proc/task.h>

void run_queue_init(struct run_queue* rq) {
  spinlock_init(&rq->lock);
  rq->count = 0;
  rq->head = NULL;
  rq->tail = NULL;
}

void run_queue_push(struct run_queue* rq, struct task* task) {
  bool irq = spin_lock_irqsave(&rq->lock);
  task->run_next = NULL;
  if (rq->tail != NULL) {
    rq->tail->run_next = task;
  } else {
    rq->head = task;
  }
  rq->tail = task;
  ++rq->count;
  spin_unlock_irqrestore(&rq->lock, irq);
}

struct task* run_queue_pop(struct run_queue* rq) {
  bool irq = spin_lock_irqsave(&rq->lock);
  struct task* task = rq->head;
  if (task != NULL) {
    rq->head = task->run_next;
    if (rq->head == NULL) {
      rq->tail = NULL;
    }
    --rq->count;
  }
  spin_unlock_irqrestore(&rq->lock, irq);
  return task;
}
