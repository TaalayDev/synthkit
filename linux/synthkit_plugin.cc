#include "include/synthkit/synth_kit_plugin.h"

#include <alsa/asoundlib.h>
#include <errno.h>
#include <flutter_linux/flutter_linux.h>
#include <gtk/gtk.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "synthkit_dsp.hpp"

#define SYNTHKIT_PLUGIN(obj)                                         \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), synth_kit_plugin_get_type(),    \
                              SynthKitPlugin))

struct _SynthKitPlugin {
  GObject parent_instance;
};

G_DEFINE_TYPE(SynthKitPlugin, synth_kit_plugin, g_object_get_type())

namespace {

using synthkit::dsp::kChannels;
using synthkit::dsp::kDefaultSampleRate;
using synthkit::dsp::ParseSynthSpec;
using synthkit::dsp::SynthCore;
using synthkit::dsp::SynthSpec;

constexpr size_t kBufferFrames = 512;

std::runtime_error AlsaError(const std::string& context, int code) {
  return std::runtime_error(context + ": " + std::string(snd_strerror(code)));
}

class LinuxSynthKitEngine {
 public:
  LinuxSynthKitEngine() = default;

  ~LinuxSynthKitEngine() {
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

    OpenPcmDevice();
    core_.SetRunning(true);
    scheduler_thread_ = std::thread([this]() { core_.SchedulerLoop(); });
    render_thread_ = std::thread([this]() { RenderLoop(); });
  }

