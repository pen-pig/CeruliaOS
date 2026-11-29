#pragma once
#include <stdlib.h>

/* Keep upstream invariants enabled in this freestanding build. */
#define assert(expr) ((expr) ? (void)0 : abort())
