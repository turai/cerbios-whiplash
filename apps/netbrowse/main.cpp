#include <xtl.h>
#include <xfont.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"

namespace palette
{
    constexpr D3DCOLOR background = 0xFF0E1116;
    constexpr D3DCOLOR panel      = 0xFF161B22;
    constexpr D3DCOLOR selection  = 0xFF1F6FEB;
    constexpr D3DCOLOR accent     = 0xFF3FB950;
    constexpr D3DCOLOR text       = 0xFFE6EDF3;
    constexpr D3DCOLOR muted      = 0xFF7D8590;
    constexpr D3DCOLOR warning    = 0xFFF85149;
}

constexpr int width = 640;
constexpr int height = 480;
constexpr int row_height = 30;
constexpr int list_top = 92;
constexpr int visible_rows = 11;

struct Screen
{
    IDirect3DDevice8* device = nullptr;
    IDirect3DSurface8* back_buffer = nullptr;
    XFONT* font = nullptr;

    bool open()
    {
        IDirect3D8* d3d = Direct3DCreate8(D3D_SDK_VERSION);
        if (!d3d) return false;

        D3DPRESENT_PARAMETERS params{};
        params.BackBufferWidth = width;
        params.BackBufferHeight = height;
        params.BackBufferFormat = D3DFMT_X8R8G8B8;
        params.BackBufferCount = 1;
        params.SwapEffect = D3DSWAPEFFECT_DISCARD;
        params.FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_ONE;

        if (FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, nullptr, D3DCREATE_HARDWARE_VERTEXPROCESSING, &params, &device)))
            return false;

        return SUCCEEDED(XFONT_OpenDefaultFont(&font));
    }

    void begin()
    {
        device->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &back_buffer);
        device->Clear(0, nullptr, D3DCLEAR_TARGET, palette::background, 1.0f, 0);
    }

    void end()
    {
        back_buffer->Release();
        device->Present(nullptr, nullptr, nullptr, nullptr);
    }

    void fill(int x, int y, int w, int h, D3DCOLOR color)
    {
        D3DRECT rect{ x, y, x + w, y + h };
        device->Clear(1, &rect, D3DCLEAR_TARGET, color, 1.0f, 0);
    }

    void text(int x, int y, const char* s, D3DCOLOR color, unsigned align = XFONT_LEFT, int max_chars = 255)
    {
        WCHAR wide[256];
        int n = 0;
        while (s[n] && n < max_chars && n < 255) { wide[n] = (unsigned char)s[n]; n++; }
        if (s[n] && n >= 3) { wide[n - 1] = wide[n - 2] = wide[n - 3] = L'.'; }
        wide[n] = 0;

        XFONT_SetTextColor(font, color);
        XFONT_SetTextAlignment(font, align | XFONT_TOP);
        XFONT_TextOut(font, back_buffer, wide, n, x, y);
    }
};

struct Pad
{
    HANDLE ports[4]{};
    WORD last_buttons = 0;
    BYTE last_analog[8]{};
    DWORD repeat_at = 0;

    void open()
    {
        XInitDevices(0, nullptr);
    }

    void refresh_ports()
    {
        DWORD inserted, removed;
        if (!XGetDeviceChanges(XDEVICE_TYPE_GAMEPAD, &inserted, &removed)) return;
        for (int i = 0; i < 4; i++)
        {
            if ((removed & (1 << i)) && ports[i]) { XInputClose(ports[i]); ports[i] = nullptr; }
            if (inserted & (1 << i)) ports[i] = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, nullptr);
        }
    }

    enum Action { none, up, down, page_up, page_down, accept, back, refresh, eject };

    Action poll()
    {
        refresh_ports();

        WORD buttons = 0;
        BYTE analog[8]{};
        for (HANDLE port : ports)
        {
            XINPUT_STATE state;
            if (!port || XInputGetState(port, &state) != ERROR_SUCCESS) continue;
            buttons |= state.Gamepad.wButtons;
            for (int i = 0; i < 8; i++) analog[i] |= state.Gamepad.bAnalogButtons[i] > 32;
            if (state.Gamepad.sThumbLY > 16000) buttons |= XINPUT_GAMEPAD_DPAD_UP;
            if (state.Gamepad.sThumbLY < -16000) buttons |= XINPUT_GAMEPAD_DPAD_DOWN;
        }

        auto pressed = [&](int i) { return analog[i] && !last_analog[i]; };
        Action action = none;

        if (pressed(XINPUT_GAMEPAD_A)) action = accept;
        else if (pressed(XINPUT_GAMEPAD_B)) action = back;
        else if (pressed(XINPUT_GAMEPAD_X)) action = refresh;
        else if (pressed(XINPUT_GAMEPAD_Y)) action = eject;
        else if (pressed(XINPUT_GAMEPAD_LEFT_TRIGGER)) action = page_up;
        else if (pressed(XINPUT_GAMEPAD_RIGHT_TRIGGER)) action = page_down;

        WORD directions = buttons & (XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN);
        DWORD now = GetTickCount();
        if (directions && (directions != (last_buttons & directions) || now >= repeat_at))
        {
            repeat_at = now + (directions != (last_buttons & directions) ? 400 : 80);
            action = (directions & XINPUT_GAMEPAD_DPAD_UP) ? up : down;
        }

        last_buttons = buttons;
        memcpy(last_analog, analog, sizeof analog);
        return action;
    }
};