  void Dispose() {
    snd_pcm_t* pcm_handle = nullptr;
    const bool was_running = core_.IsRunning();
    core_.ResetAll();

    {
      std::lock_guard<std::mutex> lock(pcm_mutex_);
      pcm_handle = pcm_handle_;
    }

    if (!was_running && pcm_handle == nullptr) {
      return;
    }

    if (pcm_handle != nullptr) {
      snd_pcm_drop(pcm_handle);
    }

    if (scheduler_thread_.joinable()) {
      scheduler_thread_.join();
    }
    if (render_thread_.joinable()) {
      render_thread_.join();
    }

    {
      std::lock_guard<std::mutex> lock(pcm_mutex_);
      pcm_handle = pcm_handle_;
      pcm_handle_ = nullptr;
    }
    if (pcm_handle != nullptr) {
      snd_pcm_close(pcm_handle);
    }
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
  void OpenPcmDevice() {
    snd_pcm_t* pcm_handle = nullptr;
    int error = snd_pcm_open(&pcm_handle, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (error < 0) {
      throw AlsaError("Failed to open the default ALSA playback device", error);
    }

    error = snd_pcm_set_params(
        pcm_handle, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
        kChannels, kDefaultSampleRate, 1, 50000);
    if (error < 0) {
      snd_pcm_close(pcm_handle);
      throw AlsaError("Failed to configure the ALSA playback device", error);
    }

    error = snd_pcm_prepare(pcm_handle);
    if (error < 0) {
      snd_pcm_close(pcm_handle);
      throw AlsaError("Failed to prepare the ALSA playback device", error);
    }

    std::lock_guard<std::mutex> lock(pcm_mutex_);
    pcm_handle_ = pcm_handle;
  }

  void RenderLoop() {
    try {
      std::vector<int16_t> buffer(kBufferFrames * kChannels);
      while (core_.IsRunning()) {
        core_.FillStereoBuffer(buffer.data(), kBufferFrames);
        WriteFrames(buffer.data(), kBufferFrames);
      }
    } catch (...) {
    }
  }

  void WriteFrames(const int16_t* data, size_t frame_count) {
    snd_pcm_t* pcm_handle = nullptr;
    {
      std::lock_guard<std::mutex> lock(pcm_mutex_);
      pcm_handle = pcm_handle_;
    }
    if (pcm_handle == nullptr) {
      return;
    }

    size_t offset = 0;
    while (offset < frame_count && core_.IsRunning()) {
      const snd_pcm_sframes_t written = snd_pcm_writei(
          pcm_handle, data + (offset * kChannels), frame_count - offset);
      if (written > 0) {
        offset += static_cast<size_t>(written);
        continue;
      }

      if (written == -EAGAIN) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }

      const int recovered =
          snd_pcm_recover(pcm_handle, static_cast<int>(written), 1);
      if (recovered >= 0) {
        continue;
      }

      if (!core_.IsRunning()) {
        return;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  SynthCore core_{kDefaultSampleRate};
  std::mutex pcm_mutex_;
  snd_pcm_t* pcm_handle_ = nullptr;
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

LinuxSynthKitEngine& GetEngine() {
  static LinuxSynthKitEngine engine;
  return engine;
}

}  // namespace

static void synth_kit_plugin_dispose(GObject* object) {
  G_OBJECT_CLASS(synth_kit_plugin_parent_class)->dispose(object);
}

static void synth_kit_plugin_class_init(SynthKitPluginClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = synth_kit_plugin_dispose;
}

static void synth_kit_plugin_init(SynthKitPlugin* self) {}

void synth_kit_plugin_register_with_registrar(FlPluginRegistrar* registrar) {
  SynthKitPlugin* plugin =
      SYNTHKIT_PLUGIN(g_object_new(synth_kit_plugin_get_type(), nullptr));
  g_object_unref(plugin);
}

extern "C" {

__attribute__((visibility("default"))) int32_t synthkit_ffi_is_supported() {
  return 1;
}

__attribute__((visibility("default"))) int32_t synthkit_ffi_get_backend_name() {
  SetFfiLastError("ffi-linux");
  return 1;
}

__attribute__((visibility("default"))) const char*
synthkit_ffi_last_error_message() {
  return g_ffi_last_error.c_str();
}

__attribute__((visibility("default"))) int32_t synthkit_ffi_initialize(
    double master_volume) {
  return WrapFfiCall([&]() { GetEngine().Initialize(master_volume); });
}

__attribute__((visibility("default"))) void synthkit_ffi_dispose_engine() {
  GetEngine().Dispose();
}

__attribute__((visibility("default"))) int32_t synthkit_ffi_set_master_volume(
    double volume) {
  return WrapFfiCall([&]() { GetEngine().SetMasterVolume(volume); });
}

__attribute__((visibility("default"))) int32_t synthkit_ffi_create_synth(
    int32_t waveform, double volume, int32_t attack_ms, int32_t decay_ms,
    double sustain, int32_t release_ms, int32_t filter_enabled,
    double cutoff_hz) {
  int32_t synth_handle = 0;
  const auto spec = ParseSynthSpec(waveform, volume, attack_ms, decay_ms,
                                   sustain, release_ms, filter_enabled,
                                   cutoff_hz);
  const int32_t status =
      WrapFfiCall([&]() { synth_handle = GetEngine().CreateSynth(spec); });
  return status == 1 ? synth_handle : 0;
}

__attribute__((visibility("default"))) int32_t synthkit_ffi_update_synth(
    int32_t synth_handle, int32_t waveform, double volume, int32_t attack_ms,
    int32_t decay_ms, double sustain, int32_t release_ms,
    int32_t filter_enabled, double cutoff_hz) {
  const auto spec = ParseSynthSpec(waveform, volume, attack_ms, decay_ms,
                                   sustain, release_ms, filter_enabled,
                                   cutoff_hz);
  return WrapFfiCall(
      [&]() { GetEngine().UpdateSynth(synth_handle, spec); });
}

__attribute__((visibility("default"))) int32_t synthkit_ffi_trigger_note(
    int32_t synth_handle, double frequency_hz, int32_t duration_ms,
    double velocity, int32_t delay_ms) {
  return WrapFfiCall([&]() {
    GetEngine().TriggerNote(synth_handle, frequency_hz, duration_ms, velocity,
                            delay_ms);
  });
}

__attribute__((visibility("default"))) int32_t
synthkit_ffi_cancel_scheduled_notes(int32_t synth_handle) {
  return WrapFfiCall(
      [&]() { GetEngine().CancelScheduledNotes(synth_handle); });
}

__attribute__((visibility("default"))) int32_t synthkit_ffi_panic() {
  return WrapFfiCall([&]() { GetEngine().Panic(); });
}

__attribute__((visibility("default"))) int32_t synthkit_ffi_dispose_synth(
    int32_t synth_handle) {
  return WrapFfiCall([&]() { GetEngine().DisposeSynth(synth_handle); });
}

}
