#include <common/memory.h>
#include <stddef.h>
#include <stdint.h>

// Compilers may call these even in freestanding code, such as to initialise a struct,
// and do so more when optimising. The kernel itself uses common/memory.h.

void* memset(void* dest, int value, size_t size);
void* memcpy(void* restrict dest, const void* restrict src, size_t size);
void* memmove(void* dest, const void* src, size_t size);
int memcmp(const void* left, const void* right, size_t size);

void* memset(void* dest, int value, size_t size) {
  memory_set(dest, (uint8_t)value, size);
  return dest;
}

void* memcpy(void* restrict dest, const void* restrict src, size_t size) {
  memory_copy(dest, src, size);
  return dest;
}

void* memmove(void* dest, const void* src, size_t size) {
  // This allows overlapping memory too.
  memory_copy(dest, src, size);
  return dest;
}

int memcmp(const void* left, const void* right, size_t size) {
  const uint8_t* a = left;
  const uint8_t* b = right;
  for (size_t i = 0; i < size; i++) {
    if (a[i] != b[i]) {
      return a[i] < b[i] ? -1 : 1;
    }
  }
  return 0;
}
