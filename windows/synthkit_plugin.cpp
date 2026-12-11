#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "synthkit_plugin.h"

#include <windows.h>
#include <mmsystem.h>

#include <flutter/plugin_registrar_windows.h>
#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "synthkit_dsp.hpp"

namespace synthkit {

namespace {

using synthkit::dsp::kChannels;
using synthkit::dsp::kDefaultSampleRate;
using synthkit::dsp::ParseSynthSpec;
using synthkit::dsp::SynthCore;
using synthkit::dsp::SynthSpec;

constexpr size_t kBufferFrames = 512;
constexpr size_t kBufferCount = 4;

class WindowsSynthKitEngine {
 public:
  WindowsSynthKitEngine() = default;

  ~WindowsSynthKitEngine() {
    try {
      Dispose();
    } catch (...) {
    }
  }

  void Initialize(double master_volume) {
    core_.SetMasterVolume(master_volume);
    if (core_.IsRunning()) {
      return;
    }

    OpenWaveOut();
    core_.SetRunning(true);
    scheduler_thread_ = std::thread([this]() { core_.SchedulerLoop(); });
    render_thread_ = std::thread([this]() { RenderLoop(); });
  }

  void Dispose() {
    const bool was_running = core_.IsRunning();
    core_.ResetAll();

    if (!was_running && wave_out_ == nullptr && buffer_event_ == nullptr) {
      return;
    }

    // Wake the render loop and reset waveOut before joining threads.
    if (wave_out_ != nullptr) {
      waveOutReset(wave_out_);
    }
    if (buffer_event_ != nullptr) {
      SetEvent(buffer_event_);
    }

    if (scheduler_thread_.joinable()) {
      scheduler_thread_.join();
    }
    if (render_thread_.joinable()) {
      render_thread_.join();
    }

    CloseWaveOut();
  }

  void SetMasterVolume(double volume) { core_.SetMasterVolume(volume); }

  int32_t CreateSynth(const SynthSpec& spec) {
    return core_.CreateSynth(spec);
  }

  void UpdateSynth(int32_t synth_handle, const SynthSpec& spec) {
    core_.UpdateSynth(synth_handle, spec);
  }

  void TriggerNote(int32_t synth_handle, double frequency_hz, int duration_ms,
                   double velocity, int delay_ms) {
    core_.TriggerNote(synth_handle, frequency_hz, duration_ms, velocity,
                      delay_ms);
  }

  void CancelScheduledNotes(int32_t synth_handle) {
    core_.CancelScheduledNotes(synth_handle);
  }

  void Panic() { core_.Panic(); }

  void DisposeSynth(int32_t synth_handle) { core_.DisposeSynth(synth_handle); }

 private:
  void OpenWaveOut() {
    buffer_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (buffer_event_ == nullptr) {
      throw std::runtime_error("Failed to create Windows audio buffer event.");
    }

    WAVEFORMATEX format = {};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = static_cast<WORD>(kChannels);
    format.nSamplesPerSec = kDefaultSampleRate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;

    const MMRESULT result = waveOutOpen(
        &wave_out_, WAVE_MAPPER, &format,
        reinterpret_cast<DWORD_PTR>(buffer_event_), 0, CALLBACK_EVENT);
    if (result != MMSYSERR_NOERROR) {
      CloseWaveOut();
      throw std::runtime_error("Failed to open Windows audio output.");
    }

    for (size_t i = 0; i < kBufferCount; ++i) {
      buffers_[i].resize(kBufferFrames * kChannels);
      headers_[i] = {};
      headers_[i].lpData = reinterpret_cast<LPSTR>(buffers_[i].data());
      headers_[i].dwBufferLength =
          static_cast<DWORD>(buffers_[i].size() * sizeof(int16_t));
      if (waveOutPrepareHeader(wave_out_, &headers_[i], sizeof(WAVEHDR)) !=
          MMSYSERR_NOERROR) {
        CloseWaveOut();
        throw std::runtime_error("Failed to prepare Windows audio buffer.");
      }
      core_.FillStereoBuffer(buffers_[i].data(), kBufferFrames);
      if (waveOutWrite(wave_out_, &headers_[i], sizeof(WAVEHDR)) !=
          MMSYSERR_NOERROR) {
        CloseWaveOut();
        throw std::runtime_error("Failed to submit initial Windows audio buffer.");
      }
    }
  }

  void CloseWaveOut() {
    if (wave_out_ != nullptr) {
      waveOutReset(wave_out_);
      for (auto& header : headers_) {
        if (header.dwFlags & WHDR_PREPARED) {
          waveOutUnprepareHeader(wave_out_, &header, sizeof(WAVEHDR));
        }
        header = {};
      }
      waveOutClose(wave_out_);
      wave_out_ = nullptr;
    }
    if (buffer_event_ != nullptr) {
      CloseHandle(buffer_event_);
      buffer_event_ = nullptr;
    }
  }

