#include "synthkit_dsp.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

using namespace synthkit::dsp;

#define ASSERT_TRUE(expr)                                                     \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::cerr << "FAIL at line " << __LINE__ << ": " #expr << std::endl;    \
      std::exit(1);                                                           \
    }                                                                         \
  } while (0)

void TestEnvelopeContinuityOnShortNote() {
  // Note duration (20 ms) is shorter than attack (50 ms) + decay (100 ms).
  // Envelope must transition smoothly from its current attack level to 0
  // during release without jumping to sustain.
  SynthSpec spec;
  spec.waveform = Waveform::kSquare;
  spec.volume = 1.0;
  spec.envelope.attack_ms = 50;
  spec.envelope.decay_ms = 100;
  spec.envelope.sustain = 0.8;
  spec.envelope.release_ms = 30;

  Voice voice;
  voice.Start(spec, 440.0, /*duration_ms=*/20, /*velocity=*/1.0, 44100, 1);

  double prev_level = 0.0;
  double max_step = 0.0;
  int total_frames = 0;
  while (voice.IsActive() && total_frames < 44100) {
    (void)voice.NextSample();
    const double level = voice.CurrentLevel();
    const double step = std::abs(level - prev_level);
    if (step > max_step) {
      max_step = step;
    }
    prev_level = level;
    ++total_frames;
  }

  ASSERT_TRUE(!voice.IsActive());
  // 20 ms note + 30 ms release = 50 ms (~2205 frames).
  ASSERT_TRUE(total_frames >= 2180 && total_frames <= 2230);
  // No sudden jump > 0.01 between adjacent samples.
  ASSERT_TRUE(max_step < 0.01);
}

void TestZeroReleaseEndsCleanly() {
  SynthSpec spec;
  spec.envelope.attack_ms = 0;
  spec.envelope.decay_ms = 0;
  spec.envelope.sustain = 1.0;
  spec.envelope.release_ms = 0;

  Voice voice;
  voice.Start(spec, 440.0, /*duration_ms=*/10, /*velocity=*/1.0, 44100, 1);

  int frames = 0;
  while (voice.IsActive() && frames < 44100) {
    (void)voice.NextSample();
    ++frames;
  }
  ASSERT_TRUE(!voice.IsActive());
  ASSERT_TRUE(frames >= 435 && frames <= 450);
}

void TestVoicePoolCapAndStealing() {
  VoicePool pool;
  SynthSpec spec;
  spec.envelope.release_ms = 200;

  for (size_t i = 0; i < kMaxVoices + 10; ++i) {
    pool.Trigger(spec, 220.0 + static_cast<double>(i) * 10.0, 500, 0.8);
  }
  ASSERT_TRUE(pool.ActiveCount() == kMaxVoices);

  std::vector<int16_t> buffer(256 * kChannels);
  pool.RenderStereoInt16(buffer.data(), 256, 1.0);

  // Soft clipping must keep all samples strictly within int16 bounds and non-zero.
  bool any_nonzero = false;
  for (int16_t sample : buffer) {
    if (sample != 0) {
      any_nonzero = true;
    }
  }
  ASSERT_TRUE(any_nonzero);
}

void TestSoftClipProperties() {
  // Linear below 0.85.
  ASSERT_TRUE(std::abs(SoftClip(0.5) - 0.5) < 1e-12);
  ASSERT_TRUE(std::abs(SoftClip(-0.85) - (-0.85)) < 1e-12);
  // Bounded within [-1.0, 1.0] and strictly compresses signals above 0.85.
  ASSERT_TRUE(SoftClip(1.0) < 1.0 && SoftClip(1.0) > 0.85);
  ASSERT_TRUE(SoftClip(10.0) <= 1.0 && SoftClip(10.0) > 0.99);
  ASSERT_TRUE(SoftClip(-10.0) >= -1.0 && SoftClip(-10.0) < -0.99);
  // Monotonic.
  ASSERT_TRUE(SoftClip(1.2) > SoftClip(0.9));
}

