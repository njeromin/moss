#pragma once

#include <stddef.h>
#include <common/syscall.h>

int sys_debug_log(const char* text, size_t length);
