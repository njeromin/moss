#pragma once

#include <stddef.h>

// Memory for any type, aligned to 16 bytes. These can be used by several threads.

// Returns NULL if there is not enough memory. A size of zero gives a pointer which
// can only be freed.
void* malloc(size_t size);
// Memory for an array, filled with zeroes. Returns NULL if its size overflows.
void* calloc(size_t count, size_t size);
// Change the size of an allocation, which may move it. The contents stay the same up
// to the smaller size. Returns NULL if there is not enough memory, and leaves the
// allocation as it was. Making it smaller always works. NULL allocates memory, and
// a size of zero works as for malloc. Checks the pointer as free does.
void* realloc(void* pointer, size_t size);
// Does nothing with NULL. Ends the process if it notices that the pointer was not
// allocated, was freed before, or that memory next to it was overwritten.
void free(void* pointer);

// End this process, with all of its threads. Returning from main does the same.
// A thread which should end alone uses sys_exit.
_Noreturn void exit(int status);
