#include <aaudio/AAudio.h>
#include <android/api-level.h>
#include <dlfcn.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "synthkit_dsp.hpp"

namespace {

using synthkit::dsp::kChannels;
using synthkit::dsp::kDefaultSampleRate;
using synthkit::dsp::ParseSynthSpec;
using synthkit::dsp::SynthCore;
using synthkit::dsp::SynthSpec;

constexpr size_t kBufferFrames = 256;

// Verified Android SDK constants (API 24+).
constexpr jint kAudioUsageMedia = 1;             // AudioAttributes.USAGE_MEDIA
constexpr jint kAudioContentTypeMusic = 2;       // AudioAttributes.CONTENT_TYPE_MUSIC
constexpr jint kChannelOutStereo = 12;           // AudioFormat.CHANNEL_OUT_STEREO
constexpr jint kEncodingPcm16Bit = 2;            // AudioFormat.ENCODING_PCM_16BIT
constexpr jint kAudioTrackModeStream = 1;        // AudioTrack.MODE_STREAM
constexpr jint kAudioTrackStateInitialized = 1;  // AudioTrack.STATE_INITIALIZED
constexpr jint kAudioTrackWriteBlocking = 0;     // AudioTrack.WRITE_BLOCKING

JavaVM* g_jvm = nullptr;
thread_local std::string g_last_error;

class ScopedEnv {
 public:
  ScopedEnv() {
    if (g_jvm == nullptr) {
      throw std::runtime_error("JavaVM is unavailable.");
    }
    const jint status =
        g_jvm->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
      if (g_jvm->AttachCurrentThread(&env_, nullptr) != JNI_OK) {
        throw std::runtime_error("Failed to attach the native audio thread.");
      }
      attached_ = true;
    } else if (status != JNI_OK) {
      throw std::runtime_error("Failed to acquire JNIEnv.");
    }
  }

  ~ScopedEnv() {
    if (attached_ && g_jvm != nullptr) {
      g_jvm->DetachCurrentThread();
    }
  }

  JNIEnv* get() const { return env_; }

 private:
  JNIEnv* env_ = nullptr;
  bool attached_ = false;
};

template <typename T>
class ScopedLocalRef {
 public:
  ScopedLocalRef(JNIEnv* env, T ref) : env_(env), ref_(ref) {}
  ~ScopedLocalRef() {
    if (env_ != nullptr && ref_ != nullptr) {
      env_->DeleteLocalRef(ref_);
    }
  }

  ScopedLocalRef(const ScopedLocalRef&) = delete;
  ScopedLocalRef& operator=(const ScopedLocalRef&) = delete;

  T get() const { return ref_; }
  explicit operator bool() const { return ref_ != nullptr; }

 private:
  JNIEnv* env_ = nullptr;
  T ref_ = nullptr;
};

// Dynamic AAudio loader so minSdk=24 builds have no link-time dependency on
// libaaudio.so while API 27+ devices get low-latency native audio without JNI
// in the render path.
struct AAudioApi {
  using CreateStreamBuilderFn = aaudio_result_t (*)(AAudioStreamBuilder**);
  using SetDirectionFn = void (*)(AAudioStreamBuilder*, aaudio_direction_t);
  using SetFormatFn = void (*)(AAudioStreamBuilder*, aaudio_format_t);
  using SetChannelCountFn = void (*)(AAudioStreamBuilder*, int32_t);
  using SetSharingModeFn = void (*)(AAudioStreamBuilder*, aaudio_sharing_mode_t);
  using SetPerformanceModeFn = void (*)(AAudioStreamBuilder*,
                                        aaudio_performance_mode_t);
  using SetUsageFn = void (*)(AAudioStreamBuilder*, aaudio_usage_t);
  using SetContentTypeFn = void (*)(AAudioStreamBuilder*,
                                    aaudio_content_type_t);
  using SetDataCallbackFn = void (*)(AAudioStreamBuilder*,
                                     AAudioStream_dataCallback, void*);
  using SetErrorCallbackFn = void (*)(AAudioStreamBuilder*,
                                      AAudioStream_errorCallback, void*);
  using OpenStreamFn = aaudio_result_t (*)(AAudioStreamBuilder*,
                                           AAudioStream**);
  using DeleteBuilderFn = aaudio_result_t (*)(AAudioStreamBuilder*);
  using RequestStartFn = aaudio_result_t (*)(AAudioStream*);
  using RequestStopFn = aaudio_result_t (*)(AAudioStream*);
  using CloseStreamFn = aaudio_result_t (*)(AAudioStream*);
  using GetSampleRateFn = int32_t (*)(AAudioStream*);
  using GetChannelCountFn = int32_t (*)(AAudioStream*);

