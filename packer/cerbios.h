#pragma once
#include "bytes.h"

bool cerbios_unpack(const char *bios_path, const char *out_dir);
bool cerbios_pack(const char *dir, const char *out_path);
bool cerbios_mirror(const char *path, const char *flash_size);
