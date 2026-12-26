#pragma once
#include "types.h"

// Same as UpdateSystem_INTC(), but when the guest is spinning in a loop that only waits for
// something to change, also moves the guest time to the next scheduled event in one step.
// Returns != 0 when the context (pc included) must be reloaded.
int DYNACALL idle_updateSystem();
// Must be called when the block map is emptied
void idle_reset();
