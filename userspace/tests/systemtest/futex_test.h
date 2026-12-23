#pragma once

// Check that threads sleep on and are woken through words in memory, without missing
// any changes, and that the clock is right. Returns zero, or the step that failed.
int futex_test(void);
