// fatfsd: see fatfsd.h. Names and paths.
//
// The Xbox's names are plain bytes. Its programs show them as Latin-1, but a
// name sent by FTP usually comes as UTF-8. FatFs is given UTF-8, so:
// - to FatFs: a byte above 127 that is part of valid UTF-8 is left alone, any
//   other is taken as a Latin-1 character;
// - from FatFs: characters Latin-1 has become that one byte, all others stay
//   UTF-8. They look odd on the Xbox, but the file can be opened by that name.
#include "fatfsd.h"

// The length of the UTF-8 character at s, 0: it is none.
static u32 utf8_length(const char *s, u32 left)
{
    u8 first = (u8)*s;
    u32 n = first >= 0xC2 && first < 0xE0 ? 2 : first >= 0xE0 && first < 0xF0 ? 3 : first >= 0xF0 && first < 0xF5 ? 4 : 0;
    if (!n || n > left) return 0;
    for (u32 i = 1; i < n; i++)
        if (((u8)s[i] & 0xC0) != 0x80) return 0;
    return n;
}

/* base and "\folder\file" or "folder\file": one path for FatFs. A backslash at
 * the end is dropped (the caller looks for it), and between two names there may
 * be a second one, as FATX has it. Every part must have a name; what a name may
 * hold is checked by FatFs. */
char *path_make(const char *base, const char *name, u32 length, NTSTATUS *status)
{
    u32 used = length_of(base);
    char *path = ExAllocatePool(used + 2 * length + 2);  // at most 2 bytes for one, and a backslash
    *status = path ? STATUS_OBJECT_NAME_INVALID : STATUS_INSUFFICIENT_RESOURCES;
    if (!path) return NULL;
    for (u32 i = 0; i < used; i++) path[i] = base[i];
    if (length && name[length - 1] == '\\') length--;
    if (length && *name != '\\') path[used++] = '\\';
    for (u32 i = 0; i < length;) {
        char c = name[i];
        u32 n, next = i + 1;
        if (c == '\\' && i) {
            if (next == length) break;
            if (name[next] == '\\') next++;
        }
        if (!c || c == '/' || (c == '\\' && (next == length || name[next] == '\\'))) {
            ExFreePool(path);
            return NULL;
        }
        if (!((u8)c & 0x80)) {
            path[used++] = c, i = next;
        } else if ((n = utf8_length(name + i, length - i))) {
            while (n--) path[used++] = name[i++];
        } else {
            path[used++] = (char)(0xC0 | (u8)c >> 6), path[used++] = (char)(0x80 | ((u8)c & 0x3F)), i++;
        }
    }
    path[used] = 0;
    *status = STATUS_SUCCESS;
    return path;
}

u32 name_show(char *out, const char *name)
{
    u32 n = 0;
    while (*name) {
        u8 c = (u8)*name;
        if (c == 0xC2 || c == 0xC3) out[n++] = (char)(c << 6 | ((u8)name[1] & 0x3F)), name += 2;  // U+0080 to U+00FF
        else out[n++] = *name++;
    }
    return n;
}

static char upper(char c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }

// "*" and "?", without regard to case. "*.*" is everything, dot or not.
bool name_matches(const char *pattern, u32 length, const char *name, u32 name_length)
{
    if (length == 3 && pattern[0] == '*' && pattern[1] == '.' && pattern[2] == '*') return true;
    u32 p = 0, n = 0, star = length, resume = 0;  // the last "*", and the name's part after what it took
    while (n < name_length) {
        if (p < length && pattern[p] == '*') star = p++, resume = n;
        else if (p < length && (pattern[p] == '?' || upper(pattern[p]) == upper(name[n]))) p++, n++;
        else if (star < length) p = star + 1, n = ++resume;
        else return false;
    }
    while (p < length && pattern[p] == '*') p++;
    return p == length;
}

bool path_inside(const char *path, const char *folder)
{
    while (*folder && upper(*path) == upper(*folder)) path++, folder++;
    return !*folder && *path == '\\';
}
