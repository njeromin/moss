#pragma once

// Check that threads only run on the CPUs which they are allowed to, whatever they
// are doing when that changes. Returns zero, or the failed step.
int affinity_test(void);
