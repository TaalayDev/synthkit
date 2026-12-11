## 0.1.1

- Added Google Play 16 KB memory page size compliance on Android (`-Wl,-z,max-page-size=16384`, `-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON`, NDK `28.2.13676358`, `c++_static`, and `useLegacyPackaging = false`).
- Added dynamic low-latency `AAudio` playback on Android API 27+ with automatic `AudioTrack.Builder` fallback on API 24–26 and disconnect recovery.
- Extracted shared C++17 DSP core (`native/synthkit_dsp.hpp`) for Android, Linux, and Windows with click-free ADSR release, PolyBLEP anti-aliased oscillators, soft-knee clipping, and a zero-allocation 32-voice pool.
- Upgraded iOS and macOS Swift backends to 32-voice polyphony with PolyBLEP oscillators, soft-knee clipping, thread-safe FFI synchronization, audio interruption/configuration-change recovery, and bundled privacy manifests.
- Upgraded Windows `waveOut` backend to event-driven `CALLBACK_EVENT` with clean teardown.
- Migrated Web backend from deprecated `dart:html` to `package:web` for Flutter WebAssembly (`--wasm`) compatibility and fixed scheduled timer leaks.
- Fixed `SynthKitTransport.setBpm()` elapsed-beat drift across tempo changes and automatic pruning of disposed synths.

## 0.1.0

- Migrated iOS, macOS, Android, Linux, and Windows native backends to `FFI`.
- Removed old native `MethodChannel` implementations on iOS, macOS, Android,
  Linux, and Windows.
- Added native `FFI` bootstrap for Android via `libsynthkit_android.so`.
- Removed unused `AudioKit` dependency from iOS and macOS podspecs.
- Added transport selection debug logging to help confirm `FFI` vs web backend
  usage at runtime.

## 0.0.1

Initial release of `synthkit`.

- Added a unified Flutter synth API with `SynthKitEngine`, `SynthKitSynth`,
  `SynthKitTransport`, and `SynthKitNote`.
- Added note playback by note name, MIDI note, or raw frequency.
- Added synth configuration with waveform selection, ADSR envelope, per-note
  velocity, and optional low-pass filtering.
- Added beat-based transport scheduling for short musical patterns from Dart.
- Added platform backends for web, iOS, macOS, Android, Linux, and Windows.
- Added automatic Tone.js integration for web and native audio backends for
  Apple, Android, Linux, and Windows platforms.

## 0.0.2

- Small bug fixes and improvements.

## 0.0.3

- Fixed polyphonic synthesis on web platform.

## 0.0.4

- Added a new example app with a complete synth interface.
- Changed the homepage to https://taalaydev.github.io/synthkit/

## 0.0.5

- Added the initial shared `FFI` integration scaffolding and native bindings.
