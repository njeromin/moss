#include "iova.h"

#include <stddef.h>

static bool fits(const struct iova_space* space, uint64_t start,
                 uint64_t size) {
  return start <= space->last && size - 1 <= space->last - start;
}

void iova_reserve(struct iova_space* space, struct iova_range* range) {
  struct iova_range** link = &space->head;
  while (*link != NULL && (*link)->start < range->start) {
    link = &(*link)->next;
  }
  range->next = *link;
  *link = range;
}

bool iova_alloc(struct iova_space* space, uint64_t size, uint64_t alignment,
                struct iova_range* range) {
  uint64_t start = alignment;
  struct iova_range** link = &space->head;
  for (; *link != NULL; link = &(*link)->next) {
    if (!fits(space, start, size)) {
      return false;
    }
    if (start + (size - 1) < (*link)->start) {
      break;
    }
    if ((*link)->last >= start) {
      uint64_t base = (*link)->last & ~(alignment - 1);
      if (base > UINT64_MAX - alignment) {
        return false;
      }
      start = base + alignment;
    }
  }
  if (!fits(space, start, size)) {
    return false;
  }
  range->start = start;
  range->last = start + (size - 1);
  range->next = *link;
  *link = range;
  return true;
}

void iova_release(struct iova_space* space, struct iova_range* range) {
  for (struct iova_range** link = &space->head; *link != NULL;
       link = &(*link)->next) {
    if (*link == range) {
      *link = range->next;
      range->next = NULL;
      return;
    }
  }
}