  void RenderLoop() {
    try {
      while (core_.IsRunning()) {
        bool submitted = false;
        for (size_t i = 0; i < kBufferCount; ++i) {
          if ((headers_[i].dwFlags & WHDR_DONE) == 0) {
            continue;
          }
          core_.FillStereoBuffer(buffers_[i].data(), kBufferFrames);
          headers_[i].dwFlags &= ~WHDR_DONE;
          if (waveOutWrite(wave_out_, &headers_[i], sizeof(WAVEHDR)) !=
              MMSYSERR_NOERROR) {
            return;
          }
          submitted = true;
        }
        if (!submitted && buffer_event_ != nullptr) {
          WaitForSingleObject(buffer_event_, 20);
        }
      }
    } catch (...) {
    }
  }

  SynthCore core_{kDefaultSampleRate};
  HANDLE buffer_event_ = nullptr;
  HWAVEOUT wave_out_ = nullptr;
  std::array<WAVEHDR, kBufferCount> headers_{};
  std::array<std::vector<int16_t>, kBufferCount> buffers_{};
  std::thread scheduler_thread_;
  std::thread render_thread_;
};

thread_local std::string g_ffi_last_error;

void SetFfiLastError(const std::string& message) { g_ffi_last_error = message; }

template <typename Callback>
int32_t WrapFfiCall(Callback&& callback) {
  try {
    callback();
    g_ffi_last_error.clear();
    return 1;
  } catch (const std::exception& error) {
    SetFfiLastError(error.what());
    return 0;
  } catch (...) {
    SetFfiLastError("Unknown FFI error.");
    return 0;
  }
}

WindowsSynthKitEngine& GetEngine() {
  static WindowsSynthKitEngine engine;
  return engine;
}

}  // namespace

// static
void SynthKitPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarWindows* registrar) {
  auto plugin = std::make_unique<SynthKitPlugin>();
  registrar->AddPlugin(std::move(plugin));
}

SynthKitPlugin::SynthKitPlugin() = default;

SynthKitPlugin::~SynthKitPlugin() = default;

}  // namespace synthkit

extern "C" {

__declspec(dllexport) int32_t synthkit_ffi_is_supported() { return 1; }

__declspec(dllexport) int32_t synthkit_ffi_get_backend_name() {
  synthkit::SetFfiLastError("ffi-windows");
  return 1;
}

__declspec(dllexport) const char* synthkit_ffi_last_error_message() {
  return synthkit::g_ffi_last_error.c_str();
}

__declspec(dllexport) int32_t synthkit_ffi_initialize(double master_volume) {
  return synthkit::WrapFfiCall(
      [&]() { synthkit::GetEngine().Initialize(master_volume); });
}

__declspec(dllexport) void synthkit_ffi_dispose_engine() {
  synthkit::GetEngine().Dispose();
}

__declspec(dllexport) int32_t synthkit_ffi_set_master_volume(double volume) {
  return synthkit::WrapFfiCall(
      [&]() { synthkit::GetEngine().SetMasterVolume(volume); });
}

__declspec(dllexport) int32_t synthkit_ffi_create_synth(
    int32_t waveform, double volume, int32_t attack_ms, int32_t decay_ms,
    double sustain, int32_t release_ms, int32_t filter_enabled,
    double cutoff_hz) {
  int32_t synth_handle = 0;
  const auto spec = synthkit::ParseSynthSpec(
      waveform, volume, attack_ms, decay_ms, sustain, release_ms,
      filter_enabled, cutoff_hz);
  const int32_t status = synthkit::WrapFfiCall([&]() {
    synth_handle = synthkit::GetEngine().CreateSynth(spec);
  });
  return status == 1 ? synth_handle : 0;
}

__declspec(dllexport) int32_t synthkit_ffi_update_synth(
    int32_t synth_handle, int32_t waveform, double volume, int32_t attack_ms,
    int32_t decay_ms, double sustain, int32_t release_ms,
    int32_t filter_enabled, double cutoff_hz) {
  const auto spec = synthkit::ParseSynthSpec(
      waveform, volume, attack_ms, decay_ms, sustain, release_ms,
      filter_enabled, cutoff_hz);
  return synthkit::WrapFfiCall([&]() {
    synthkit::GetEngine().UpdateSynth(synth_handle, spec);
  });
}

__declspec(dllexport) int32_t synthkit_ffi_trigger_note(
    int32_t synth_handle, double frequency_hz, int32_t duration_ms,
    double velocity, int32_t delay_ms) {
  return synthkit::WrapFfiCall([&]() {
    synthkit::GetEngine().TriggerNote(synth_handle, frequency_hz, duration_ms,
                                      velocity, delay_ms);
  });
}

__declspec(dllexport) int32_t synthkit_ffi_cancel_scheduled_notes(
    int32_t synth_handle) {
  return synthkit::WrapFfiCall([&]() {
    synthkit::GetEngine().CancelScheduledNotes(synth_handle);
  });
}

__declspec(dllexport) int32_t synthkit_ffi_panic() {
  return synthkit::WrapFfiCall([&]() { synthkit::GetEngine().Panic(); });
}

__declspec(dllexport) int32_t synthkit_ffi_dispose_synth(
    int32_t synth_handle) {
  return synthkit::WrapFfiCall([&]() {
    synthkit::GetEngine().DisposeSynth(synth_handle);
  });
}

}
