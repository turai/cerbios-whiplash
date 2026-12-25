/* What padmacro does to a pad's report (padmacro.h).
 *
 * The modifier is kept from the title while it may become a command:
 *   modifier + one button, that button released: its macro starts if it has
 *     one, else its autofire goes on or off; the title sees neither
 *   a tap of it alone: the title gets a tap, once it is released
 *   held alone for HOLD_MS: the title sees it from then on
 *   anything else with it (two buttons, Start, the D-pad, ...): everything goes
 *     to the title at once, so the IGR's combinations work
 * Buttons that were down before the modifier are left alone.
 *
 * A macro plays on top of the pad; an axis it moved is its own until it ends.
 * The modifier stops it. */
#include "padmacro.h"

#define HOLD_MS 250
#define TAP_MS 60       // longer than a frame at 20 fps: a title reads its pads once a frame
#define PRESSED 48      // analog buttons, 0-255: down above this ...
#define RELEASED 24     // ... and up again from here on (one that hovers is not many presses)

enum { IDLE, HELD, COMMAND, PASS };

u32 filter_targets(u32 modifier)
{
    u32 targets = BITS_ANALOG & ~modifier;
    if (modifier == BIT_BACK) targets &= ~BIT_WHITE;  // Back + White opens the overlay
    return targets;
}

void filter_away(Filter *f)
{
    f->state = PASS;
    f->target = ~0u;  // all of them released first
    f->tapping = false;
    f->next = 0;
}

static u32 macro_buttons(const Profile *profile)
{
    u32 mask = 0;
    for (int i = 0; i < MACROS; i++)
        if (profile->macros[i].count) mask |= 1u << i;
    if (profile->modifier == BIT_BACK) mask &= ~BIT_WHITE;
    return mask & ~profile->modifier;
}

static void macro_start(Filter *f, const Profile *profile, u32 button, u32 ms)
{
    int i = 0;
    while (!(button >> i & 1)) i++;
    f->next = profile->macros[i].events, f->end = f->next + profile->macros[i].count;
    f->at = ms, f->pressed = 0, f->axes = 0;
}

// The events that are due, then what the macro holds into the report.
static void macro_run(Filter *f, u8 *report, u32 ms)
{
    if (ms - f->at > 20 && f->next->wait < ms - f->at - 20) f->at = ms - f->next->wait;  // held up: no hurry after it
    while (f->next && ms - f->at >= f->next->wait) {
        const Event *e = f->next;
        f->at += e->wait;
        if (e->control < AXES) f->pressed = e->value ? f->pressed | 1u << e->control : f->pressed & ~(1u << e->control);
        else if (e->control < CONTROLS) f->axes |= (u8)(1 << (e->control - AXES)), f->axis[e->control - AXES] = (short)(e->value * 32767 / 100);
        f->next = e + 1 < f->end ? e + 1 : 0;
    }
    if (!f->next) return;  // over: all of it released
    for (int i = 0; i < 8; i++)
        if (f->pressed >> i & 1) report[4 + i] = 0xFF;
    report[2] |= (u8)(f->pressed >> 8);
    for (int i = 0; i < 4; i++) {
        if (!(f->axes >> i & 1)) continue;
        report[12 + 2 * i] = (u8)f->axis[i], report[13 + 2 * i] = (u8)(f->axis[i] >> 8);
    }
}

static u32 buttons_down(const u8 *report, u32 before)
{
    u32 down = (u32)report[2] << 8;
    for (int i = 0; i < 8; i++)
        if (report[4 + i] > (before >> i & 1 ? RELEASED : PRESSED)) down |= 1u << i;
    return down;
}

int filter_run(Filter *f, const Profile *profile, u8 *report, u32 ms)
{
    u32 modifier = profile->modifier, targets = filter_targets(modifier), speed = profile->speed;
    u32 down = buttons_down(report, f->down), fresh = down & ~f->down, others = fresh & ~modifier;
    u32 fire = f->fire & targets;  // the modifier may just have changed
    u32 macros = macro_buttons(profile);
    int changed = 0;
    f->down = down;

    if (f->state == IDLE && fresh & modifier) {
        f->state = HELD;
        f->since = ms;
        f->used = f->next != 0;  // it stops the macro: nothing to the title
        f->shown = f->tapping = false;
    }
    if (fresh & modifier) f->next = 0;
    switch (f->state) {
    case HELD:
        if (others) {
            bool one = !(others & (others - 1)) && others & (targets | macros);
            f->state = one ? COMMAND : PASS;
            f->target = others;
        } else if (!(down & modifier)) {
            f->state = IDLE;
            if (!f->used && !f->shown) f->tapping = true, f->since = ms;
        } else if (!f->used && ms - f->since >= HOLD_MS) {
            f->shown = true;
        }
        break;
    case COMMAND:
        if (!(down & f->target)) {
            if (f->target & macros) {
                macro_start(f, profile, f->target, ms);
            } else if (f->target & targets) {
                fire ^= f->target;
                changed = fire & f->target ? 1 : -1;
            }
            f->used = true;
            f->state = down & modifier ? HELD : IDLE;
        } else if (others) {
            f->state = PASS;
        }
        break;
    case PASS:
        if (!(down & (modifier | f->target))) f->state = IDLE;
        break;
    }
    f->fire = fire;

    u32 hidden = f->state == COMMAND ? f->target : 0;
    if ((f->state == HELD || f->state == COMMAND) && !f->shown) hidden |= modifier;
    if (f->tapping && ms - f->since >= TAP_MS) f->tapping = false;

    u32 period = 1000 / (speed < 1 ? 1 : speed > SPEED_MAX ? SPEED_MAX : speed);
    for (int i = 0; i < 8; i++) {
        u32 bit = 1u << i;
        if (fresh & bit) f->began[i] = ms;
        if (fire & down & bit && (ms - f->began[i]) % period >= period / 2) hidden |= bit;
        if (hidden & bit) report[4 + i] = 0;
        if (f->tapping && modifier & bit) report[4 + i] = 0xFF;
    }
    report[2] &= (u8)~(hidden >> 8);
    if (f->tapping) report[2] |= (u8)(modifier >> 8);
    if (f->next) macro_run(f, report, ms);
    return changed;
}
