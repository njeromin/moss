#pragma once

// Check that threads keep their own floating-point registers, however they are
// switched. Returns zero, or the step that failed.
int fp_test(void);
