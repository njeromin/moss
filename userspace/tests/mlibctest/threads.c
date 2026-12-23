#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "check.h"

#define THREAD_COUNT 8
#define ROUND_COUNT 2000
#define LARGE_STACK ((size_t)4 << 20)

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static size_t counter;
static size_t turn;
static _Thread_local size_t local = 42;

static void* work(void* argument) {
  size_t index = (size_t)argument;
  CHECK(local == 42);
  double sum = 0;
  for (size_t i = 0; i < ROUND_COUNT; i++) {
    local++;
    sum += sqrt((double)index);
    char* memory = malloc(1 + (i * 37 + index) % 3000);
    CHECK(memory != NULL);
    memory[0] = (char)index;
    pthread_mutex_lock(&mutex);
    size_t seen = counter;
    CHECK(memory[0] == (char)index);
    counter = seen + 1;
    pthread_mutex_unlock(&mutex);
    free(memory);
  }
  CHECK(local == 42 + ROUND_COUNT);
  CHECK(fabs(sum - ROUND_COUNT * sqrt((double)index)) < 1e-6);

  // Finish in order.
  pthread_mutex_lock(&mutex);
  while (turn != index) {
    pthread_cond_wait(&cond, &mutex);
  }
  turn++;
  pthread_cond_broadcast(&cond);
  pthread_mutex_unlock(&mutex);
  return (void*)(index * 2);
}

static void* wait_for_end(void* argument) {
  pthread_mutex_lock(&mutex);
  while (turn != 0) {
    pthread_cond_wait(&cond, &mutex);
  }
  pthread_mutex_unlock(&mutex);
  return argument;
}

// Start threads until there is no memory for more.
static void test_too_many(void) {
  static pthread_t threads[4096];
  size_t count = 0;
  pthread_attr_t large;
  CHECK(pthread_attr_init(&large) == 0);
  CHECK(pthread_attr_setstacksize(&large, LARGE_STACK) == 0);
  while (count < 4096 &&
         pthread_create(&threads[count], &large, wait_for_end, NULL) == 0) {
    count++;
  }
  CHECK(count > 50 && count < 4096);
  pthread_mutex_lock(&mutex);
  turn = 0;
  pthread_cond_broadcast(&cond);
  pthread_mutex_unlock(&mutex);
  for (size_t i = 0; i < count; i++) {
    CHECK(pthread_join(threads[i], NULL) == 0);
  }
}

static void* exit_early(void* argument) { pthread_exit(argument); }

void test_threads(void) {
  pthread_t threads[THREAD_COUNT];
  for (size_t i = 0; i < THREAD_COUNT; i++) {
    CHECK(pthread_create(&threads[i], NULL, work, (void*)i) == 0);
  }
  for (size_t i = 0; i < THREAD_COUNT; i++) {
    void* result;
    CHECK(pthread_join(threads[i], &result) == 0);
    CHECK(result == (void*)(i * 2));
  }
  CHECK(counter == THREAD_COUNT * ROUND_COUNT);
  CHECK(local == 42);

  test_too_many();

  // Many threads, one after the other. Their stacks are more than the machine has.
  pthread_attr_t large;
  CHECK(pthread_attr_init(&large) == 0);
  CHECK(pthread_attr_setstacksize(&large, LARGE_STACK) == 0);
  for (size_t i = 0; i < 300; i++) {
    void* result;
    CHECK(pthread_create(&threads[0], &large, exit_early, (void*)i) == 0);
    CHECK(pthread_join(threads[0], &result) == 0 && result == (void*)i);
  }

  struct timespec deadline;
  CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_nsec += 20 * 1000 * 1000;
  if (deadline.tv_nsec >= 1000000000) {
    deadline.tv_nsec -= 1000000000;
    deadline.tv_sec++;
  }
  pthread_mutex_lock(&mutex);
  CHECK(pthread_cond_timedwait(&cond, &mutex, &deadline) == ETIMEDOUT);
  pthread_mutex_unlock(&mutex);
}
