#pragma once
#include "bytes.h"

bool module_install(Bytes *kernel, Bytes *overlay, u32 overlay_address, Bytes pe, u32 rom_address, Bytes *packed);
bool module_strip_stub(Bytes *overlay, u32 *original_init);
