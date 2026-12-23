#pragma once

// How systemtest controls the program which it starts and destroys.

#define TESTCHILD_SLOT_CONTROL 10

// The test sends one of these followed by a byte, and the program sends it back
// once it is about to do as asked. The next byte seeds TESTCHILD_FUZZ. The channel
// closes when the process has ended.
//
// The exit status is not that of a thread which exits before others.
#define TESTCHILD_STATUS (-42)
#define TESTCHILD_STATUS_EARLY 7

enum testchild_action {
  TESTCHILD_EXIT,
  // The main thread exits first, and another sends the reply.
  TESTCHILD_EXIT_THREADS,
  // These end other threads which are busy or asleep. The first does so by returning
  // from main, and the second from another thread.
  TESTCHILD_EXIT_ALL,
  TESTCHILD_EXIT_ALL_THREAD,
  TESTCHILD_CRASH,
  TESTCHILD_CRASH_THREADS,
  // Make random system calls, many with bad pointers, and then exit.
  TESTCHILD_FUZZ,
  // Allocate as much memory as possible, reply with 1 MiB of it, and exit after
  // the next message.
  TESTCHILD_HOARD,
  // Use up all memory, and then wake many threads at once.
  TESTCHILD_EXHAUST,
  // These do not end by themselves.
  TESTCHILD_SPIN,
  TESTCHILD_SLEEP,
  TESTCHILD_THREADS,
  // Threads which keep moving between CPUs.
  TESTCHILD_MIGRATE,
  TESTCHILD_ACTION_COUNT,
};
