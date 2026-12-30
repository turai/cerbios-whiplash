#pragma once
/* runtime.c: memory for a change that has begun, which must not end halfway because
 * there is none left. malloc() only takes from it while it is open. */
#include <stdbool.h>
#include <stddef.h>

bool reserve_memory(size_t bytes);  // before a change; false: there is not that much
void reserve_open(bool on);
void reserve_free(void);
