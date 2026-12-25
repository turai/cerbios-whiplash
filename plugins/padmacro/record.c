/* Recording a macro from a pad's own reports (padmacro.h).
 *
 * It waits for the menu to be gone and everything let go of, then for the first
 * input, so there is no dead time at the start; the modifier ends it. The title
 * gets the pad as it is meanwhile, but not the modifier. */
#include "padmacro.h"

#define PRESSED 48   // as filter.c
#define RELEASED 24
#define AXIS_REST 15  // percent: less is the centre (sticks do not rest at 0)
#define AXIS_STEP 8   // percent: a smaller move is not recorded
#define AXIS_MS 16    // an axis at most this often: a frame at 60 fps

static void add(Recording *r, int control, int value, u32 ms)
{
    if (r->stage == RECORD_WAITING) r->stage = RECORD_RUNNING, r->last = ms;
    u32 wait = ms - r->last;
    if (r->count < r->max) r->events[r->count++] = (Event){ (u8)control, (signed char)value, (unsigned short)(wait > 60000 ? 60000 : wait) };
    r->last = ms;
}

int record_run(Recording *r, u32 modifier, u8 *report, u32 ms)
{
    if (!report) {  // the menu is open: still, or again
        if (r->stage != RECORD_ARMED && r->stage != RECORD_ENDING) r->count = 0, r->stage = RECORD_DONE;
        return 0;
    }
    u32 down = (u32)report[2] << 8;
    for (int i = 0; i < 8; i++)
        if (report[4 + i] > (r->down >> i & 1 ? RELEASED : PRESSED)) down |= 1u << i;
    u32 before = r->down;
    r->down = down;

    int event = 0;
    if (r->stage == RECORD_ARMED && !down) {
        r->stage = RECORD_WAITING;
        r->count = 0;
        for (int i = 0; i < 4; i++) r->axis[i] = 0;
        event = 1;
    } else if (r->stage == RECORD_WAITING || r->stage == RECORD_RUNNING) {
        if (down & modifier || r->count >= r->max - 1) {
            // what is held to the end is held that long
            bool held = (before & ~modifier) || r->axis[0] || r->axis[1] || r->axis[2] || r->axis[3];
            if (r->stage == RECORD_RUNNING && held) add(r, EVENT_WAIT, 0, ms);
            r->stage = RECORD_ENDING;
        } else {
            for (int i = 0; i < AXES; i++)
                if ((down ^ before) >> i & 1) add(r, i, down >> i & 1, ms);
            for (int i = 0; i < 4; i++) {
                int value = (short)(report[12 + 2 * i] | report[13 + 2 * i] << 8) * 100 / 32767, now = r->axis[i];
                value = value > 97 ? 100 : value < -97 ? -100 : value;
                if (value > -AXIS_REST && value < AXIS_REST) value = 0;
                int moved = value > now ? value - now : now - value;
                bool end = !value || value == 100 || value == -100;  // these exactly, however near it was
                if (!moved || (moved < AXIS_STEP && !end) || (now && value && ms - r->axis_ms[i] < AXIS_MS)) continue;
                add(r, AXES + i, value, ms);
                r->axis[i] = (signed char)value, r->axis_ms[i] = ms;
            }
        }
    }
    if (r->stage == RECORD_ENDING && !(down & modifier)) r->stage = RECORD_DONE;
    for (int i = 0; i < 8; i++)
        if (modifier >> i & 1) report[4 + i] = 0;
    report[2] &= (u8)~(modifier >> 8);
    return event;
}
