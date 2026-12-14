# Audio Settings

OBS for Android captures microphones, headsets, and USB audio interfaces via native low-latency **AAudio**, and supports both the default FFmpeg AAC (`ffmpeg_aac`) and higher-quality **FDK-AAC (`libfdk_aac`)** audio encoders under **Settings → Output (Advanced) → Audio Encoder**.

## 1. Global Audio Settings

Open **Settings → Audio**:
* **Sample Rate**: Keep **`48 kHz`**.
* **Channels**: **`Stereo`**.
* **Global Audio Devices**: Keeping these **Disabled** and adding **AAudio Audio Input** sources per scene gives cleaner control across scene switches.

## 2. Adding AAudio Audio Input (Android Microphone)

![AAudio Input Source Properties](../../images/fig15-prop-aaudio.webp)

* **Audio Input Device**:
  * Use **System Default Input (Auto)** for everyday wired headsets or Bluetooth mics.
  * When attaching dedicated USB audio interfaces, select the specific device manually. If it disconnects, OBS pauses capture and waits for reconnection rather than silently falling back to the built-in microphone, and attempts to re-match by unique device identity when replugged.
* **Input Preset**:
  * **Generic (Recommended)**: Balanced system default for most mics.
  * **Voice Recognition (Minimal processing)**: Reduced system processing; pairs well with OBS filters such as `RNNoise`.
  * **Voice Communication (Echo cancellation if supported)**: Uses echo cancellation/AGC where supported by the device—useful for speakerphone setups.
  * **Unprocessed (Raw audio if supported)**: Requests raw audio without system effects—recommended for external USB interfaces and condenser mics (actual behavior depends on device support).
* **Live Status Line**: Displays capture status and the negotiated stream format (e.g., `Capturing · 48000 Hz · Stereo · 16-bit`) for quick troubleshooting.
* **Advanced Settings (Collapsed by Default)**: Tap **▶ Show Advanced Settings** to adjust **Sample Rate**, **Channels**, **Sharing Mode**, **Performance Mode**, and—on **Android 16 (API 36+)** when supported—**MMAP Policy**. Leave defaults for everyday use.

## 3. Audio Mixer & Noise Suppression

In the **Audio Mixer**, adjust faders so speech or game audio peaks inside the green-to-yellow zone (`-18 dB` to `-6 dB`) without clipping into `0 dB` red.

Tap the gear icon beside an audio source → **Filters** to add built-in audio processing:
* **Noise Suppression**: Choose `RNNoise` (high-quality AI speech isolation) or `Speex` (minimal CPU) to suppress fan hum or room noise.
* **Gain / Compressor**: Boost quiet voices or prevent shouting from clipping.
* **Advanced Audio Properties**: Enable **Audio Monitoring** or route sources to independent audio tracks (e.g., Track 1 mixed for stream, Track 2 isolated mic for editing).