  void* library = nullptr;
  CreateStreamBuilderFn create_stream_builder = nullptr;
  SetDirectionFn set_direction = nullptr;
  SetFormatFn set_format = nullptr;
  SetChannelCountFn set_channel_count = nullptr;
  SetSharingModeFn set_sharing_mode = nullptr;
  SetPerformanceModeFn set_performance_mode = nullptr;
  SetUsageFn set_usage = nullptr;
  SetContentTypeFn set_content_type = nullptr;
  SetDataCallbackFn set_data_callback = nullptr;
  SetErrorCallbackFn set_error_callback = nullptr;
  OpenStreamFn open_stream = nullptr;
  DeleteBuilderFn delete_builder = nullptr;
  RequestStartFn request_start = nullptr;
  RequestStopFn request_stop = nullptr;
  CloseStreamFn close_stream = nullptr;
  GetSampleRateFn get_sample_rate = nullptr;
  GetChannelCountFn get_channel_count = nullptr;

  bool Load() {
    if (library != nullptr) {
      return true;
    }
    if (android_get_device_api_level() < 27) {
      return false;
    }
    library = dlopen("libaaudio.so", RTLD_NOW);
    if (library == nullptr) {
      return false;
    }

    auto resolve = [&](auto& target, const char* name) {
      target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(
          dlsym(library, name));
      return target != nullptr;
    };

    const bool ok =
        resolve(create_stream_builder, "AAudio_createStreamBuilder") &&
        resolve(set_direction, "AAudioStreamBuilder_setDirection") &&
        resolve(set_format, "AAudioStreamBuilder_setFormat") &&
        resolve(set_channel_count, "AAudioStreamBuilder_setChannelCount") &&
        resolve(set_sharing_mode, "AAudioStreamBuilder_setSharingMode") &&
        resolve(set_performance_mode, "AAudioStreamBuilder_setPerformanceMode") &&
        resolve(set_data_callback, "AAudioStreamBuilder_setDataCallback") &&
        resolve(set_error_callback, "AAudioStreamBuilder_setErrorCallback") &&
        resolve(open_stream, "AAudioStreamBuilder_openStream") &&
        resolve(delete_builder, "AAudioStreamBuilder_delete") &&
        resolve(request_start, "AAudioStream_requestStart") &&
        resolve(request_stop, "AAudioStream_requestStop") &&
        resolve(close_stream, "AAudioStream_close") &&
        resolve(get_sample_rate, "AAudioStream_getSampleRate") &&
        resolve(get_channel_count, "AAudioStream_getChannelCount");

    // Optional API 28+ media attributes.
    resolve(set_usage, "AAudioStreamBuilder_setUsage");
    resolve(set_content_type, "AAudioStreamBuilder_setContentType");

    if (!ok) {
      Unload();
      return false;
    }
    return true;
  }

  void Unload() {
    if (library != nullptr) {
      dlclose(library);
      library = nullptr;
    }
  }
};

class AAudioOutput {
 public:
  explicit AAudioOutput(SynthCore* core) : core_(core) {}

  ~AAudioOutput() { Close(); }

