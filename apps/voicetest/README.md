# voicetest

A test program for the Xbox Communicator, and so for
[voicepad](../../plugins/voicepad)'s emulated one. It shows two bars,
microphone and speaker, and plays the microphone back about half a second
later. B goes back to the dashboard.

It uses only what a game has: the XDK's `XGetDevices`,
`XVoiceCreateMediaObject` (16 kHz, six 20 ms packets each way) and
`XMediaObject::Process`. It knows nothing of Cerbios or the plugins, so a
real Communicator works the same.

- The microphone bar is the loudest sample since the last frame, from -60 dB
  to full scale.
- The speaker bar moves when the device has finished with a packet, so with
  what is heard, not with what is queued.
- The first Communicator found is used; pulling it out and putting it back
  works while the program runs.

Build with RXDK, which writes `out/voicetest.xbe`:

    ~/.local/share/rxdk/tools/Rxdk.Cli build --project-root "$PWD"
