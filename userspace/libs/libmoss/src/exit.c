#include <stdlib.h>
#include <syscall.h>

void exit(int status) {
  sys_process_exit(status);
}