  bool Open() {
    if (!api_.Load()) {
      return false;
    }
    active_.store(true, std::memory_order_release);
    if (!OpenStream()) {
      active_.store(false, std::memory_order_release);
      return false;
    }
    recovery_running_ = true;
    recovery_thread_ = std::thread([this]() { RecoveryLoop(); });
    return true;
  }

  void Close() {
    active_.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(recovery_mutex_);
      recovery_running_ = false;
      restart_requested_ = false;
    }
    recovery_cv_.notify_all();
    if (recovery_thread_.joinable()) {
      recovery_thread_.join();
    }
    CloseStream();
  }

 private:
  bool OpenStream() {
    AAudioStreamBuilder* builder = nullptr;
    if (api_.create_stream_builder(&builder) != AAUDIO_OK ||
        builder == nullptr) {
      return false;
    }

    api_.set_direction(builder, AAUDIO_DIRECTION_OUTPUT);
    api_.set_format(builder, AAUDIO_FORMAT_PCM_I16);
    api_.set_channel_count(builder, kChannels);
    api_.set_sharing_mode(builder, AAUDIO_SHARING_MODE_SHARED);
    api_.set_performance_mode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    if (api_.set_usage != nullptr) {
      api_.set_usage(builder, AAUDIO_USAGE_MEDIA);
    }
    if (api_.set_content_type != nullptr) {
      api_.set_content_type(builder, AAUDIO_CONTENT_TYPE_MUSIC);
    }
    api_.set_data_callback(builder, &AAudioOutput::DataCallback, this);
    api_.set_error_callback(builder, &AAudioOutput::ErrorCallback, this);

    AAudioStream* stream = nullptr;
    const aaudio_result_t open_result = api_.open_stream(builder, &stream);
    api_.delete_builder(builder);

    if (open_result != AAUDIO_OK || stream == nullptr) {
      return false;
    }

    const int32_t channel_count = api_.get_channel_count(stream);
    const int32_t sample_rate = api_.get_sample_rate(stream);
    if (channel_count != kChannels || sample_rate <= 0) {
      api_.close_stream(stream);
      return false;
    }

    core_->SetSampleRate(sample_rate);
    {
      std::lock_guard<std::mutex> lock(stream_mutex_);
      stream_ = stream;
    }

    if (api_.request_start(stream) != AAUDIO_OK) {
      CloseStream();
      return false;
    }
    return true;
  }

  void CloseStream() {
    AAudioStream* stream = nullptr;
    {
      std::lock_guard<std::mutex> lock(stream_mutex_);
      stream = stream_;
      stream_ = nullptr;
    }
    if (stream != nullptr) {
      api_.request_stop(stream);
      api_.close_stream(stream);
    }
  }

  void RecoveryLoop() {
    std::unique_lock<std::mutex> lock(recovery_mutex_);
    while (recovery_running_) {
      recovery_cv_.wait(
          lock, [&] { return !recovery_running_ || restart_requested_; });
      if (!recovery_running_) {
        break;
      }
      restart_requested_ = false;
      lock.unlock();

      CloseStream();
      if (active_.load(std::memory_order_acquire)) {
        (void)OpenStream();
      }

      lock.lock();
    }
  }

  static aaudio_data_callback_result_t DataCallback(AAudioStream* /*stream*/,
                                                    void* user_data,
                                                    void* audio_data,
                                                    int32_t num_frames) {
    auto* self = static_cast<AAudioOutput*>(user_data);
    if (self == nullptr || !self->active_.load(std::memory_order_acquire)) {
      return AAUDIO_CALLBACK_RESULT_STOP;
    }
    if (audio_data != nullptr && num_frames > 0) {
      self->core_->FillStereoBuffer(static_cast<int16_t*>(audio_data),
                                    static_cast<size_t>(num_frames));
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }

  static void ErrorCallback(AAudioStream* /*stream*/, void* user_data,
                            aaudio_result_t error) {
    auto* self = static_cast<AAudioOutput*>(user_data);
    if (self == nullptr || error != AAUDIO_ERROR_DISCONNECTED ||
        !self->active_.load(std::memory_order_acquire)) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(self->recovery_mutex_);
      self->restart_requested_ = true;
    }
    self->recovery_cv_.notify_all();
  }

  SynthCore* core_ = nullptr;
  AAudioApi api_;
  std::atomic<bool> active_{false};
  std::mutex stream_mutex_;
  AAudioStream* stream_ = nullptr;
  std::mutex recovery_mutex_;
  std::condition_variable recovery_cv_;
  bool recovery_running_ = false;
  bool restart_requested_ = false;
  std::thread recovery_thread_;
};

