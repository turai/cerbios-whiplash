#pragma once
/* gpu.dll internals (the API is api.h). */
#include <xboxkrnl/xboxkrnl.h>
#include "api.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

// log.c: a line to E:\Cerbios\gpu.log (and DbgPrint). %s %u %x, width digits.
void note(const char *text, ...);
