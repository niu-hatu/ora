# Ora for Pebble

**Ask aloud. Read the reply.** Ora brings Gemini to Pebble. Press Select to dictate, scroll with Up/Down, and ask a follow-up in the same session. Ora saves the last full question and answer on the watch.

**Android only.** Pebble Round 2 was tested on hardware. Pebble Time 2 support is experimental: its opening screen ran in the emulator, but it has not been tested on hardware. iOS and more AI providers are planned.

Open Ora’s settings in the Pebble Android app, enter your own [Gemini API key](https://aistudio.google.com/apikey), and tap **Save**. Google may charge for API use. Ora sends your question and the previous answered text exchange to Gemini; if you grant location access, Ora may send rounded coordinates to Open-Meteo and Gemini for weather context.

**Build on Windows:** Install ARM GCC 15.2.1 and extract the `gabbro` and `emery` headers and libraries plus `common/include` and `common/pebble_app.ld.template` from the archive pinned in [`sdk.lock.json`](sdk.lock.json) to `sdk/4.44/pebble/`. Run `powershell.exe -NoProfile -File tools/build-ora.ps1` from the root. The SDK and generated bundles are not in this repository.