class AudioTrackBridge {
 public:
  AudioTrackBridge() = default;
  ~AudioTrackBridge() {
    try {
      Close();
    } catch (...) {
    }
  }

  void Open() {
    ScopedEnv scoped_env;
    JNIEnv* env = scoped_env.get();

    try {
      ScopedLocalRef<jclass> local_track_class(
          env, env->FindClass("android/media/AudioTrack"));
      if (!local_track_class) {
        CheckException(env, "Unable to find android.media.AudioTrack.");
        throw std::runtime_error("Unable to find android.media.AudioTrack.");
      }
      audio_track_class_ =
          reinterpret_cast<jclass>(env->NewGlobalRef(local_track_class.get()));

      const jint min_buffer_size = env->CallStaticIntMethod(
          audio_track_class_, GetMinBufferSize(env), kDefaultSampleRate,
          kChannelOutStereo, kEncodingPcm16Bit);
      CheckException(env, "AudioTrack.getMinBufferSize() failed.");
      if (min_buffer_size <= 0) {
        throw std::runtime_error(
            "AudioTrack.getMinBufferSize() returned an invalid size.");
      }

      const jint desired_buffer_size = std::max(
          min_buffer_size, static_cast<jint>(kBufferFrames * kChannels * 2 * 4));

      // Build AudioAttributes (USAGE_MEDIA / CONTENT_TYPE_MUSIC).
      ScopedLocalRef<jclass> attr_builder_class(
          env, env->FindClass("android/media/AudioAttributes$Builder"));
      if (!attr_builder_class) {
        CheckException(env, "Unable to find AudioAttributes.Builder.");
        throw std::runtime_error("Unable to find AudioAttributes.Builder.");
      }
      jmethodID attr_ctor =
          env->GetMethodID(attr_builder_class.get(), "<init>", "()V");
      jmethodID set_usage = env->GetMethodID(
          attr_builder_class.get(), "setUsage",
          "(I)Landroid/media/AudioAttributes$Builder;");
      jmethodID set_content_type = env->GetMethodID(
          attr_builder_class.get(), "setContentType",
          "(I)Landroid/media/AudioAttributes$Builder;");
      jmethodID attr_build = env->GetMethodID(
          attr_builder_class.get(), "build",
          "()Landroid/media/AudioAttributes;");

      ScopedLocalRef<jobject> attr_builder(
          env, env->NewObject(attr_builder_class.get(), attr_ctor));
      CheckException(env, "Failed to create AudioAttributes.Builder.");
      ScopedLocalRef<jobject> attr_builder_usage(
          env, env->CallObjectMethod(attr_builder.get(), set_usage,
                                     kAudioUsageMedia));
      CheckException(env, "AudioAttributes.Builder.setUsage() failed.");
      ScopedLocalRef<jobject> attr_builder_content(
          env, env->CallObjectMethod(attr_builder_usage.get(), set_content_type,
                                     kAudioContentTypeMusic));
      CheckException(env, "AudioAttributes.Builder.setContentType() failed.");
      ScopedLocalRef<jobject> audio_attributes(
          env, env->CallObjectMethod(attr_builder_content.get(), attr_build));
      CheckException(env, "AudioAttributes.Builder.build() failed.");

      // Build AudioFormat (44.1 kHz, stereo, 16-bit PCM).
      ScopedLocalRef<jclass> format_builder_class(
          env, env->FindClass("android/media/AudioFormat$Builder"));
      if (!format_builder_class) {
        CheckException(env, "Unable to find AudioFormat.Builder.");
        throw std::runtime_error("Unable to find AudioFormat.Builder.");
      }
      jmethodID format_ctor =
          env->GetMethodID(format_builder_class.get(), "<init>", "()V");
      jmethodID set_sample_rate = env->GetMethodID(
          format_builder_class.get(), "setSampleRate",
          "(I)Landroid/media/AudioFormat$Builder;");
      jmethodID set_channel_mask = env->GetMethodID(
          format_builder_class.get(), "setChannelMask",
          "(I)Landroid/media/AudioFormat$Builder;");
      jmethodID set_encoding = env->GetMethodID(
          format_builder_class.get(), "setEncoding",
          "(I)Landroid/media/AudioFormat$Builder;");
      jmethodID format_build = env->GetMethodID(
          format_builder_class.get(), "build", "()Landroid/media/AudioFormat;");

      ScopedLocalRef<jobject> format_builder(
          env, env->NewObject(format_builder_class.get(), format_ctor));
      CheckException(env, "Failed to create AudioFormat.Builder.");
      ScopedLocalRef<jobject> format_builder_rate(
          env, env->CallObjectMethod(format_builder.get(), set_sample_rate,
                                     kDefaultSampleRate));
      CheckException(env, "AudioFormat.Builder.setSampleRate() failed.");
      ScopedLocalRef<jobject> format_builder_mask(
          env, env->CallObjectMethod(format_builder_rate.get(),
                                     set_channel_mask, kChannelOutStereo));
      CheckException(env, "AudioFormat.Builder.setChannelMask() failed.");
      ScopedLocalRef<jobject> format_builder_enc(
          env, env->CallObjectMethod(format_builder_mask.get(), set_encoding,
                                     kEncodingPcm16Bit));
      CheckException(env, "AudioFormat.Builder.setEncoding() failed.");
      ScopedLocalRef<jobject> audio_format(
          env, env->CallObjectMethod(format_builder_enc.get(), format_build));
      CheckException(env, "AudioFormat.Builder.build() failed.");

      // Build AudioTrack via AudioTrack.Builder (non-deprecated, API 23+).
      ScopedLocalRef<jclass> track_builder_class(
          env, env->FindClass("android/media/AudioTrack$Builder"));
      if (!track_builder_class) {
        CheckException(env, "Unable to find AudioTrack.Builder.");
        throw std::runtime_error("Unable to find AudioTrack.Builder.");
      }
      jmethodID track_builder_ctor =
          env->GetMethodID(track_builder_class.get(), "<init>", "()V");
      jmethodID set_audio_attributes = env->GetMethodID(
          track_builder_class.get(), "setAudioAttributes",
          "(Landroid/media/AudioAttributes;)Landroid/media/AudioTrack$Builder;");
      jmethodID set_audio_format = env->GetMethodID(
          track_builder_class.get(), "setAudioFormat",
          "(Landroid/media/AudioFormat;)Landroid/media/AudioTrack$Builder;");
      jmethodID set_buffer_size = env->GetMethodID(
          track_builder_class.get(), "setBufferSizeInBytes",
          "(I)Landroid/media/AudioTrack$Builder;");
      jmethodID set_transfer_mode = env->GetMethodID(
          track_builder_class.get(), "setTransferMode",
          "(I)Landroid/media/AudioTrack$Builder;");
      jmethodID track_build = env->GetMethodID(
          track_builder_class.get(), "build", "()Landroid/media/AudioTrack;");

      ScopedLocalRef<jobject> track_builder(
          env, env->NewObject(track_builder_class.get(), track_builder_ctor));
      CheckException(env, "Failed to create AudioTrack.Builder.");
      ScopedLocalRef<jobject> tb_attrs(
          env, env->CallObjectMethod(track_builder.get(), set_audio_attributes,
                                     audio_attributes.get()));
      CheckException(env, "AudioTrack.Builder.setAudioAttributes() failed.");
      ScopedLocalRef<jobject> tb_format(
          env, env->CallObjectMethod(tb_attrs.get(), set_audio_format,
                                     audio_format.get()));
      CheckException(env, "AudioTrack.Builder.setAudioFormat() failed.");
      ScopedLocalRef<jobject> tb_buf(
          env, env->CallObjectMethod(tb_format.get(), set_buffer_size,
                                     desired_buffer_size));
      CheckException(env, "AudioTrack.Builder.setBufferSizeInBytes() failed.");
      ScopedLocalRef<jobject> tb_mode(
          env, env->CallObjectMethod(tb_buf.get(), set_transfer_mode,
                                     kAudioTrackModeStream));
      CheckException(env, "AudioTrack.Builder.setTransferMode() failed.");
      ScopedLocalRef<jobject> local_track(
          env, env->CallObjectMethod(tb_mode.get(), track_build));
      CheckException(env, "Failed to build AudioTrack.");
      if (!local_track) {
        throw std::runtime_error("AudioTrack.Builder.build() returned null.");
      }

      audio_track_ = env->NewGlobalRef(local_track.get());

      (void)GetWrite(env);
      (void)GetPause(env);
      (void)GetStop(env);
      (void)GetFlush(env);
      (void)GetRelease(env);

      const jint state = env->CallIntMethod(audio_track_, GetState(env));
      CheckException(env, "AudioTrack.getState() failed.");
      if (state != kAudioTrackStateInitialized) {
        throw std::runtime_error("AudioTrack failed to initialize.");
      }

      env->CallVoidMethod(audio_track_, GetPlay(env));
      CheckException(env, "AudioTrack.play() failed.");
    } catch (...) {
      Close();
      throw;
    }
  }

