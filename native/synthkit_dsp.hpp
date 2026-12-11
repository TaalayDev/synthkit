#ifndef SYNTHKIT_NATIVE_SYNTHKIT_DSP_HPP_
#define SYNTHKIT_NATIVE_SYNTHKIT_DSP_HPP_

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace synthkit::dsp {

constexpr int kDefaultSampleRate = 44100;
constexpr int kChannels = 2;
constexpr size_t kMaxVoices = 32;
constexpr double kPi = 3.14159265358979323846;

enum class Waveform : int32_t {
  kSine = 0,
  kSquare = 1,
  kTriangle = 2,
  kSawtooth = 3,
};

struct EnvelopeSpec {
  int attack_ms = 10;
  int decay_ms = 120;
  double sustain = 0.75;
  int release_ms = 240;
};

struct FilterSpec {
  bool enabled = false;
  double cutoff_hz = 1800.0;
};

struct SynthSpec {
  Waveform waveform = Waveform::kSine;
  double volume = 0.8;
  EnvelopeSpec envelope;
  FilterSpec filter;
};

inline SynthSpec ParseSynthSpec(int32_t waveform, double volume,
                                int32_t attack_ms, int32_t decay_ms,
                                double sustain, int32_t release_ms,
                                int32_t filter_enabled, double cutoff_hz) {
  SynthSpec spec;
  switch (waveform) {
    case 1:
      spec.waveform = Waveform::kSquare;
      break;
    case 2:
      spec.waveform = Waveform::kTriangle;
      break;
    case 3:
      spec.waveform = Waveform::kSawtooth;
      break;
    default:
      spec.waveform = Waveform::kSine;
      break;
  }
  spec.volume = std::clamp(volume, 0.0, 1.0);
  spec.envelope.attack_ms = std::max(0, attack_ms);
  spec.envelope.decay_ms = std::max(0, decay_ms);
  spec.envelope.sustain = std::clamp(sustain, 0.0, 1.0);
  spec.envelope.release_ms = std::max(0, release_ms);
  spec.filter.enabled = filter_enabled != 0;
  spec.filter.cutoff_hz = cutoff_hz;
  return spec;
}

// 2-sample PolyBLEP residual for band-limited square and sawtooth oscillators.
inline double PolyBlep(double t, double dt) {
  if (dt <= 0.0) {
    return 0.0;
  }
  if (t < dt) {
    t /= dt;
    return t + t - t * t - 1.0;
  }
  if (t > 1.0 - dt) {
    t = (t - 1.0) / dt;
    return t * t + t + t + 1.0;
  }
  return 0.0;
}

// Transparent linear gain below 0.85, C1-continuous tanh soft-knee above 0.85.
inline double SoftClip(double x) {
  constexpr double kThreshold = 0.85;
  const double abs_x = std::abs(x);
  if (abs_x <= kThreshold) {
    return x;
  }
  const double headroom = 1.0 - kThreshold;
  const double shaped =
      kThreshold + headroom * std::tanh((abs_x - kThreshold) / headroom);
  return x < 0.0 ? -shaped : shaped;
}

class Voice {
 public:
  enum class Stage {
    kIdle,
    kAttack,
    kDecay,
    kSustain,
    kRelease,
  };

  Voice() = default;

  void Start(const SynthSpec& spec, double frequency_hz, int duration_ms,
             double velocity, int sample_rate, uint64_t birth_order) {
    sample_rate_ = std::max(1, sample_rate);
    birth_order_ = birth_order;
    waveform_ = spec.waveform;
    filter_enabled_ = spec.filter.enabled;

    const double max_cutoff = static_cast<double>(sample_rate_) * 0.45;
    const double cutoff_hz = std::clamp(spec.filter.cutoff_hz, 20.0, max_cutoff);
    if (filter_enabled_) {
      const double dt = 1.0 / static_cast<double>(sample_rate_);
      const double rc = 1.0 / (2.0 * kPi * cutoff_hz);
      lowpass_alpha_ = dt / (rc + dt);
    } else {
      lowpass_alpha_ = 1.0;
    }

    attack_frames_ = FramesForMs(spec.envelope.attack_ms);
    decay_frames_ = FramesForMs(spec.envelope.decay_ms);
    sustain_ = std::clamp(spec.envelope.sustain, 0.0, 1.0);
    release_frames_ = FramesForMs(spec.envelope.release_ms);
    release_after_frames_ = FramesForMs(std::max(1, duration_ms));

    frequency_hz_ = std::clamp(frequency_hz, 1.0,
                               static_cast<double>(sample_rate_) * 0.49);
    amplitude_ =
        std::clamp(velocity, 0.0, 1.0) * std::clamp(spec.volume, 0.0, 1.0);

    phase_ = 0.0;
    filter_state_ = 0.0;
    active_frames_ = 0;
    current_level_ = 0.0;
    release_triggered_ = false;
    stage_frame_index_ = 0;
    stage_frame_count_ = 0;
    stage_start_level_ = 0.0;
    stage_end_level_ = 0.0;

    BeginAttack();
  }

  void Reset() {
    stage_ = Stage::kIdle;
    current_level_ = 0.0;
    filter_state_ = 0.0;
    phase_ = 0.0;
    active_frames_ = 0;
    release_triggered_ = false;
  }

  bool IsActive() const { return stage_ != Stage::kIdle; }
  bool IsReleasing() const { return stage_ == Stage::kRelease; }
  uint64_t BirthOrder() const { return birth_order_; }
  double CurrentLevel() const { return current_level_; }

  double NextSample() {
    if (stage_ == Stage::kIdle) {
      return 0.0;
    }

    if (!release_triggered_ && active_frames_ >= release_after_frames_) {
      BeginRelease();
    }

    if (stage_ == Stage::kIdle) {
      return 0.0;
    }

    const double envelope = NextEnvelopeLevel();
    const double dt = frequency_hz_ / static_cast<double>(sample_rate_);
    double oscillator = 0.0;

    switch (waveform_) {
      case Waveform::kSquare: {
        double value = phase_ < 0.5 ? 1.0 : -1.0;
        value += PolyBlep(phase_, dt);
        double shifted = phase_ + 0.5;
        if (shifted >= 1.0) {
          shifted -= 1.0;
        }
        value -= PolyBlep(shifted, dt);
        oscillator = value;
        break;
      }
      case Waveform::kTriangle:
        oscillator = 1.0 - 4.0 * std::abs(phase_ - 0.5);
        break;
      case Waveform::kSawtooth:
        oscillator = ((2.0 * phase_) - 1.0) - PolyBlep(phase_, dt);
        break;
      case Waveform::kSine:
      default:
        oscillator = std::sin(phase_ * 2.0 * kPi);
        break;
    }

    phase_ += dt;
    if (phase_ >= 1.0) {
      phase_ -= std::floor(phase_);
    }

    const double dry = oscillator * envelope * amplitude_;
    double wet = dry;
    if (filter_enabled_) {
      filter_state_ += lowpass_alpha_ * (dry - filter_state_);
      wet = filter_state_;
    }

    ++active_frames_;
    return wet;
  }

 private:
  int64_t FramesForMs(int ms) const {
    if (ms <= 0) {
      return 0;
    }
    return static_cast<int64_t>(
        std::llround((static_cast<double>(ms) / 1000.0) *
                     static_cast<double>(sample_rate_)));
  }

  void BeginAttack() {
    if (attack_frames_ <= 0) {
      current_level_ = 1.0;
      BeginDecay();
      return;
    }
    stage_ = Stage::kAttack;
    stage_frame_index_ = 0;
    stage_frame_count_ = attack_frames_;
    stage_start_level_ = 0.0;
    stage_end_level_ = 1.0;
  }

  void BeginDecay() {
    if (decay_frames_ <= 0) {
      current_level_ = sustain_;
      stage_ = Stage::kSustain;
      stage_frame_index_ = 0;
      stage_frame_count_ = 0;
      return;
    }
    stage_ = Stage::kDecay;
    stage_frame_index_ = 0;
    stage_frame_count_ = decay_frames_;
    stage_start_level_ = current_level_;
    stage_end_level_ = sustain_;
  }

  void BeginRelease() {
    release_triggered_ = true;
    if (release_frames_ <= 0) {
      current_level_ = 0.0;
      stage_ = Stage::kIdle;
      stage_frame_index_ = 0;
      stage_frame_count_ = 0;
      return;
    }
    stage_ = Stage::kRelease;
    stage_frame_index_ = 0;
    stage_frame_count_ = release_frames_;
    stage_start_level_ = current_level_;
    stage_end_level_ = 0.0;
  }

  void AdvanceStage() {
    switch (stage_) {
      case Stage::kAttack:
        BeginDecay();
        break;
      case Stage::kDecay:
        stage_ = Stage::kSustain;
        stage_frame_index_ = 0;
        stage_frame_count_ = 0;
        break;
      case Stage::kRelease:
        stage_ = Stage::kIdle;
        current_level_ = 0.0;
        stage_frame_index_ = 0;
        stage_frame_count_ = 0;
        break;
      case Stage::kIdle:
      case Stage::kSustain:
        break;
    }
  }

  double NextEnvelopeLevel() {
    switch (stage_) {
      case Stage::kIdle:
        return 0.0;
      case Stage::kSustain:
        current_level_ = sustain_;
        return current_level_;
      case Stage::kAttack:
      case Stage::kDecay:
      case Stage::kRelease: {
        if (stage_frame_count_ <= 0) {
          AdvanceStage();
          return current_level_;
        }
        const double progress = static_cast<double>(stage_frame_index_ + 1) /
                                static_cast<double>(stage_frame_count_);
        current_level_ =
            stage_start_level_ + ((stage_end_level_ - stage_start_level_) * progress);
        ++stage_frame_index_;
        if (stage_frame_index_ >= stage_frame_count_) {
          current_level_ = stage_end_level_;
          AdvanceStage();
        }
        return current_level_;
      }
    }
    return 0.0;
  }

  int sample_rate_ = kDefaultSampleRate;
  uint64_t birth_order_ = 0;
  Waveform waveform_ = Waveform::kSine;
  bool filter_enabled_ = false;
  double lowpass_alpha_ = 1.0;
  int64_t attack_frames_ = 0;
  int64_t decay_frames_ = 0;
  double sustain_ = 0.75;
  int64_t release_frames_ = 0;
  int64_t release_after_frames_ = 0;
  double frequency_hz_ = 440.0;
  double amplitude_ = 0.8;
  double phase_ = 0.0;
  double filter_state_ = 0.0;
  int64_t active_frames_ = 0;
  double current_level_ = 0.0;
  bool release_triggered_ = false;
  Stage stage_ = Stage::kIdle;
  int64_t stage_frame_index_ = 0;
  int64_t stage_frame_count_ = 0;
  double stage_start_level_ = 0.0;
  double stage_end_level_ = 0.0;
};

class VoicePool {
 public:
  void Trigger(const SynthSpec& spec, double frequency_hz, int duration_ms,
               double velocity, int sample_rate = kDefaultSampleRate) {
    size_t target_index = kMaxVoices;

    // 1. Prefer any inactive slot.
    for (size_t i = 0; i < kMaxVoices; ++i) {
      if (!voices_[i].IsActive()) {
        target_index = i;
        break;
      }
    }

    // 2. Otherwise steal the oldest releasing voice, or the oldest active voice.
    if (target_index == kMaxVoices) {
      size_t oldest_releasing = kMaxVoices;
      uint64_t oldest_releasing_birth = std::numeric_limits<uint64_t>::max();
      size_t oldest_any = 0;
      uint64_t oldest_any_birth = std::numeric_limits<uint64_t>::max();

      for (size_t i = 0; i < kMaxVoices; ++i) {
        const uint64_t birth = voices_[i].BirthOrder();
        if (voices_[i].IsReleasing() && birth < oldest_releasing_birth) {
          oldest_releasing_birth = birth;
          oldest_releasing = i;
        }
        if (birth < oldest_any_birth) {
          oldest_any_birth = birth;
          oldest_any = i;
        }
      }
      target_index =
          oldest_releasing != kMaxVoices ? oldest_releasing : oldest_any;
    }

    voices_[target_index].Start(spec, frequency_hz, duration_ms, velocity,
                                sample_rate, ++next_birth_order_);
  }

  void Clear() {
    for (auto& voice : voices_) {
      voice.Reset();
    }
  }

  size_t ActiveCount() const {
    size_t count = 0;
    for (const auto& voice : voices_) {
      if (voice.IsActive()) {
        ++count;
      }
    }
    return count;
  }

  void RenderStereoInt16(int16_t* buffer, size_t frame_count,
                         double master_volume) {
    const double gain = std::clamp(master_volume, 0.0, 1.0);
    for (size_t frame = 0; frame < frame_count; ++frame) {
      double mixed = 0.0;
      for (auto& voice : voices_) {
        if (voice.IsActive()) {
          mixed += voice.NextSample();
        }
      }
      const double shaped = SoftClip(mixed * gain);
      const double clamped = std::clamp(shaped, -1.0, 1.0);
      const int16_t encoded =
          static_cast<int16_t>(clamped * static_cast<double>(INT16_MAX));
      buffer[frame * kChannels] = encoded;
      buffer[frame * kChannels + 1] = encoded;
    }
  }

 private:
  std::array<Voice, kMaxVoices> voices_{};
  uint64_t next_birth_order_ = 0;
};

struct ScheduledNote {
  int32_t synth_handle = 0;
  SynthSpec spec;
  double frequency_hz = 440.0;
  int duration_ms = 500;
  double velocity = 1.0;
  std::chrono::steady_clock::time_point due_at;
};

class SynthCore {
 public:
  explicit SynthCore(int sample_rate = kDefaultSampleRate)
      : sample_rate_(std::max(1, sample_rate)) {}

  void SetSampleRate(int sample_rate) {
    std::lock_guard<std::mutex> lock(mutex_);
    sample_rate_ = std::max(1, sample_rate);
  }

  int SampleRate() {
    std::lock_guard<std::mutex> lock(mutex_);
    return sample_rate_;
  }

  void SetMasterVolume(double volume) {
    std::lock_guard<std::mutex> lock(mutex_);
    master_volume_ = std::clamp(volume, 0.0, 1.0);
  }

  double MasterVolume() {
    std::lock_guard<std::mutex> lock(mutex_);
    return master_volume_;
  }

  void SetRunning(bool running) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = running;
    }
    cv_.notify_all();
  }

  bool IsRunning() {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
  }

  int32_t CreateSynth(const SynthSpec& spec) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int32_t handle = next_synth_handle_++;
    synths_[handle] = spec;
    return handle;
  }

  void UpdateSynth(int32_t synth_handle, const SynthSpec& spec) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = synths_.find(synth_handle);
    if (it == synths_.end()) {
      throw std::runtime_error("Unknown ffi synth handle: " +
                               std::to_string(synth_handle));
    }
    it->second = spec;
  }

  void TriggerNote(int32_t synth_handle, double frequency_hz, int duration_ms,
                   double velocity, int delay_ms) {
    if (!std::isfinite(frequency_hz) || frequency_hz <= 0.0) {
      throw std::runtime_error("Frequency must be greater than zero.");
    }
    if (duration_ms < 0) {
      throw std::runtime_error("Duration cannot be negative.");
    }
    if (delay_ms < 0) {
      throw std::runtime_error("Delay cannot be negative.");
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = synths_.find(synth_handle);
      if (it == synths_.end()) {
        throw std::runtime_error("Unknown ffi synth handle: " +
                                 std::to_string(synth_handle));
      }

      const double clamped_velocity = std::clamp(velocity, 0.0, 1.0);
      if (delay_ms <= 0) {
        voices_.Trigger(it->second, frequency_hz, duration_ms, clamped_velocity,
                        sample_rate_);
        return;
      }

      ScheduledNote note;
      note.synth_handle = synth_handle;
      note.spec = it->second;
      note.frequency_hz = frequency_hz;
      note.duration_ms = duration_ms;
      note.velocity = clamped_velocity;
      note.due_at = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(delay_ms);
      scheduled_.push_back(note);
    }
    cv_.notify_all();
  }

  void CancelScheduledNotes(int32_t synth_handle) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (synth_handle < 0) {
        scheduled_.clear();
      } else {
        scheduled_.erase(
            std::remove_if(scheduled_.begin(), scheduled_.end(),
                           [&](const ScheduledNote& note) {
                             return note.synth_handle == synth_handle;
                           }),
            scheduled_.end());
      }
    }
    cv_.notify_all();
  }

  void Panic() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      scheduled_.clear();
      voices_.Clear();
    }
    cv_.notify_all();
  }

  void DisposeSynth(int32_t synth_handle) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      synths_.erase(synth_handle);
      scheduled_.erase(
          std::remove_if(scheduled_.begin(), scheduled_.end(),
                         [&](const ScheduledNote& note) {
                           return note.synth_handle == synth_handle;
                         }),
          scheduled_.end());
    }
    cv_.notify_all();
  }

  void ResetAll() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = false;
      synths_.clear();
      scheduled_.clear();
      voices_.Clear();
    }
    cv_.notify_all();
  }

  void FillStereoBuffer(int16_t* buffer, size_t frame_count) {
    std::lock_guard<std::mutex> lock(mutex_);
    voices_.RenderStereoInt16(buffer, frame_count, master_volume_);
  }

  size_t ActiveVoiceCount() {
    std::lock_guard<std::mutex> lock(mutex_);
    return voices_.ActiveCount();
  }

  size_t ScheduledNoteCount() {
    std::lock_guard<std::mutex> lock(mutex_);
    return scheduled_.size();
  }

  void SchedulerLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (running_) {
      if (scheduled_.empty()) {
        cv_.wait(lock, [&] { return !running_ || !scheduled_.empty(); });
        continue;
      }

      const auto next_it = std::min_element(
          scheduled_.begin(), scheduled_.end(),
          [](const ScheduledNote& left, const ScheduledNote& right) {
            return left.due_at < right.due_at;
          });

      const auto next_due_at = next_it->due_at;
      cv_.wait_until(lock, next_due_at);
      if (!running_) {
        continue;
      }

      const auto now = std::chrono::steady_clock::now();
      for (auto it = scheduled_.begin(); it != scheduled_.end();) {
        if (it->due_at <= now) {
          voices_.Trigger(it->spec, it->frequency_hz, it->duration_ms,
                          it->velocity, sample_rate_);
          it = scheduled_.erase(it);
        } else {
          ++it;
        }
      }
    }
  }

 private:
  int sample_rate_ = kDefaultSampleRate;
  std::mutex mutex_;
  std::condition_variable cv_;
  bool running_ = false;
  double master_volume_ = 0.8;
  int32_t next_synth_handle_ = 1;
  std::unordered_map<int32_t, SynthSpec> synths_;
  std::vector<ScheduledNote> scheduled_;
  VoicePool voices_;
};

}  // namespace synthkit::dsp

#endif  // SYNTHKIT_NATIVE_SYNTHKIT_DSP_HPP_
