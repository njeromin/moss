#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <memory/user_space.h>

// Access memory through addresses given by a process, which may be anything. The
// kernel must not use such addresses directly. These fail if any of the memory is
// not mapped for the process with the access needed, possibly after copying the
// start. Device memory is refused. Other threads may change the memory meanwhile.

bool copy_from_user(struct user_space* space, void* out, virt_addr_t user,
                    size_t size);
bool copy_to_user(struct user_space* space, virt_addr_t user, const void* data,
                  size_t size);

// Read an aligned word at once, so that it is one which another thread stored.
bool load_user_word(struct user_space* space, virt_addr_t user, uint32_t* out);

// Whether copy_to_user would succeed, unless another thread unmaps the memory.
bool user_is_writable(struct user_space* space, virt_addr_t user, size_t size);