  void RequestStop() {
    if (audio_track_ == nullptr) {
      return;
    }
    try {
      ScopedEnv scoped_env;
      JNIEnv* env = scoped_env.get();
      env->CallVoidMethod(audio_track_, GetPause(env));
      env->ExceptionClear();
      env->CallVoidMethod(audio_track_, GetStop(env));
      env->ExceptionClear();
    } catch (...) {
    }
  }

  bool Write(JNIEnv* env, jshortArray buffer, const int16_t* data,
             size_t sample_count) {
    if (env == nullptr || buffer == nullptr || audio_track_ == nullptr) {
      return false;
    }

    env->SetShortArrayRegion(buffer, 0, static_cast<jsize>(sample_count),
                             reinterpret_cast<const jshort*>(data));
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      return false;
    }

    const jint written = env->CallIntMethod(
        audio_track_, GetWrite(env), buffer, 0,
        static_cast<jint>(sample_count), kAudioTrackWriteBlocking);
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      return false;
    }
    return written >= 0;
  }

  void Close() {
    if (audio_track_ == nullptr && audio_track_class_ == nullptr) {
      return;
    }

    try {
      ScopedEnv scoped_env;
      JNIEnv* env = scoped_env.get();

      if (audio_track_ != nullptr) {
        env->CallVoidMethod(audio_track_, GetPause(env));
        env->ExceptionClear();
        env->CallVoidMethod(audio_track_, GetFlush(env));
        env->ExceptionClear();
        env->CallVoidMethod(audio_track_, GetRelease(env));
        env->ExceptionClear();
        env->DeleteGlobalRef(audio_track_);
        audio_track_ = nullptr;
      }

      if (audio_track_class_ != nullptr) {
        env->DeleteGlobalRef(audio_track_class_);
        audio_track_class_ = nullptr;
      }
    } catch (...) {
      audio_track_ = nullptr;
      audio_track_class_ = nullptr;
    }

    get_min_buffer_size_ = nullptr;
    get_state_ = nullptr;
    play_ = nullptr;
    pause_ = nullptr;
    stop_ = nullptr;
    flush_ = nullptr;
    release_ = nullptr;
    write_ = nullptr;
  }

 private:
  void CheckException(JNIEnv* env, const char* fallback_message) {
    if (!env->ExceptionCheck()) {
      return;
    }
    env->ExceptionClear();
    throw std::runtime_error(fallback_message);
  }

  jmethodID GetMinBufferSize(JNIEnv* env) {
    if (get_min_buffer_size_ == nullptr) {
      get_min_buffer_size_ = env->GetStaticMethodID(
          audio_track_class_, "getMinBufferSize", "(III)I");
    }
    return get_min_buffer_size_;
  }

  jmethodID GetState(JNIEnv* env) {
    if (get_state_ == nullptr) {
      get_state_ = env->GetMethodID(audio_track_class_, "getState", "()I");
    }
    return get_state_;
  }

  jmethodID GetPlay(JNIEnv* env) {
    if (play_ == nullptr) {
      play_ = env->GetMethodID(audio_track_class_, "play", "()V");
    }
    return play_;
  }

  jmethodID GetPause(JNIEnv* env) {
    if (pause_ == nullptr) {
      pause_ = env->GetMethodID(audio_track_class_, "pause", "()V");
    }
    return pause_;
  }

  jmethodID GetStop(JNIEnv* env) {
    if (stop_ == nullptr) {
      stop_ = env->GetMethodID(audio_track_class_, "stop", "()V");
    }
    return stop_;
  }

  jmethodID GetFlush(JNIEnv* env) {
    if (flush_ == nullptr) {
      flush_ = env->GetMethodID(audio_track_class_, "flush", "()V");
    }
    return flush_;
  }

  jmethodID GetRelease(JNIEnv* env) {
    if (release_ == nullptr) {
      release_ = env->GetMethodID(audio_track_class_, "release", "()V");
    }
    return release_;
  }

  jmethodID GetWrite(JNIEnv* env) {
    if (write_ == nullptr) {
      write_ = env->GetMethodID(audio_track_class_, "write", "([SIII)I");
    }
    return write_;
  }

  jclass audio_track_class_ = nullptr;
  jobject audio_track_ = nullptr;
  jmethodID get_min_buffer_size_ = nullptr;
  jmethodID get_state_ = nullptr;
  jmethodID play_ = nullptr;
  jmethodID pause_ = nullptr;
  jmethodID stop_ = nullptr;
  jmethodID flush_ = nullptr;
  jmethodID release_ = nullptr;
  jmethodID write_ = nullptr;
};

