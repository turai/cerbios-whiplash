// voicetest: the Xbox Communicator as a game uses it. Two bars (microphone,
// speaker) and an echo of the microphone. XDK calls only: nothing here knows of
// Cerbios, usbpad or voicepad.
#include <xtl.h>
#include <xfont.h>
#include <xvoice.h>
#include <math.h>
#include <string.h>

constexpr int rate = 16000;
constexpr int packet_samples = rate / 50;   // 20 ms
constexpr int packet_bytes = packet_samples * 2;
constexpr int packets = 6;                  // each way, queued with the device
constexpr int delay_samples = rate * 2 / 5; // the echo: 400 ms, and what is queued

constexpr D3DCOLOR background = 0xFF0E1116;
constexpr D3DCOLOR track      = 0xFF21262D;
constexpr D3DCOLOR green      = 0xFF3FB950;
constexpr D3DCOLOR blue       = 0xFF1F6FEB;
constexpr D3DCOLOR white      = 0xFFE6EDF3;
constexpr D3DCOLOR grey       = 0xFF7D8590;

static int peak_of(const short* samples)
{
    int peak = 0;
    for (int i = 0; i < packet_samples; i++)
    {
        int v = samples[i] < 0 ? -samples[i] : samples[i];
        if (v > peak) peak = v;
    }
    return peak;
}

// What has been said and not played yet.
struct Delay
{
    short samples[rate];
    int read, count;

    void reset()
    {
        memset(samples, 0, sizeof samples);
        read = 0;
        count = delay_samples;  // silence first: that is the delay
    }

    void put(const short* from)
    {
        if (count + packet_samples > rate) return;  // the speaker stands still
        for (int i = 0; i < packet_samples; i++) samples[(read + count + i) % rate] = from[i];
        count += packet_samples;
    }

    void take(short* to)
    {
        if (count < packet_samples) { memset(to, 0, packet_bytes); return; }  // the microphone is late
        for (int i = 0; i < packet_samples; i++) to[i] = samples[(read + i) % rate];
        read = (read + packet_samples) % rate;
        count -= packet_samples;
    }
};

struct Communicator
{
    int port = -1;  // -1: none open
    XMediaObject* microphone = nullptr;
    XMediaObject* speaker = nullptr;
    short heard[packets][packet_samples];
    short played[packets][packet_samples];
    DWORD heard_status[packets];
    DWORD played_status[packets];
    int next_heard, next_played;
    int microphone_peak, speaker_peak;  // since last asked
    Delay delay;

    bool listen(int i)
    {
        XMEDIAPACKET p{};
        p.pvBuffer = heard[i];
        p.dwMaxSize = packet_bytes;
        p.pdwStatus = &heard_status[i];
        return SUCCEEDED(microphone->Process(nullptr, &p));
    }

    bool play(int i)
    {
        delay.take(played[i]);
        XMEDIAPACKET p{};
        p.pvBuffer = played[i];
        p.dwMaxSize = packet_bytes;
        p.pdwStatus = &played_status[i];
        return SUCCEEDED(speaker->Process(&p, nullptr));
    }

    bool open(int at)
    {
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = 1;
        format.nSamplesPerSec = rate;
        format.wBitsPerSample = 16;
        format.nBlockAlign = 2;
        format.nAvgBytesPerSec = rate * 2;

        port = at;
        next_heard = next_played = 0;
        microphone_peak = speaker_peak = 0;
        delay.reset();
        memset(played, 0, sizeof played);

        bool ok = SUCCEEDED(XVoiceCreateMediaObject(XDEVICE_TYPE_VOICE_MICROPHONE, at, packets, &format, &microphone))
               && SUCCEEDED(XVoiceCreateMediaObject(XDEVICE_TYPE_VOICE_HEADPHONE, at, packets, &format, &speaker));
        for (int i = 0; ok && i < packets; i++) ok = listen(i) && play(i);
        if (!ok) close();
        return ok;
    }

    void close()
    {
        if (microphone) microphone->Release();
        if (speaker) speaker->Release();
        microphone = speaker = nullptr;
        port = -1;
    }

    void run()
    {
        // at most one round of each a frame
        for (int n = 0; n < packets && heard_status[next_heard] != XMEDIAPACKET_STATUS_PENDING; n++)
        {
            int peak = peak_of(heard[next_heard]);
            if (peak > microphone_peak) microphone_peak = peak;
            delay.put(heard[next_heard]);
            if (!listen(next_heard)) return close();
            next_heard = (next_heard + 1) % packets;
        }
        for (int n = 0; n < packets && played_status[next_played] != XMEDIAPACKET_STATUS_PENDING; n++)
        {
            int peak = peak_of(played[next_played]);  // it has just been heard
            if (peak > speaker_peak) speaker_peak = peak;
            if (!play(next_played)) return close();
            next_played = (next_played + 1) % packets;
        }
    }

