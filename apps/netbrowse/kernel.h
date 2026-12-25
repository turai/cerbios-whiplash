#pragma once

int  netiso_list(char* out, unsigned cap);
bool netiso_mount(const char* name);
bool netiso_unmount();
void quick_reboot();