struct Library
{
    char buffer[32768];
    const char* names[1024];
    int count = 0;

    bool load()
    {
        count = 0;
        int found = netiso_list(buffer, sizeof buffer);
        if (found < 0) return false;

        for (const char* p = buffer; *p && count < 1024; p += strlen(p) + 1)
            names[count++] = p;

        qsort(names, count, sizeof *names, [](const void* a, const void* b) {
            return _stricmp(*(const char* const*)a, *(const char* const*)b);
        });
        return true;
    }
};

static const char* pretty(const char* name)
{
    static char shown[256];
    strncpy(shown, name, sizeof shown - 1);
    char* dot = strrchr(shown, '.');
    if (dot && !_stricmp(dot, ".iso")) *dot = 0;
    return shown;
}

void __cdecl main()
{
    Screen screen;
    Pad pad;
    static Library library;

    if (!screen.open()) quick_reboot();
    pad.open();

    enum { browsing, mounting, failed, offline } state = offline;
    const char* message = "Looking for the server...";
    int selected = 0, scroll = 0;
    bool reload = true;

    for (;;)
    {
        if (reload)
        {
            screen.begin();
            screen.text(width / 2, height / 2 - 12, "Looking for the server...", palette::muted, XFONT_CENTER);
            screen.end();

            bool ok = library.load();
            state = !ok ? offline : library.count ? browsing : offline;
            message = !ok ? "netiso plugin is not loaded" : "No images on the server";
            selected = scroll = 0;
            reload = false;
        }

        switch (pad.poll())
        {
        case Pad::up:        selected--; break;
        case Pad::down:      selected++; break;
        case Pad::page_up:   selected -= visible_rows; break;
        case Pad::page_down: selected += visible_rows; break;
        case Pad::refresh:   reload = true; break;
        case Pad::back:      quick_reboot(); break;
        case Pad::eject:
            netiso_unmount();
            state = library.count ? browsing : offline;
            message = "Disc ejected";
            break;
        case Pad::accept:
            if (state == browsing && library.count)
            {
                state = netiso_mount(library.names[selected]) ? mounting : failed;
                if (state == mounting) quick_reboot();
            }
            break;
        default: break;
        }

        if (library.count)
        {
            selected = selected < 0 ? 0 : selected >= library.count ? library.count - 1 : selected;
            if (selected < scroll) scroll = selected;
            if (selected >= scroll + visible_rows) scroll = selected - visible_rows + 1;
        }

        screen.begin();

        screen.fill(0, 0, width, 64, palette::panel);
        screen.fill(0, 64, width, 2, palette::accent);
        screen.text(40, 20, "netiso", palette::text);
        char counter[32];
        sprintf(counter, "%d images", library.count);
        screen.text(width - 40, 20, counter, palette::muted, XFONT_RIGHT);

        if (state == offline)
        {
            screen.text(width / 2, height / 2 - 12, message, palette::muted, XFONT_CENTER);
        }
        else
        {
            for (int row = 0; row < visible_rows && scroll + row < library.count; row++)
            {
                int index = scroll + row;
                int y = list_top + row * row_height;
                bool current = index == selected;
                if (current) screen.fill(32, y - 3, width - 64, row_height, palette::selection);
                screen.text(48, y, pretty(library.names[index]), current ? palette::text : palette::muted, XFONT_LEFT, 44);
            }

            if (library.count > visible_rows)
            {
                int track = visible_rows * row_height;
                int thumb = track * visible_rows / library.count;
                int offset = (track - thumb) * scroll / (library.count - visible_rows);
                screen.fill(width - 26, list_top - 3, 3, track, palette::panel);
                screen.fill(width - 26, list_top - 3 + offset, 3, thumb, palette::accent);
            }
        }

        if (state == failed)
            screen.text(width / 2, height - 84, "Mount failed - is Cerbios running?", palette::warning, XFONT_CENTER);

        screen.fill(0, height - 52, width, 52, palette::panel);
        screen.text(width / 2, height - 40, "A  play      Y  eject      X  refresh      B  exit", palette::muted, XFONT_CENTER);

        screen.end();
    }
}
