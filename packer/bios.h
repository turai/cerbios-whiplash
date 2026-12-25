#pragma once
#include "bytes.h"

bool bios_unpack(const char *bios_path, const char *mcpx_path, const char *out_dir);
bool bios_keys(const char *bios_path, const char *mcpx_path);
bool lzx_extract(const char *path, size_t offset, size_t size, const char *out_path);
