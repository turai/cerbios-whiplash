/* A macro's text into events (padmacro.h), one line of a profile's file:
 *
 *   +A 50 -A 30 +LT    press A, wait 50 ms, release it, wait 30 ms, press LT
 *   A B Up             taps, each: press, TAP_MS, release, TAP_MS
 *   LX=100 LY=-50      a stick's axis in percent (right and up positive), 0 centre
 *
 * Words are parted by spaces or commas; ; and # end the line; any case. What is
 * still held at the end is released by the player. */
#include "padmacro.h"

#define TAP_MS 50

static const char *const names[CONTROLS] = {  // by event control
    "A", "B", "X", "Y", "BLACK", "WHITE", "LT", "RT", "UP", "DOWN", "LEFT", "RIGHT", "START", "BACK", "L3", "R3",
    "LX", "LY", "RX", "RY",
};

static char upper(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }
static bool line_end(char c) { return !c || c == '\n' || c == '\r' || c == ';' || c == '#'; }
static bool space(char c) { return c == ' ' || c == '\t' || c == ','; }
static bool digit(char c) { return c >= '0' && c <= '9'; }

// The control named by at[0..length), or -1.
static int control_named(const char *at, u32 length)
{
    for (int i = 0; i < CONTROLS; i++) {
        u32 n = 0;
        while (n < length && names[i][n] && upper(at[n]) == names[i][n]) n++;
        if (n == length && !names[i][n]) return i;
    }
    return -1;
}

typedef struct Out { Event *events; u32 count, max, wait; } Out;

static void emit(Out *o, int control, int value)
{
    if (o->events && o->count < o->max) o->events[o->count] = (Event){ (u8)control, (signed char)value, (unsigned short)o->wait };
    o->count++, o->wait = 0;
}

static void wait(Out *o, u32 ms)
{
    while (o->wait + ms > 60000) {  // more than an event holds
        ms -= 60000 - o->wait, o->wait = 60000;
        emit(o, EVENT_WAIT, 0);
    }
    o->wait += ms;
}

int macro_parse(const char *text, Event *events, u32 max, const char **error)
{
    Out o = { events, 0, max, 0 };
    for (;;) {
        while (space(*text)) text++;
        if (line_end(*text)) break;
        const char *word = text;
        *error = word;
        bool press = *text == '+', release = *text == '-';
        if (press || release) text++;
        const char *name = text;
        u32 length = 0;
        while (!space(text[0]) && !line_end(text[0]) && text[0] != '=') text++, length++;
        if (*text == '=') {
            int control = control_named(name, length), sign = 1, value = 0;
            if (control < AXES || press || release) return -1;
            if (*++text == '-') sign = -1, text++;
            else if (*text == '+') text++;
            if (!digit(*text)) return -1;
            for (; digit(*text); text++) if ((value = value * 10 + *text - '0') > 100) return -1;
            if (!space(*text) && !line_end(*text)) return -1;
            emit(&o, control, sign * value);
        } else if (digit(*name) && !press && !release) {
            u32 ms = 0;
            for (u32 i = 0; i < length; i++) {
                if (!digit(name[i]) || (ms = ms * 10 + (u32)(name[i] - '0')) > 600000) return -1;
            }
            wait(&o, ms);
        } else {
            int control = control_named(name, length);
            if (control < 0 || control >= AXES) return -1;
            if (!release) emit(&o, control, 1);
            if (!press && !release) wait(&o, TAP_MS);
            if (!press) emit(&o, control, 0);
            if (!press && !release) wait(&o, TAP_MS);
        }
        if (o.count > MACRO_EVENTS) return -1;
    }
    if (o.wait && o.count) emit(&o, EVENT_WAIT, 0);
    *error = 0;
    return (int)o.count;
}

u32 macro_text(const Event *events, u32 count, char *out, u32 max)
{
    u32 n = 0;
    for (u32 i = 0; i < count; i++) {
        if (n + 20 > max) return 0;  // the longest: " 60000 LX=-100"
        if (n && (events[i].wait || events[i].control != EVENT_WAIT)) out[n++] = ' ';
        for (u32 unit = 10000, wait = events[i].wait; wait && unit; unit /= 10)
            if (wait >= unit) out[n++] = (char)('0' + events[i].wait / unit % 10);
        if (events[i].control == EVENT_WAIT) continue;
        if (events[i].wait) out[n++] = ' ';
        int value = events[i].value;
        if (events[i].control < AXES) out[n++] = value ? '+' : '-';
        for (const char *name = names[events[i].control]; *name;) out[n++] = *name++;
        if (events[i].control < AXES) continue;
        out[n++] = '=';
        if (value < 0) out[n++] = '-', value = -value;
        if (value >= 100) out[n++] = '1';
        if (value >= 10) out[n++] = (char)('0' + value / 10 % 10);
        out[n++] = (char)('0' + value % 10);
    }
    out[n] = 0;
    return n;
}