template <typename Callback>
int32_t WrapFfiCall(Callback&& callback) {
  try {
    callback();
    g_last_error.clear();
    return 1;
  } catch (const std::exception& error) {
    g_last_error = error.what();
    return 0;
  } catch (...) {
    g_last_error = "Unknown FFI error.";
    return 0;
  }
}

class AndroidFfiBridge {
 public:
  AndroidFfiBridge() : aaudio_(&core_) {}

  ~AndroidFfiBridge() {
    try {
      DisposeEngine();
    } catch (...) {
    }
  }

  void Initialize(double master_volume) {
    core_.SetMasterVolume(master_volume);
    if (core_.IsRunning()) {
      return;
    }

    // Prefer low-latency AAudio on API 27+, falling back to AudioTrack JNI.
    using_aaudio_ = aaudio_.Open();
    if (!using_aaudio_) {
      core_.SetSampleRate(kDefaultSampleRate);
      audio_track_.Open();
    }

    core_.SetRunning(true);
    scheduler_thread_ = std::thread([this]() { core_.SchedulerLoop(); });
    if (!using_aaudio_) {
      render_thread_ = std::thread([this]() { RenderLoop(); });
    }
  }

  void DisposeEngine() {
    const bool was_running = core_.IsRunning();
    core_.ResetAll();
    if (!was_running) {
      return;
    }

    if (using_aaudio_) {
      aaudio_.Close();
      using_aaudio_ = false;
    } else {
      audio_track_.RequestStop();
    }

    if (scheduler_thread_.joinable()) {
      scheduler_thread_.join();
    }
    if (render_thread_.joinable()) {
      render_thread_.join();
    }
    audio_track_.Close();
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
  void RenderLoop() {
    try {
      ScopedEnv scoped_env;
      JNIEnv* env = scoped_env.get();
      std::vector<int16_t> buffer(kBufferFrames * kChannels);
      ScopedLocalRef<jshortArray> jni_buffer(
          env, env->NewShortArray(static_cast<jsize>(buffer.size())));
      if (!jni_buffer) {
        env->ExceptionClear();
        return;
      }

      while (core_.IsRunning()) {
        core_.FillStereoBuffer(buffer.data(), kBufferFrames);
        if (!audio_track_.Write(env, jni_buffer.get(), buffer.data(),
                                buffer.size())) {
          break;
        }
      }
    } catch (...) {
      // Never allow an uncaught C++ exception to terminate the audio thread.
    }
  }

  SynthCore core_{kDefaultSampleRate};
  AAudioOutput aaudio_;
  AudioTrackBridge audio_track_;
  bool using_aaudio_ = false;
  std::thread scheduler_thread_;
  std::thread render_thread_;
};

AndroidFfiBridge& GetBridge() {
  static AndroidFfiBridge bridge;
  return bridge;
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
  g_jvm = vm;
  return JNI_VERSION_1_6;
}

#define SYNTHKIT_FFI_EXPORT __attribute__((visibility("default"))) __attribute__((used))

extern "C" {

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_is_supported() { return 1; }

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_get_backend_name() {
  g_last_error = "ffi-android";
  return 1;
}

SYNTHKIT_FFI_EXPORT const char* synthkit_ffi_last_error_message() {
  return g_last_error.c_str();
}

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_initialize(double master_volume) {
  return WrapFfiCall([&]() { GetBridge().Initialize(master_volume); });
}

SYNTHKIT_FFI_EXPORT void synthkit_ffi_dispose_engine() {
  GetBridge().DisposeEngine();
}

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_set_master_volume(double volume) {
  return WrapFfiCall([&]() { GetBridge().SetMasterVolume(volume); });
}

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_create_synth(
    int32_t waveform, double volume, int32_t attack_ms, int32_t decay_ms,
    double sustain, int32_t release_ms, int32_t filter_enabled,
    double cutoff_hz) {
  int32_t synth_handle = 0;
  const auto spec =
      ParseSynthSpec(waveform, volume, attack_ms, decay_ms, sustain,
                     release_ms, filter_enabled, cutoff_hz);
  const int32_t status =
      WrapFfiCall([&]() { synth_handle = GetBridge().CreateSynth(spec); });
  return status == 1 ? synth_handle : 0;
}

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_update_synth(
    int32_t synth_handle, int32_t waveform, double volume, int32_t attack_ms,
    int32_t decay_ms, double sustain, int32_t release_ms,
    int32_t filter_enabled, double cutoff_hz) {
  const auto spec =
      ParseSynthSpec(waveform, volume, attack_ms, decay_ms, sustain,
                     release_ms, filter_enabled, cutoff_hz);
  return WrapFfiCall(
      [&]() { GetBridge().UpdateSynth(synth_handle, spec); });
}

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_trigger_note(
    int32_t synth_handle, double frequency_hz, int32_t duration_ms,
    double velocity, int32_t delay_ms) {
  return WrapFfiCall([&]() {
    GetBridge().TriggerNote(synth_handle, frequency_hz, duration_ms, velocity,
                            delay_ms);
  });
}

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_cancel_scheduled_notes(
    int32_t synth_handle) {
  return WrapFfiCall(
      [&]() { GetBridge().CancelScheduledNotes(synth_handle); });
}

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_panic() {
  return WrapFfiCall([&]() { GetBridge().Panic(); });
}

SYNTHKIT_FFI_EXPORT int32_t synthkit_ffi_dispose_synth(int32_t synth_handle) {
  return WrapFfiCall([&]() { GetBridge().DisposeSynth(synth_handle); });
}

}