    // Opens the first Communicator there is, closes it when it is pulled out.
    void update()
    {
        DWORD in, gone_microphone = 0, gone_speaker = 0;
        XGetDeviceChanges(XDEVICE_TYPE_VOICE_MICROPHONE, &in, &gone_microphone);
        XGetDeviceChanges(XDEVICE_TYPE_VOICE_HEADPHONE, &in, &gone_speaker);
        if (port >= 0 && ((gone_microphone | gone_speaker) & (1u << port))) close();

        DWORD present = XGetDevices(XDEVICE_TYPE_VOICE_MICROPHONE) & XGetDevices(XDEVICE_TYPE_VOICE_HEADPHONE);
        for (int i = 0; port < 0 && i < 4; i++)
            if (present & (1u << i)) open(i);
        if (port >= 0) run();
    }
};

struct Bar
{
    float level = 0;  // 0..1, -60 dB to full scale

    void update(int& peak)
    {
        float now = peak > 32 ? 1.0f + log10f(peak / 32768.0f) / 3.0f : 0.0f;
        peak = 0;
        level = now > level ? now : level - 0.02f;
        if (level < 0) level = 0;
        if (level > 1) level = 1;
    }
};

static IDirect3DDevice8* device;
static IDirect3DSurface8* screen;
static XFONT* font;

static void fill(int x, int y, int w, int h, D3DCOLOR color)
{
    if (w <= 0) return;
    D3DRECT rect{ x, y, x + w, y + h };
    device->Clear(1, &rect, D3DCLEAR_TARGET, color, 1.0f, 0);
}

static void text(int x, int y, const WCHAR* s, D3DCOLOR color)
{
    XFONT_SetTextColor(font, color);
    XFONT_TextOut(font, screen, s, (unsigned)-1, x, y);
}

static void draw(const Communicator& c, const Bar& microphone, const Bar& speaker)
{
    static WCHAR title[] = L"Communicator in controller 1";
    device->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &screen);
    device->Clear(0, nullptr, D3DCLEAR_TARGET, background, 1.0f, 0);

    title[sizeof title / sizeof *title - 2] = (WCHAR)(L'1' + c.port);
    text(64, 80, c.port < 0 ? L"No Communicator" : title, c.port < 0 ? grey : white);

    text(64, 160, L"Microphone", white);
    fill(64, 190, 512, 32, track);
    fill(64, 190, (int)(512 * microphone.level), 32, green);

    text(64, 260, L"Speaker", white);
    fill(64, 290, 512, 32, track);
    fill(64, 290, (int)(512 * speaker.level), 32, blue);

    text(64, 380, L"B: back to the dashboard", grey);

    screen->Release();
    device->Present(nullptr, nullptr, nullptr, nullptr);
}

static bool b_pressed()
{
    static HANDLE pads[4];
    DWORD in = 0, gone = 0;
    XGetDeviceChanges(XDEVICE_TYPE_GAMEPAD, &in, &gone);
    bool pressed = false;
    for (int i = 0; i < 4; i++)
    {
        if ((gone & (1u << i)) && pads[i]) { XInputClose(pads[i]); pads[i] = nullptr; }
        if (in & (1u << i)) pads[i] = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, nullptr);
        XINPUT_STATE state;
        if (pads[i] && XInputGetState(pads[i], &state) == ERROR_SUCCESS)
            pressed |= state.Gamepad.bAnalogButtons[XINPUT_GAMEPAD_B] > 32;
    }
    return pressed;
}

int main()
{
    IDirect3D8* d3d = Direct3DCreate8(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS params{};
    params.BackBufferWidth = 640;
    params.BackBufferHeight = 480;
    params.BackBufferFormat = D3DFMT_X8R8G8B8;
    params.BackBufferCount = 1;
    params.SwapEffect = D3DSWAPEFFECT_DISCARD;
    params.FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, nullptr, D3DCREATE_HARDWARE_VERTEXPROCESSING, &params, &device))
        || FAILED(XFONT_OpenDefaultFont(&font)))
        return 1;
    XInitDevices(0, nullptr);

    static Communicator communicator;
    Bar microphone, speaker;
    while (!b_pressed())
    {
        communicator.update();
        microphone.update(communicator.microphone_peak);
        speaker.update(communicator.speaker_peak);
        draw(communicator, microphone, speaker);
    }
    communicator.close();
    XLaunchNewImage(nullptr, nullptr);  // the dashboard
}