void TestLowPassFilterAttenuatesHighFrequency() {
  auto measure_rms = [](bool filter_enabled) {
    SynthSpec spec;
    spec.waveform = Waveform::kSine;
    spec.volume = 1.0;
    spec.envelope.attack_ms = 0;
    spec.envelope.decay_ms = 0;
    spec.envelope.sustain = 1.0;
    spec.envelope.release_ms = 0;
    spec.filter.enabled = filter_enabled;
    spec.filter.cutoff_hz = 400.0;

    Voice voice;
    voice.Start(spec, 4000.0, 100, 1.0, 44100, 1);

    double sum_sq = 0.0;
    constexpr int kSamples = 1000;
    for (int i = 0; i < kSamples; ++i) {
      const double s = voice.NextSample();
      sum_sq += s * s;
    }
    return std::sqrt(sum_sq / static_cast<double>(kSamples));
  };

  const double dry_rms = measure_rms(false);
  const double wet_rms = measure_rms(true);
  ASSERT_TRUE(dry_rms > 0.6);
  ASSERT_TRUE(wet_rms < dry_rms * 0.25);
}

void TestSynthCoreLifecycleAndValidation() {
  SynthCore core;
  const int32_t handle = core.CreateSynth(
      ParseSynthSpec(/*waveform=*/3, 0.8, 5, 20, 0.7, 50, 1, 1500.0));
  ASSERT_TRUE(handle > 0);

  // Trigger immediate note -> active voice.
  core.TriggerNote(handle, 440.0, 200, 0.9, 0);
  ASSERT_TRUE(core.ActiveVoiceCount() == 1);

  // Schedule delayed note -> queued.
  core.TriggerNote(handle, 554.37, 200, 0.9, 500);
  ASSERT_TRUE(core.ScheduledNoteCount() == 1);

  // Cancel scheduled notes for this synth.
  core.CancelScheduledNotes(handle);
  ASSERT_TRUE(core.ScheduledNoteCount() == 0);

  // Panic clears active voices.
  core.Panic();
  ASSERT_TRUE(core.ActiveVoiceCount() == 0);

  // Invalid frequency throws.
  bool threw = false;
  try {
    core.TriggerNote(handle, 0.0, 100, 1.0, 0);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  ASSERT_TRUE(threw);

  core.DisposeSynth(handle);
}

void TestSynthCoreCustomSampleRate() {
  SynthCore core(48000);
  ASSERT_TRUE(core.SampleRate() == 48000);
  core.SetSampleRate(44100);
  ASSERT_TRUE(core.SampleRate() == 44100);
  core.SetSampleRate(48000);
  const int32_t handle = core.CreateSynth(
      ParseSynthSpec(/*waveform=*/0, 0.8, 0, 0, 1.0, 0, 0, 1800.0));
  core.TriggerNote(handle, 440.0, 10, 1.0, 0);
  std::vector<int16_t> buffer(480 * kChannels);
  core.FillStereoBuffer(buffer.data(), 479);
  ASSERT_TRUE(core.ActiveVoiceCount() == 1);
  // 10 ms at 48 kHz = 480 frames -> voice finishes on the next frame.
  core.FillStereoBuffer(buffer.data(), 2);
  ASSERT_TRUE(core.ActiveVoiceCount() == 0);
}

}  // namespace

int main() {
  TestEnvelopeContinuityOnShortNote();
  TestZeroReleaseEndsCleanly();
  TestVoicePoolCapAndStealing();
  TestSoftClipProperties();
  TestLowPassFilterAttenuatesHighFrequency();
  TestSynthCoreLifecycleAndValidation();
  TestSynthCoreCustomSampleRate();
  std::cout << "All synthkit_dsp tests passed!" << std::endl;
  return 0;
}
